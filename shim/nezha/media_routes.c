/* Nezha media-route guard.
 *
 * Symptom this fixes (proved from the kernel logs of epochs 1795245670 and
 * 1795246223): SpringBoard crashes ~5 s after launch with
 *   CRASH SpringBoard[26] sig 11 code 0x100000001 pc 0x0
 * i.e. a call through a NULL function pointer, and the return address resolves
 * (via the dyld shared cache local symbols) to
 *   MediaPlayer  -[MPAVRoutingControllerSelectionQueue _processSelection:completion:]
 * The device therefore sits at the Apple logo and never reaches SpringBoard's UI.
 *
 * MediaPlayer/MediaRemote query the AirPlay route list; on this port there is no
 * media/route service behind that, so a callback or completion block stays NULL
 * and gets invoked. The storage is healthy in those boots (hfs_mark_inconsistent
 * = 0) and AMFI never rejected the Metal bundle, so this is a plain user-space
 * absence bug, not a trust or filesystem problem.
 *
 * The guard installs, once per process, no-op / empty-result replacements for the
 * route-selection entry points. Every hook logs the selector it intercepted so
 * the next boot tells us which one actually mattered.
 *
 * OFF by default: enabled only when the boot argument mrf=1 is
 * present, so this file can never silently change a trial that did not ask for it.
 *
 * It is driven from the same status bar layout callback that already retries the
 * System Aperture bring-up: the classes live in lazily-loaded frameworks, so the
 * install has to be retried rather than done once in the constructor.
 */
typedef unsigned long size_t;
#define NULL ((void *)0)

typedef void *Object;
typedef void *Selector;
typedef void *Class;
typedef void *Method;
typedef void (*Implementation)(void);

extern Object objc_getClass(const char *);
extern Object object_getClass(Object);
extern const char *class_getName(Object);
extern Object objc_msgSend(Object, Selector, ...);
extern Selector sel_registerName(const char *);
extern int class_addMethod(Object, Selector, Implementation, const char *);
extern Method class_getInstanceMethod(Object, Selector);
extern Method class_getClassMethod(Object, Selector);
extern const char *method_getTypeEncoding(Method);
extern Implementation method_getImplementation(Method);
extern Implementation method_setImplementation(Method, Implementation);
extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
extern char *strstr(const char *, const char *);
extern int dprintf(int, const char *, ...);
extern void *dlopen(const char *, int);
extern const char *dlerror(void);

#define NEZHA_LOG(fmt, ...) dprintf(2, "NEZHA media: " fmt "\n", ##__VA_ARGS__)

static int enabled = -1;
static int installed;
static unsigned attempts;

static int media_fix_enabled(void)
{
    if (enabled < 0) {
        char args[2048] = {0};
        size_t length = sizeof args - 1;
        enabled = 0;
        if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) == 0) {
            static const char token[] = "mrf=1";
            const char *at = strstr(args, token);
            if (at && (at == args || at[-1] == ' ') &&
                (at[sizeof(token) - 1] == 0 || at[sizeof(token) - 1] == ' ')) {
                enabled = 1;
            }
        }
        NEZHA_LOG("media route guard %s", enabled ? "ENABLED" : "disabled");
    }
    return enabled;
}

/* -[MPAVRoutingControllerSelectionQueue _processSelection:completion:]
 * The crash happens inside this method because the completion block is NULL.
 * A no-op replacement never touches either the selection or the block. */
static void selection_queue_noop(Object self, Selector selector, Object selection, Object completion)
{
    (void)self; (void)selector; (void)selection; (void)completion;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("swallowed _processSelection:completion:");
}

/* -[SpringBoard cache:didUpdateActiveAudioRoute:]  (SpringBoard @0x1c5896adc)
 * This is the ORIGIN: MediaRemote hands SpringBoard the active-audio-route update,
 * and everything the route picker does hangs off it. Neutralising it here means
 * MediaPlayer is never asked at all, which is far safer than replacing internals of
 * the queue that already dereferenced a NULL block downstream. */
static void audio_route_update_noop(Object self, Selector selector, Object cache, Object route)
{
    (void)self; (void)selector; (void)cache; (void)route;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("swallowed -[SpringBoard cache:didUpdateActiveAudioRoute:]");
}

/* -[MPAVRoutingController availableRoutes] -> empty array, so callers that then
 * iterate a route list get nothing instead of handing a NULL block onwards. */
static Object empty_routes(Object self, Selector selector)
{
    (void)self; (void)selector;
    Class array = objc_getClass("NSArray");
    if (!array) return NULL;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("returned empty route list");
    return ((Object (*)(Object, Selector))objc_msgSend)(array, sel_registerName("array"));
}

static int hook_instance(const char *class_name, const char *selector_name, Implementation impl)
{
    Class cls = objc_getClass(class_name);
    if (!cls) return 0;
    Selector sel = sel_registerName(selector_name);
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) return -1;                       /* class present, selector absent */
    if (class_addMethod(cls, sel, impl, method_getTypeEncoding(m)))
        NEZHA_LOG("hooked -[%s %s] (added)", class_name, selector_name);
    else {
        method_setImplementation(m, impl);
        NEZHA_LOG("hooked -[%s %s] (replaced)", class_name, selector_name);
    }
    return 1;
}

/* Install EARLY, from the dylib constructor.
 *
 * Measured ordering on this device: the crash inside
 * -[MPAVRoutingControllerSelectionQueue _processSelection:completion:] happens at
 * 18.7 s, while the first status bar layout (the retry cadence used elsewhere)
 * only arrives at 21.3 s. Driving the install from the layout callback therefore
 * always loses the race. MediaPlayer is a lazily loaded framework, so load it
 * explicitly and hook immediately; the layout-driven attempt stays as a fallback
 * in case the framework is already up and something re-adds the methods.
 */
int nezha_media_routes_install_early(void)
{
    if (!media_fix_enabled()) return 0;
    void *mp = dlopen("/System/Library/Frameworks/MediaPlayer.framework/MediaPlayer", 0x2 | 0x8);
    if (!mp) {
        NEZHA_LOG("MediaPlayer dlopen failed: %s", dlerror());
        return 0;
    }
    int s0 = hook_instance("SpringBoard", "cache:didUpdateActiveAudioRoute:",
                           (Implementation)audio_route_update_noop);
    int a = hook_instance("MPAVRoutingControllerSelectionQueue",
                          "_processSelection:completion:", (Implementation)selection_queue_noop);
    int b = hook_instance("MPAVRoutingController", "availableRoutes", (Implementation)empty_routes);
    if (s0 > 0 || a > 0 || b > 0) {
        installed = 1;
        NEZHA_LOG("installed EARLY from constructor (SB=%d queue=%d routes=%d)", s0, a, b);
        return 1;
    }
    NEZHA_LOG("MediaPlayer loaded but neither hook applied (queue=%d routes=%d)", a, b);
    return 0;
}

/* Called from statusbar.c's teachable_layout (repeated during SpringBoard start). */
void nezha_media_routes_attempt(void)
{
    if (installed || !media_fix_enabled()) return;
    attempts++;
    int a = hook_instance("MPAVRoutingControllerSelectionQueue",
                          "_processSelection:completion:", (Implementation)selection_queue_noop);
    int b = hook_instance("MPAVRoutingController", "availableRoutes", (Implementation)empty_routes);
    /* The classes load lazily; report once and retry on the next layout pass. */
    if (a <= 0 && b <= 0 && attempts > 1 && (attempts % 50) == 0)
        NEZHA_LOG("attempt %u: MediaPlayer route classes not loaded yet", attempts);
    if (a > 0 || b > 0) {
        installed = 1;
        NEZHA_LOG("installed after %u layout callback(s)", attempts);
    }
}
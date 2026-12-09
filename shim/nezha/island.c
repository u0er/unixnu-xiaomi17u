/* Nezha System Aperture enabler (Dynamic Island on iOS 16).
 *
 * Findings this file is built on (docs/DYNAMIC_ISLAND_STATIC_ANALYSIS_2026-11-20.md §8):
 * Apple's complete Dynamic Island implementation ships in SpringBoard.framework as
 * "System Aperture" — 3075 symbols covering the window/scene host, the layout, the
 * expand/collapse state machine (_SBSystemApertureElementLayoutState), touch
 * (_SBSystemApertureProximityTouchHandlingView), the Live Activity bridge
 * (SBActivitySystemApertureElementObserver), the animators and the status-bar pill.
 *
 * Nothing in that machinery is missing on this device. What is missing is a caller:
 * -[SBWindowScene systemApertureController] (0x1c5ce11fc) is a lazy forwarder to
 * SBWindowSceneContext's stored property, and on iPhone X nothing ever sets it, so
 * the aperture window scene is never created.
 *
 * This file does exactly one thing, and only when the boot argument
 * nezha_system_island=1 is present: it instantiates SBSystemApertureController for
 * the main display window scene, asks it to create its high-level window, and
 * publishes the controller on the scene context so every later caller finds it.
 *
 * Design constraints kept deliberately:
 *   - OFF unless asked, so it cannot affect a trial that did not request it;
 *   - no swizzling of any SpringBoard geometry/state method (one variable at a
 *     time); the only mutation is creating an object that has no owner here;
 *   - driven by the status bar layout callback (a natural retry cadence during
 *     SpringBoard startup) instead of spawning threads or timers;
 *   - geometry read back from defaultIslandFrameInCoordinateSpace: — the system's
 *     own opinion of the island frame, which is the authority to compare the
 *     kernel's 70x26 mask against.
 */
/* No libc headers here: this object is built with -target arm64-apple-ios16.0 and
 * no -isysroot, so <stdint.h>/<stddef.h> would resolve to the host's glibc headers.
 * The sibling shim sources (statusbar.c, metal_ios16.c) declare what they need the
 * same way. arm64 is LP64, so size_t is unsigned long. */
typedef unsigned long size_t;
#define NULL ((void *)0)

typedef void *Object;
typedef void *Selector;
typedef void *Class;
typedef void *Method;
typedef void (*Implementation)(void);

typedef struct { double x, y; } Point;
typedef struct { double width, height; } Size;
typedef struct { Point origin; Size size; } Rect;

extern Object objc_getClass(const char *);
extern Class class_getSuperclass(Object);
extern Method class_getInstanceMethod(Object, Selector);
extern Implementation method_setImplementation(Method, Implementation);
extern Implementation method_getImplementation(Method);
extern Object object_getClass(Object);
extern const char *class_getName(Object);
extern Object objc_msgSend(Object, Selector, ...);
extern Selector sel_registerName(const char *);
extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } Dl_info;
extern int dladdr(const void *, Dl_info *);
/* island_element.c: registers a self-describing element so one boot reports the
 * framework's whole protocol surface (see that file's header). */
extern int nezha_island_element_register(Object controller);
extern char *strstr(const char *, const char *);
extern int strcmp(const char *, const char *);
extern void *dlopen(const char *, int);
typedef struct { double width, height; } NezhaSize;
typedef struct { double a, b, c, d, tx, ty; } Transform;
typedef struct { double x, y, width, height; } NezhaRect;
extern size_t strlen(const char *);
extern int dprintf(int, const char *, ...);
extern _Bool class_respondsToSelector(Class, Selector);
extern Object class_copyIvarList(Class, unsigned int *);
extern const char *ivar_getName(Object);
extern size_t strlen(const char *);

#define NEZHA_LOG(fmt, ...) dprintf(2, "NEZHA island: " fmt "\n", ##__VA_ARGS__)

/* Never send a guessed selector without asking first.
 *
 * objc_msgSend on a selector the class does not implement does not return nil -- it
 * raises doesNotRecognizeSelector: and takes the process down. In SpringBoard that is a
 * crash loop, and this lane has already spent whole nights on one. Every selector name
 * in this file came from a symbol table, which says the selector EXISTS SOMEWHERE, not
 * that this class implements it. So the sends below are guarded and the misses are
 * logged: a missing selector must be evidence, not a crash.
 */
static int responds(Object obj, const char *name)
{
    if (!obj) return 0;
    return class_respondsToSelector(object_getClass(obj), sel_registerName(name)) ? 1 : 0;
}

static Object send0(Object obj, const char *name)
{
    if (!responds(obj, name)) {
        NEZHA_LOG("%s does not respond to %s",
                  class_getName(object_getClass(obj)), name);
        return NULL;
    }
    return ((Object (*)(Object, Selector))objc_msgSend)(obj, sel_registerName(name));
}

/* One boot argument per experiment, matched on token boundaries only.
 *
 * The command line is a fixed 608-byte field (the proven desktop record already
 * uses 575 bytes), so a native-island attempt cannot afford three separate
 * switches: island_subtype_force=1 + nezha_system_island=1 + island_view=1 costs
 * 56 bytes and would not fit. `island2=1` costs 10 and turns on the same three
 * parts; the individual switches keep working for single-variable boots.
 *
 * Boundary check matters: a substring match would let island=2 satisfy island=21
 * and make an unrelated boot look like an experiment run.
 */
static int bootarg_has(const char *token)
{
    char args[2048];
    size_t length = sizeof args - 1;
    args[0] = 0;
    if (sysctlbyname("kern.bootargs", args, &length, (void *)0, 0) != 0)
        return 0;
    if (length >= sizeof args)
        length = sizeof args - 1;
    args[length] = 0;
    size_t n = strlen(token);
    for (const char *at = strstr(args, token); at; at = strstr(at + 1, token)) {
        if ((at == args || at[-1] == ' ') && (at[n] == 0 || at[n] == ' '))
            return 1;
    }
    return 0;
}

/* 2026-12-02: read a numeric boot-arg (key=value) so island geometry is cmdline-tunable
 * without recompiling the shim. Returns def when absent/unparsable. */
static double bootarg_double(const char *key, double def)
{
    char args[2048];
    size_t length = sizeof args - 1;
    args[0] = 0;
    if (sysctlbyname("kern.bootargs", args, &length, (void *)0, 0) != 0)
        return def;
    if (length >= sizeof args)
        length = sizeof args - 1;
    args[length] = 0;
    size_t n = strlen(key);
    for (const char *at = strstr(args, key); at; at = strstr(at + 1, key)) {
        if ((at == args || at[-1] == ' ') && at[n] == '=') {
            const char *v = at + n + 1;
            double whole = 0.0, frac = 0.0, scale = 0.1;
            int neg = 0, any = 0;
            if (*v == '-') { neg = 1; v++; }
            while (*v >= '0' && *v <= '9') { whole = whole * 10 + (*v - '0'); v++; any = 1; }
            if (*v == '.') {
                v++;
                while (*v >= '0' && *v <= '9') { frac += (*v - '0') * scale; scale *= 0.1; v++; any = 1; }
            }
            if (!any) return def;
            double r = whole + frac;
            return neg ? -r : r;
        }
    }
    return def;
}

/* Runtime island target geometry, shared with the kernel mask via the same boot-args
 * (nezha_island_w/h in pt, nezha_island_y in surface px). Centre X follows the live
 * screen width so it auto-adapts when the logical canvas changes (375 -> 393). */
static double ipos_w, ipos_h, ipos_cx, ipos_cy;
static int ipos_geom_ready;
static void ipos_geom_init(void)
{
    if (ipos_geom_ready) return;
    ipos_w = bootarg_double("nezha_island_w", 80.0);
    ipos_h = bootarg_double("nezha_island_h", 31.0);
    double ytop = bootarg_double("nezha_island_y", 36.0) / 3.0;
    double screen_w = 375.0;
    Class us = objc_getClass("UIScreen");
    if (us && class_respondsToSelector(us, sel_registerName("mainScreen"))) {
        Object scr = objc_msgSend(us, sel_registerName("mainScreen"));
        if (scr && class_respondsToSelector(object_getClass(scr), sel_registerName("bounds"))) {
            Rect b = ((Rect (*)(Object, Selector))objc_msgSend)(scr, sel_registerName("bounds"));
            if (b.size.width > 1.0) screen_w = b.size.width;
        }
    }
    ipos_cx = screen_w / 2.0;
    ipos_cy = ytop + ipos_h / 2.0;
    ipos_geom_ready = 1;
    NEZHA_LOG("ipos geom w=%.1f h=%.1f cx=%.1f cy=%.1f (screen %.1f)",
              ipos_w, ipos_h, ipos_cx, ipos_cy, screen_w);
}

static int enabled = -1;    /* -1 unknown, 0 off, 1 on */
static int finished;        /* 1 once a controller+window exists */
static unsigned window_attempts;  /* the window call is retried until the scene has an arbiter */
static int clock_launched;
static int shot_scheduled;
static int timer_started;
static int window_created;
static unsigned attempts;

/* A separate switch for the geometry probe: `defaultIslandFrameInCoordinateSpace:`
 * is called with a nil coordinate space here, and that is not something to risk on
 * a boot whose purpose is to show the system does not crash. Off unless asked. */
static int island_probe_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        char args[2048] = {0};
        size_t length = sizeof args - 1;
        on = 0;
        if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) == 0) {
            static const char token[] = "island_probe=1";
            const char *at = strstr(args, token);
            if (at && (at == args || at[-1] == ' ') &&
                (at[sizeof(token) - 1] == 0 || at[sizeof(token) - 1] == ' ')) {
                on = 1;
            }
        }
    }
    return on;
}

/* -[<super> init] replacement: return self untouched so the caller's
 * `if (![super init]) return nil` cannot trip. */
static Object super_init_returns_self(Object self, Selector selector)
{
    (void)selector;
    static unsigned reported;
    if (reported++ < 2) NEZHA_LOG("super -init bypassed (returning self)");
    return self;
}

static int superinit_override_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        char args[2048] = {0};
        size_t length = sizeof args - 1;
        on = 0;
        if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) == 0) {
            static const char token[] = "sinit=1";
            const char *at = strstr(args, token);
            if (at && (at == args || at[-1] == ' ') &&
                (at[sizeof(token) - 1] == 0 || at[sizeof(token) - 1] == ' ')) {
                on = 1;
            }
        }
    }
    return on;
}

/* READ-ONLY probe of the subtype cache that gates -initWithWindowScene:.
 *
 * Disassembly (SpringBoardFoundation +0x43fc) shows the initializer is a lazy static:
 *   ldr  x8,[0x1dd025fd8]     ; std::once_flag, -1 == done
 *   ...  bl <call_once>
 *   ldr  x0,[0x1dd025fd0]     ; the cached integer it returns
 * and -[SBSystemApertureController initWithWindowScene:] returns self only when that
 * integer is 0xAEC (2796) or 0x9FC (2556), else nil.
 *
 * Before writing that global (which would be a guess if its meaning is something else),
 * PRINT it: if the cached value is 2436 the meaning is confirmed as the artwork subtype.
 * Offsets are relative to the image's Mach-O base, which dladdr gives us.
 */
#define SBF_VALUE_OFF 0x4ea20fd0UL
#define SBF_GUARD_OFF 0x4ea20fd8UL
static void subtype_probe(void)
{
	static int done;
	if (done) return;
	done = 1;
	Object cls = objc_getClass("SBFTraitsArbiter");
	if (!cls) { NEZHA_LOG("subtype probe: SBFTraitsArbiter not found (not SBF?)"); return; }
	Dl_info info = {0};
	if (!dladdr(cls, &info) || !info.dli_fbase) {
		NEZHA_LOG("subtype probe: dladdr failed");
		return;
	}
	unsigned char *base = (unsigned char *)info.dli_fbase;
	/* 64-bit on purpose. The gate loads the value with `ldr x0, [x8, #0xfd0]` and tests it
	 * with `cmp x0, #0xaec` / `ccmp x0, #0x9fc` (verified instruction by instruction in
	 * SpringBoard: 0x18e609414 / 0x1c5e8e7b0). Reading it as a 32-bit int would ignore the
	 * high half that the comparison actually uses. */
	unsigned long value = *(volatile unsigned long *)(base + SBF_VALUE_OFF);
	unsigned long guard = *(volatile unsigned long *)(base + SBF_GUARD_OFF);
	NEZHA_LOG("subtype probe: base=%p value=%lu (0x%lx) guard=0x%lx %s",
	          info.dli_fbase, value, value, guard,
	          guard == ~0UL ? "(initialised)" : "(not initialised yet)");
	NEZHA_LOG("subtype probe: %s", value == 2436 ? "value IS 2436 -> this is the artwork subtype"
	          : (value == 2556 || value == 2796)
	          ? "value is already one the gate accepts (2556/2796)"
	          : "value is NOT 2436 -> do not overwrite, meaning is something else");
}

/* OPT-IN: make the subtype gate pass, but ONLY after proving what the cache is.
 *
 * The gate (-[SBSystemApertureController initWithWindowScene:], 0x1c5e8e7ac..0xbc) returns
 * self only for subtype 0xAEC (2796) or 0x9FC (2556). The value it tests is the cached int
 * at SBF+0x4ea20fd0 with a std::once_flag at +0x4ea20fd8.
 *
 * Writing an unknown global would be a guess, so this refuses unless the OBSERVED value is
 * exactly 2436 (the artwork subtype this port currently reports). That check lives in the
 * code, not in a runbook: if the cache turns out to hold something else, nothing is written
 * and the log says so.
 *
 * Boot argument: island_subtype_force=1
 */
static void subtype_force_if_confirmed(void)
{
	static int done;
	if (done) return;
	done = 1;
	if (!bootarg_has("island_subtype_force=1") && !bootarg_has("island2=1") &&
	    !bootarg_has("nezha_island=1")) {
		return;
	}
	Object cls = objc_getClass("SBFTraitsArbiter");
	Dl_info info = {0};
	if (!cls || !dladdr(cls, &info) || !info.dli_fbase) {
		NEZHA_LOG("subtype force: cannot resolve SBF base; refusing");
		return;
	}
	unsigned char *base = (unsigned char *)info.dli_fbase;
	/* 64-bit, matching the gate's own `ldr x0, [x8, #0xfd0]` / `cmp x0, #0xaec`:
	 * writing only the low word would leave the high half of the compared register
	 * whatever it happened to be. Verified in SpringBoard 0x18e609414. */
	volatile unsigned long *value = (volatile unsigned long *)(base + SBF_VALUE_OFF);
	volatile unsigned long *guard = (volatile unsigned long *)(base + SBF_GUARD_OFF);
	unsigned long seen = *value;
	NEZHA_LOG("subtype force: observed value=%lu (0x%lx) guard=0x%lx", seen, seen, *guard);
	if (seen == 2556 || seen == 2796) {
		/* The gate already accepts this value; writing again would only risk the value. */
		NEZHA_LOG("subtype force: %lu is already accepted by the aperture gate; nothing to write",
		          seen);
		return;
	}
	if (seen != 2436) {
		/* The guard exists because writing an unknown global would be a guess. The address
		 * and the gate are no longer a guess (instruction-level: SpringBoard
		 * 0x18e609414 loads this word, 0x1c5e8e7b0 compares it with 0xAEC/0x9FC), but the
		 * runtime VALUE has never been observed on this phone. So the override is a
		 * separate, explicit switch: without it, an unrecognised value is still refused. */
		if (!bootarg_has("island_force_any=1")) {
			NEZHA_LOG("subtype force: REFUSING to write -- %lu is neither 2436 (the phone's own "
			          "artwork subtype) nor a value the gate already accepts (pass "
			          "island_force_any=1 to override; the value above is the evidence)",
			          seen);
			return;
		}
		NEZHA_LOG("subtype force: observed %lu is NOT 2436, but island_force_any=1 was given; "
		          "writing 2556 anyway", seen);
	}
	*value = 2556;          /* 0x9FC: what the gate accepts */
	*guard = ~0UL;          /* std::once_flag "initialised" -- the init compares with cmn #1 */
	NEZHA_LOG("subtype force: wrote 2556 (was 2436); gate should now return self");
}

/* THE ONE THAT MATTERS: force the subtype cache BEFORE SpringBoard's own scene setup.
 *
 * Evidence (2026-11-23): forcing it lazily from the status-bar layout callback (~22 s) is
 * too late -- by then SpringBoard has already built its scenes, called
 * -[SBSystemApertureController initWithWindowScene:] while the subtype was still 2436, got
 * nil, and never created the aperture. Every later intervention then has to rebuild the
 * controller AND its arbiter link by hand, which is where "Arbiter is unexpectedly nil"
 * came from.
 *
 * A dylib initialiser runs before UIApplicationMain, after the dependencies (so
 * SpringBoardFoundation's classes exist). Writing the value and marking the std::once_flag
 * as done means the gate's own `call_once` is skipped and it reads 2556 -- SpringBoard then
 * creates the controller, the window and the arbiter link itself. */
__attribute__((constructor))
static void nezha_island_early(void)
{
    if (!bootarg_has("island2=1") && !bootarg_has("nezha_island=1")) return;
    Object cls = objc_getClass("SBFTraitsArbiter");
    Dl_info info = {0};
    if (!cls || !dladdr(cls, &info) || !info.dli_fbase) {
        NEZHA_LOG("early force: SBFTraitsArbiter/base unavailable (%p)", info.dli_fbase);
        return;
    }
    unsigned char *base = (unsigned char *)info.dli_fbase;
    volatile unsigned long *value = (volatile unsigned long *)(base + SBF_VALUE_OFF);
    volatile unsigned long *guard = (volatile unsigned long *)(base + SBF_GUARD_OFF);
    NEZHA_LOG("early force: base=%p value before=%lu guard=0x%lx", info.dli_fbase, *value, *guard);
    *value = 2556;
    *guard = ~0UL;
    NEZHA_LOG("early force: wrote 2556 + guard~0 before SpringBoard's scene setup");
}

static int system_island_enabled(void)
{
    if (enabled < 0) {
        /* A diagnostic switch: keep the kernel's black mask but do not open the system
         * aperture. Needed to MEASURE the mask on its own -- with the aperture open, the
         * host's own 126x37 island window covers it and the frame only shows the host's
         * size (measured 2026-11-23 20:42: 70x26 element inside a 128x38 black shape). */
        if (bootarg_has("island_off=1")) {
            enabled = 0;
            NEZHA_LOG("system aperture disabled by island_off=1 (mask-only measurement)");
            return enabled;
        }
        /* `nezha_island=1` is honoured as well as `island2=1` because the two image
     * generations of this lane use different switches, and a rebuilt image may carry
     * either. (The earlier claim here -- that the payload command line is ignored in
     * favour of NVRAM -- was wrong: shim/loader/loader.c copies p->cmdline into
     * boot_args.CommandLine before the jump. What produced that reading was somebody
     * else's persistent log; see docs/NATIVE_ISLAND_PLAN_2026-11-23.md section 30.) */
    enabled = (bootarg_has("nezha_system_island=1") || bootarg_has("island2=1") ||
               bootarg_has("nezha_island=1")) ? 1 : 0;
        NEZHA_LOG("system aperture %s", enabled ? "ENABLED" : "disabled");
    }
    return enabled;
}

static int send_bool0(Object obj, const char *name)
{
    if (!responds(obj, name)) {
        NEZHA_LOG("%s does not respond to %s",
                  class_getName(object_getClass(obj)), name);
        return 0;
    }
    return ((_Bool (*)(Object, Selector))objc_msgSend)(obj, sel_registerName(name)) ? 1 : 0;
}

static Object nezha_string(const char *text)
{
    Class cls = objc_getClass("NSString");
    if (!cls) return NULL;
    return ((Object (*)(Object, Selector, const char *))objc_msgSend)(
        cls, sel_registerName("stringWithUTF8String:"), text);
}

/* Find an object-valued ivar whose name mentions an arbiter, then read it with KVC.
 *
 * `valueForKey:` RAISES NSUnknownKeyException for a key that matches neither an accessor
 * nor an `_ivar`, and an uncaught exception terminates SpringBoard -- so the key is only
 * used after class_copyIvarList has proven the ivar exists (KVC resolves `_arbiter` for
 * the key "arbiter"). Returns NULL when nothing matches; every name is logged once. */
static Object arbiter_value_of(Object object, const char *who)
{
    if (!object) return NULL;
    Class cls = object_getClass(object);
    unsigned int count = 0;
    static int dumped_controller, dumped_scene;
    int *dumped = strcmp(who, "controller") == 0 ? &dumped_controller : &dumped_scene;
    Object list = class_copyIvarList(cls, &count);
    NEZHA_LOG("%s (%s) has %u ivar(s)", who, class_getName(cls), count);
    if (!*dumped) {
        *dumped = 1;
        for (unsigned int j = 0; j < count; j++) {
            const char *n = ivar_getName(((Object *)list)[j]);
            NEZHA_LOG("  ivar[%u] = %s", j, n ? n : "(null)");
        }
    }
    Object found = NULL;
    for (unsigned int i = 0; i < count && !found; i++) {
        const char *name = ivar_getName(((Object *)list)[i]);
        if (!name) continue;
        int hit = strstr(name, "rbiter") || strstr(name, "raits");
        if (!hit) continue;
        const char *key = name[0] == '_' ? name + 1 : name;
        NEZHA_LOG("%s ivar %s -> probing key %s", who, name, key);
        if (!responds(object, "valueForKey:")) {
            NEZHA_LOG("%s does not respond to valueForKey:", who);
            return NULL;
        }
        Object value = ((Object (*)(Object, Selector, Object))objc_msgSend)(
            object, sel_registerName("valueForKey:"), nezha_string(key));
        NEZHA_LOG("%s valueForKey:%s -> %p (%s)", who, key, value,
                  value ? class_getName(object_getClass(value)) : "nil");
        if (value) found = value;
    }
    return found;
}

static Object springboard_instance(void)
{
    Class app_cls = objc_getClass("UIApplication");
    if (!app_cls) return NULL;
    Object app = send0(app_cls, "sharedApplication");
    if (!app) return NULL;
    return send0(app, "delegate");
}

static Object main_display_scene(void)
{
    Object board = springboard_instance();
    if (!board) return NULL;
    Object manager = send0(board, "windowSceneManager");
    if (!manager) return NULL;
    Object scenes = send0(manager, "connectedWindowScenes");
    if (!scenes) return NULL;
    /* -connectedWindowScenes is an NSSet in this build, not an NSArray: sending
     * -objectAtIndex: to it raises "unrecognized selector" and the process aborts
     * (sig 6) three milliseconds after the enabler starts -- which is exactly what
     * epoch 1795262913 recorded. Accept either container and say which one it was,
     * so the log proves it next time. */
    NEZHA_LOG("connectedWindowScenes is %s", class_getName(object_getClass(scenes)));
    if (((_Bool (*)(Object, Selector, Object))objc_msgSend)(
            scenes, sel_registerName("respondsToSelector:"), sel_registerName("allObjects"))) {
        Object array = send0(scenes, "allObjects");
        if (array) scenes = array;
    }
    unsigned long count = ((unsigned long (*)(Object, Selector))objc_msgSend)(
        scenes, sel_registerName("count"));
    for (unsigned long i = 0; i < count; i++) {
        Object scene = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            scenes, sel_registerName("objectAtIndex:"), i);
        if (scene && send_bool0(scene, "isMainDisplayWindowScene")) return scene;
    }
    return NULL;
}

/* island8 (2026-11-27 20:2x) proved the abort site: with subtype 2556 accepted,
 * -[SBWindowScene systemApertureController] sends -elementIdentifier to an NSString
 * (0x283f06c00) 2 ms after it is entered, 32/32 SpringBoard lives, SIGABRT. The getter
 * is Apple's own lazy builder; when `aperture_self=1` it is skipped entirely and the
 * controller is built + published by the code below, which is the only path that has
 * never reached the exception. Default off: island7b stays mask-only. */
static int aperture_self_enabled(void)
{
    static int value = -1;
    if (value < 0) value = bootarg_has("aperture_self=1") ? 1 : 0;
    return value;
}

static Object ensure_aperture_controller(Object scene)
{
    Object existing = NULL;
    if (aperture_self_enabled()) {
        NEZHA_LOG("aperture: scene getter skipped (aperture_self=1; island8 abort site bypassed)");
    } else {
        existing = send0(scene, "systemApertureController");
    }
    if (existing) {
        /* The scene built it itself (the early subtype force let it) -- its window and
         * arbiter wiring are the scene's, so there is nothing left to create here. */
        window_created = 1;
        return existing;
    }

    Class cls = objc_getClass("SBSystemApertureController");
    if (!cls) {
        NEZHA_LOG("SBSystemApertureController is not in this SpringBoard");
        return NULL;
    }
    /* Why the controller can come back nil (read off the disassembly of
     * -[SBSystemApertureController initWithWindowScene:] @0x1c5e8e608):
     *   0x1c5e8e63c  stp  x20, x8, [sp, #0x60]   ; struct objc_super {self, super}
     *   0x1c5e8e644  add  x1, x8, #0x91f          ; x1 = "init"
     *   0x1c5e8e64c  bl   objc_msgSendSuper2      ; [super init]
     *   0x1c5e8e654  cbz  x0, <return nil path>
     * So the ONLY way this initializer yields nil is `[super init]` returning nil.
     * The class is the system's own, so rather than guess which super it is, log it
     * and (when sinit=1) make that super's -init return self, which lets
     * the rest of the initializer run. This is a one-line, reversible intervention
     * aimed exactly at the branch the binary shows. */
    Class super_cls = class_getSuperclass(cls);
    NEZHA_LOG("SBSystemApertureController super = %s",
              super_cls ? class_getName(super_cls) : "nil");
    if (super_cls && superinit_override_enabled()) {
        Method m = class_getInstanceMethod(super_cls, sel_registerName("init"));
        if (m) {
            method_setImplementation(m, (Implementation)super_init_returns_self);
            NEZHA_LOG("swizzled -[%s init] to return self", class_getName(super_cls));
        } else {
            NEZHA_LOG("-[%s init] not found; cannot bypass the nil return", class_getName(super_cls));
        }
    }
    Object alloc = send0(cls, "alloc");
    if (!responds(alloc, "initWithWindowScene:")) {
        NEZHA_LOG("%s does not respond to initWithWindowScene: -- cannot create a controller",
                  class_getName(object_getClass(alloc)));
        return NULL;
    }
    Object controller = ((Object (*)(Object, Selector, Object))objc_msgSend)(
        alloc, sel_registerName("initWithWindowScene:"), scene);
    if (!controller) {
        NEZHA_LOG("initWithWindowScene: returned nil (super=%s, override=%d)",
                  super_cls ? class_getName(super_cls) : "nil", superinit_override_enabled());
        return NULL;
    }
    /* The high-level window call is what SpringBoard normally makes once the aperture
     * controller is wired to a traits arbiter. On this port the controller's arbiter is
     * nil, and the method asserts exactly that:
     *   *** Assertion failure in -[SBSystemApertureController
     *       createHighLevelSystemApertureWindowWithWindowScene:], SBSystemApertureController.m:229
     *   *** Terminating app due to uncaught exception 'NSInternalInconsistencyException',
     *       reason: 'Arbiter is unexpectedly nil for System Aperture'
     * measured 2026-11-23 18:37 (epoch 1795430152): that assert killed SpringBoard 80 times.
     * So the call is OPT-IN (`win=1`): the default path keeps the controller alive and
     * moves on to element registration, which is the evidence this lane needs next. */
    /* The high-level window is created OUTSIDE this function, after the controller has
     * been published to the scene context (see nezha_system_island_attempt): the arbiter
     * that call asserts on is wired by the scene, and calling it here -- before publishing
     * -- is exactly what produced "Arbiter is unexpectedly nil for System Aperture". */
    /* The real chain, read off the disassembly of -[SBWindowScene
     * systemApertureController] (0x1c5ce11fc) and -[SBAbstractWindowSceneDelegate
     * systemApertureController] (0x1c58ec2c4):
     *   scene -> _abstractWindowSceneDelegate -> _sbWindowSceneContext -> property
     * An earlier draft used `_context`, which is NOT a selector on SBWindowScene
     * (the global symbol index reports it absent), so publishing silently failed. */
    Object delegate = send0(scene, "_abstractWindowSceneDelegate");
    Object context = delegate ? send0(delegate, "_sbWindowSceneContext") : NULL;
    if (context && responds(context, "setSystemApertureController:")) {
        ((void (*)(Object, Selector, Object))objc_msgSend)(
            context, sel_registerName("setSystemApertureController:"), controller);
        NEZHA_LOG("published controller on %s", class_getName(object_getClass(context)));
    } else if (context) {
        NEZHA_LOG("%s does not respond to setSystemApertureController: -- NOT published",
                  class_getName(object_getClass(context)));
    } else {
        NEZHA_LOG("no _sbWindowSceneContext (delegate=%s); controller NOT published",
                  delegate ? class_getName(object_getClass(delegate)) : "nil");
    }
    return controller;
}

static void report_default_island_frame(Object controller)
{
    Rect r = ((Rect (*)(Object, Selector, Object))objc_msgSend)(
        controller, sel_registerName("defaultIslandFrameInCoordinateSpace:"), NULL);
    NEZHA_LOG("defaultIslandFrame = {{%.1f,%.1f},{%.1f,%.1f}}",
              r.origin.x, r.origin.y, r.size.width, r.size.height);
}

/* Called from the status bar layout callback (statusbar.c teachable_layout), which
 * runs repeatedly during SpringBoard startup — a natural retry cadence with no
 * threads or timers, and no work at all once the aperture exists. */
/* Pixel evidence without buttons.
 *
 * The kernel's `pandora_fbdump` only fires at the moment the text console yields to
 * graphics (one frame, still the boot logo -- measured 2026-11-23), and the volume+volume-
 * screenshot path needs a human. So SpringBoard draws itself into a PNG here and writes
 * it to the root volume, where the Android side can read it with the ordinary file tools.
 * Opt-in (`ishot=1`): the default boot path stays exactly as it was. */
/* Control Center introspection (2026-11-24 02:5x): the screenshot path is blocked by the
 * sandbox (writeToFile: answers YES, the file never reaches /private/var/tmp), so instead of
 * forwarding a picture the shim walks the presented window tree and logs the class names and
 * frames of anything that looks like a Control Center module. A "Timer" module's frame IS the
 * coordinate the kernel self-test needs for pandora_selftest_bx/by0/by1. */
static void dump_view_tree(Object view, int depth, int *budget, double ox, double oy)
{
    if (!view || depth > 7 || *budget <= 0) return;
    (*budget)--;
    Rect f = ((Rect (*)(Object, Selector))objc_msgSend)(view, sel_registerName("frame"));
    double x = ox + f.origin.x;
    double y = oy + f.origin.y;
    const char *cls = class_getName(object_getClass(view));
    if (strstr(cls, "Timer") || strstr(cls, "Clock") || strstr(cls, "ControlCenter") ||
        strstr(cls, "Module") || strstr(cls, "Button") || strstr(cls, "Glyph")) {
        NEZHA_LOG("cc: %*s%s frame {{%.1f,%.1f},{%.1f,%.1f}} screen {{%.1f,%.1f}}", depth * 2, "",
                  cls, f.origin.x, f.origin.y, f.size.width, f.size.height, x, y);
    }
    Object subs = ((Object (*)(Object, Selector))objc_msgSend)(view, sel_registerName("subviews"));
    unsigned long n = subs ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
        subs, sel_registerName("count")) : 0;
    for (unsigned long i = 0; i < n && *budget > 0; i++) {
        Object sv = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            subs, sel_registerName("objectAtIndex:"), i);
        dump_view_tree(sv, depth + 1, budget, x, y);
    }
}

void nezha_island_dump_cc(void)
{
    Class app_cls = objc_getClass("UIApplication");
    Object app = app_cls ? send0(app_cls, "sharedApplication") : NULL;
    Object windows = app ? send0(app, "windows") : NULL;
    unsigned long count = windows ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
        windows, sel_registerName("count")) : 0;
    int budget = 400;
    NEZHA_LOG("cc: walking %lu window(s)", count);
    for (unsigned long i = 0; i < count && budget > 0; i++) {
        Object w = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            windows, sel_registerName("objectAtIndex:"), i);
        if (!w) continue;
        _Bool hidden = ((_Bool (*)(Object, Selector))objc_msgSend)(w, sel_registerName("isHidden"));
        if (hidden) continue;
        NEZHA_LOG("cc: window[%lu] %s", i, class_getName(object_getClass(w)));
        dump_view_tree(w, 0, &budget, 0, 0);
    }
    NEZHA_LOG("cc: done (budget left %d)", budget);
}

/* ---- ipos: minimal SBSystemApertureWindow sizing experiment -----------------------------
 *
 * Two mutually exclusive targets, selected by boot argument (default: neither):
 *   ipos=1  the aperture WINDOW itself -> 81x37 pt at top 11 pt on the 375 reference panel.
 *           This is the experiment the old block meant to run; its fallback scaled to 40x16.
 *   ipos=2  the island SUBVIEW inside every aperture window (the V1-1B geometry).
 *
 * The previous block kept ONE `aperture` pointer for all matches and never assigned
 * `scaled_any`, so (a) only the last SBSystemApertureWindow could ever be scaled
 * ("a second SBSystemApertureWindow stayed unscaled", comment at the 22:18 measurement) and
 * (b) the `else if (aperture)` fallback always ran -- transforming the window even when the
 * subview path had already scaled the island. That fallback is exactly the window transform
 * the 22:18/22:41 runs measured as "the host stops asking for the element view". Both are
 * assignment bugs; the 70x26 constants were only the visible symptom.
 *
 * Idempotence without per-window state: a non-identity `transform` means an earlier pass
 * already sized this view, so only the centre is re-asserted. SpringBoard resets the
 * transform when it re-lays out; the next pass then sees identity and re-applies the scale.
 * `bounds` is deliberately not used: on a UIWindow it can report the scene size, while the
 * frame/transform pair is what the host actually lays out.
 */
/* 2026-12-02: target re-measured from the user's iPhone 18 Pro reference screenshot
 * (island = 21.4% of screen width, h/w 0.386, top ~12 pt) -> 80x31 pt on the 375 pt
 * canvas, centred at (187.5, 27.5). Replaces the 81x37 / top-11 assumption and the
 * earlier mistaken 40x16 shrink (which came from a wrong 81/874=9.3% ratio). */
#define NEZHA_IPOS_W 80.0
#define NEZHA_IPOS_H 31.0
#define NEZHA_IPOS_CX 187.5
#define NEZHA_IPOS_CY 27.5
#define NEZHA_IPOS_MAX_SUBVIEWS 12

static int ipos_scale_view(Object v, double base_w, double base_h, const char *what,
                           unsigned long idx)
{
    /* 2026-12-02: the on-screen capsule is a CoreAnimation portal DESTINATION in
     * backboardd sized from the SOURCE view's BOUNDS, not its transform. Scaling via
     * setTransform left bounds at the native 125/195 pt, so the destination stayed big.
     * Set bounds+frame directly to the target so the portal destination follows. */
    if (!responds(v, "setBounds:") || !responds(v, "setFrame:") ||
        !responds(v, "frame") || !responds(v, "bounds")) {
        return 0;
    }
    ipos_geom_init();
    if (base_w < 1.0 || base_h < 1.0) return 0;
    Rect target = { { ipos_cx - ipos_w / 2.0, ipos_cy - ipos_h / 2.0 }, { ipos_w, ipos_h } };
    Rect cur = ((Rect (*)(Object, Selector))objc_msgSend)(v, sel_registerName("frame"));
    if (cur.size.width == ipos_w && cur.size.height == ipos_h) {
        ((void (*)(Object, Selector, Rect))objc_msgSend)(v, sel_registerName("setFrame:"), target);
        return 1;
    }
    ((void (*)(Object, Selector, Rect))objc_msgSend)(
        v, sel_registerName("setBounds:"), (Rect){ { 0.0, 0.0 }, { ipos_w, ipos_h } });
    ((void (*)(Object, Selector, Rect))objc_msgSend)(v, sel_registerName("setFrame:"), target);
    Rect g = ((Rect (*)(Object, Selector))objc_msgSend)(v, sel_registerName("frame"));
    NEZHA_LOG("%s[%lu] ipos bounds %.1fx%.1f (base %.1fx%.1f) -> frame {{%.1f,%.1f},{%.1f,%.1f}}",
              what, idx, ipos_w, ipos_h, base_w, base_h,
              g.origin.x, g.origin.y, g.size.width, g.size.height);
    return 1;
}

/* 2026-12-02 ipos=3: the visible black capsule is SBSystemApertureContainerView, the
 * portal SOURCE. It is not in the aperture window's subview tree (ipos=1/2 measured
 * scaled=0), and the element's layoutHostContainerView callback never fires because the
 * host never adopts our element. Swizzling the container's own -layoutSubviews is the
 * only lever that always runs: after the original layout we scale the container itself
 * to the 18 Pro reference 80x31 pt centred at (187.5, 27.5). */
static Implementation orig_container_layout;
static void container_layout_hook(Object self, Selector sel)
{
    if (orig_container_layout)
        ((void (*)(Object, Selector))orig_container_layout)(self, sel);
    if (!self) return;
    if (bootarg_has("island_hide=1")) {
        ((void (*)(Object, Selector, _Bool))objc_msgSend)(
            self, sel_registerName("setHidden:"), 1);
        return;
    }
    if (!bootarg_has("ipos=3")) return;
    Rect b = ((Rect (*)(Object, Selector))objc_msgSend)(self, sel_registerName("bounds"));
    if (b.size.width < 40.0 || b.size.height < 12.0 || b.size.width > 400.0) return;
    ipos_scale_view(self, b.size.width, b.size.height, "host", 0);
}
static void install_container_scale(void)
{
    static int installed;
    if (installed) return;
    if (!bootarg_has("ipos=3") && !bootarg_has("island_hide=1")) { installed = 1; return; }
    Class c = objc_getClass("SBSystemApertureContainerView");
    Method m = c ? class_getInstanceMethod(c, sel_registerName("layoutSubviews")) : NULL;
    if (!m) return;   /* class not loaded yet: retry on the next layout callback */
    orig_container_layout = method_getImplementation(m);
    method_setImplementation(m, (Implementation)container_layout_hook);
    installed = 1;
    NEZHA_LOG("ipos3: swizzled SBSystemApertureContainerView layoutSubviews");
}

/* 2026-12-02 island_hide=1: the on-screen black capsule is the system aperture's portal
 * destination; scaling its source never shrank it. Hide the whole aperture window instead
 * and leave the kernel-drawn capsule as the only island. Its geometry is owned by the kernel
 * path, not this shim; the current 393-point trial still uses the kernel's 110x32 reference
 * mask, while the shim target below is the separate UIKit/portal contract. The red
 * rdar://45025538 strip is a CALayer background in the status-bar scene, so hide red layers
 * at the layer level (UIView scans missed it). */
static void hide_red_layer(Object layer, int depth)
{
    if (!layer || depth > 6) return;
    void *bg = ((void *(*)(Object, Selector))objc_msgSend)(
        layer, sel_registerName("backgroundColor"));
    if (bg) {
        double r = 0, g = 0, b = 0, a = 0;
        if (responds(bg, "getRed:green:blue:alpha:") &&
            ((_Bool (*)(Object, Selector, double *, double *, double *, double *))objc_msgSend)(
                bg, sel_registerName("getRed:green:blue:alpha:"), &r, &g, &b, &a) &&
            r > 0.5 && g < 0.35 && b < 0.35 && a > 0.3) {
            /* This is often the status-bar root layer itself. Hiding it removes
             * time/battery together with the rdar background. Clear only the
             * paint, preserving the layer's sublayers and status items. */
            if (responds(layer, "setBackgroundColor:"))
                ((void (*)(Object, Selector, Object))objc_msgSend)(
                    layer, sel_registerName("setBackgroundColor:"), NULL);
            NEZHA_LOG("rdar: cleared red layer depth=%d", depth);
        }
    }
    Object subs = ((Object (*)(Object, Selector))objc_msgSend)(
        layer, sel_registerName("sublayers"));
    unsigned long n = subs ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
        subs, sel_registerName("count")) : 0;
    for (unsigned long i = 0; i < n && i < 64; i++) {
        Object sl = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            subs, sel_registerName("objectAtIndex:"), i);
        hide_red_layer(sl, depth + 1);
    }
}
static void island_hide_pass(void)
{
    Class app_cls = objc_getClass("UIApplication");
    Object app = app_cls ? send0(app_cls, "sharedApplication") : NULL;
    Object windows = app ? send0(app, "windows") : NULL;
    unsigned long count = windows ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
        windows, sel_registerName("count")) : 0;
    int hid = 0;
    for (unsigned long i = 0; i < count; i++) {
        Object w = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            windows, sel_registerName("objectAtIndex:"), i);
        if (!w) continue;
        const char *cls = class_getName(object_getClass(w));
        if (strstr(cls, "SystemApertureWindow")) {
            ((void (*)(Object, Selector, _Bool))objc_msgSend)(
                w, sel_registerName("setHidden:"), 1);
            hid++;
            continue;
        }
        Object layer = ((Object (*)(Object, Selector))objc_msgSend)(
            w, sel_registerName("layer"));
        hide_red_layer(layer, 0);
    }
    if (hid) NEZHA_LOG("island_hide: hid %d aperture window(s)", hid);
}

/* 2026-12-02 canvas393=1: present the UIKit logical canvas as the 14 Pro 393x852 so the
 * forced subtype 2556 matches the screen and UIKit stops drawing the red rdar://45025538
 * debug strip (no-provider fallback). Userspace-only: swizzle -[UIScreen bounds] for the
 * main screen; the kernel framebuffer still presents its own surface, sweetfb_fill scales
 * it to the panel. Size read from boot-args nezha_canvas_w/h so it is cmdline-tunable. */
static Implementation orig_screen_bounds;
static Rect canvas_bounds_hook(Object self, Selector sel)
{
    Rect r = ((Rect (*)(Object, Selector))orig_screen_bounds)(self, sel);
    if (!bootarg_has("canvas393=1")) return r;
    Class us = objc_getClass("UIScreen");
    Object main = us ? objc_msgSend(us, sel_registerName("mainScreen")) : NULL;
    if (self != main) return r;
    r.origin.x = 0.0; r.origin.y = 0.0;
    r.size.width = bootarg_double("nezha_canvas_w", 393.0);
    r.size.height = bootarg_double("nezha_canvas_h", 852.0);
    return r;
}
static void install_canvas_override(void)
{
    static int installed;
    if (installed) return;
    if (!bootarg_has("canvas393=1")) { installed = 1; return; }
    Class c = objc_getClass("UIScreen");
    Method m = c ? class_getInstanceMethod(c, sel_registerName("bounds")) : NULL;
    if (!m) return;
    orig_screen_bounds = method_getImplementation(m);
    method_setImplementation(m, (Implementation)canvas_bounds_hook);
    installed = 1;
    NEZHA_LOG("canvas393: swizzled UIScreen bounds -> %.0fx%.0f",
              bootarg_double("nezha_canvas_w", 393.0), bootarg_double("nezha_canvas_h", 852.0));
}

/* 2026-12-02: the red "rdar://45025538" strip is UIKit's debug overlay shown when it has
 * no status-bar visual provider for the (forced 14 Pro subtype, iPhone X 375x812 screen)
 * pair (SweetFramebuffer.cpp comment). It is a plain UIView subtree, so hide any view
 * whose class name marks it as the debug overlay. Runs only under ipos=3. */
static void rdar_hide_walk(Object view, int depth, int *budget)
{
    if (!view || depth > 8 || *budget <= 0) return;
    (*budget)--;
    const char *cls = class_getName(object_getClass(view));
    if (cls && (strstr(cls, "Debug") || strstr(cls, "Rdar") || strstr(cls, "rdar"))) {
        if (responds(view, "setHidden:")) {
            ((void (*)(Object, Selector, _Bool))objc_msgSend)(
                view, sel_registerName("setHidden:"), 1);
            NEZHA_LOG("rdar: hid %s", cls);
        }
    }
    Object subs = ((Object (*)(Object, Selector))objc_msgSend)(view, sel_registerName("subviews"));
    unsigned long n = subs ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
        subs, sel_registerName("count")) : 0;
    for (unsigned long i = 0; i < n && *budget > 0; i++) {
        Object sv = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            subs, sel_registerName("objectAtIndex:"), i);
        rdar_hide_walk(sv, depth + 1, budget);
    }
}
static void nezha_suppress_rdar_bar(void)
{
    if (!bootarg_has("ipos=3")) return;
    Class app_cls = objc_getClass("UIApplication");
    Object app = app_cls ? send0(app_cls, "sharedApplication") : NULL;
    Object windows = app ? send0(app, "windows") : NULL;
    unsigned long count = windows ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
        windows, sel_registerName("count")) : 0;
    int budget = 300;
    for (unsigned long i = 0; i < count && budget > 0; i++) {
        Object w = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            windows, sel_registerName("objectAtIndex:"), i);
        rdar_hide_walk(w, 0, &budget);
    }
}

/* 2026-12-02 (ring 1796145xxx proof): the container swizzle DID scale the portal SOURCE to
 * 80x31, yet the on-screen pill stayed native-size: what paints is the portal DESTINATION
 * (and the status-bar band), a separate view tree. Scale every top-centred pill-shaped view
 * in every window to 80x31 as well, and hide the thin full-width red UIKit debug strip by
 * colour (it is not a Debug-named class, so the name scan missed it). */
static void pill_and_bar_walk(Object view, int depth, int *budget, double ox, double oy)
{
    if (!view || depth > 8 || *budget <= 0) return;
    (*budget)--;
    Rect f = ((Rect (*)(Object, Selector))objc_msgSend)(view, sel_registerName("frame"));
    double x = ox + f.origin.x, y = oy + f.origin.y;
    const char *cls = class_getName(object_getClass(view));
    /* The debug surface identifies itself with a UILabel string.  It can be
     * rebuilt separately for each app, so colour/geometry alone is ambiguous.
     * Hide the containing full-width overlay when the actual text says rdar. */
    if (responds(view, "text")) {
        Object text = ((Object (*)(Object, Selector))objc_msgSend)(
            view, sel_registerName("text"));
        const char *utf8 = (text && responds(text, "UTF8String"))
            ? ((const char *(*)(Object, Selector))objc_msgSend)(text, sel_registerName("UTF8String"))
            : NULL;
        if (utf8 && (strstr(utf8, "rdar") || strstr(utf8, "45025538"))) {
            Object parent = responds(view, "superview")
                ? ((Object (*)(Object, Selector))objc_msgSend)(view, sel_registerName("superview"))
                : NULL;
            Rect pf = parent && responds(parent, "frame")
                ? ((Rect (*)(Object, Selector))objc_msgSend)(parent, sel_registerName("frame"))
                : (Rect){{0, 0}, {0, 0}};
            Object target = (parent && pf.size.width > 300.0 && pf.size.height >= 30.0 && pf.size.height <= 60.0)
                ? parent : view;
            if (responds(target, "setHidden:"))
                ((void (*)(Object, Selector, _Bool))objc_msgSend)(target, sel_registerName("setHidden:"), 1);
            NEZHA_LOG("rdar: text overlay hidden text=%s target=%s h=%.1f",
                      utf8, class_getName(object_getClass(target)),
                      parent == target ? pf.size.height : f.size.height);
        }
    }
    /* rdar://45025538 is not always a thin strip. On the 375-point status-bar
     * provider it is a full-width salmon surface covering the complete 42-point
     * status region; the earlier <12pt test only matched one older UIKit layout.
     * Keep the test narrow in x/y and colour so a real app surface is not hidden. */
    if (f.size.width > 300.0 && f.size.height >= 12.0 && f.size.height <= 60.0 && y < 20.0 &&
        responds(view, "backgroundColor") && responds(view, "setHidden:")) {
        Object bg = ((Object (*)(Object, Selector))objc_msgSend)(view, sel_registerName("backgroundColor"));
        if (bg) {
            double r = 0, g = 0, b = 0, a = 0;
            if (responds(bg, "getRed:green:blue:alpha:")) {
                /* four double out-params */
                ((void (*)(Object, Selector, double *, double *, double *, double *))objc_msgSend)(
                    bg, sel_registerName("getRed:green:blue:alpha:"), &r, &g, &b, &a);
                if (r > 0.5 && g < 0.35 && b < 0.35 && a > 0.3) {
                    if (f.size.width > 300.0 && f.size.height >= 30.0) {
                        /* Full-width 40pt UIView is the status-bar root. Do not
                         * hide or alpha-zero it: that removes the clock/battery.
                         * Clearing only UIView.backgroundColor preserves all
                         * status-item subviews and their text/icon layers. */
                        ((void (*)(Object, Selector, Object))objc_msgSend)(
                            view, sel_registerName("setBackgroundColor:"), NULL);
                        NEZHA_LOG("rdar: cleared status UIView background %s h=%.1f",
                                  cls, f.size.height);
                    } else {
                        ((void (*)(Object, Selector, _Bool))objc_msgSend)(view, sel_registerName("setHidden:"), 1);
                        NEZHA_LOG("rdar: hid red overlay %s h=%.1f", cls, f.size.height);
                    }
                }
            }
        }
    }
    /* native pill destination: top-centred, ~100-200 x 25-50 pt */
    if (f.size.width >= 100.0 && f.size.width <= 200.0 && f.size.height >= 25.0 &&
        f.size.height <= 50.0 && y < 60.0 && responds(view, "setTransform:")) {
        ipos_scale_view(view, f.size.width, f.size.height, "pill", 0);
    }
    Object subs = ((Object (*)(Object, Selector))objc_msgSend)(view, sel_registerName("subviews"));
    unsigned long n = subs ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
        subs, sel_registerName("count")) : 0;
    for (unsigned long i = 0; i < n && *budget > 0; i++) {
        Object sv = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            subs, sel_registerName("objectAtIndex:"), i);
        pill_and_bar_walk(sv, depth + 1, budget, x, y);
    }
}
static void nezha_scale_top_pills(void)
{
    if (!bootarg_has("ipos=3")) return;
    Class app_cls = objc_getClass("UIApplication");
    Object app = app_cls ? send0(app_cls, "sharedApplication") : NULL;
    Object windows = app ? send0(app, "windows") : NULL;
    unsigned long count = windows ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
        windows, sel_registerName("count")) : 0;
    int budget = 400;
    for (unsigned long i = 0; i < count && budget > 0; i++) {
        Object w = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            windows, sel_registerName("objectAtIndex:"), i);
        pill_and_bar_walk(w, 0, &budget, 0, 0);
    }
}

/* Status-bar provider roots are not guaranteed to be present in
 * UIApplication.windows.  Expose the same bounded layer walk for the provider
 * object itself; this is the tree that owns the post-unlock rdar surface. */
void nezha_suppress_rdar_in_view(Object root)
{
    if (!root || !bootarg_has("ipos=3")) return;
    int budget = 400;
    pill_and_bar_walk(root, 0, &budget, 0, 0);
}

void nezha_system_island_attempt(void)
{
    if (!system_island_enabled()) return;
    /* Controller creation is intentionally one-shot, but geometry and the UIKit
     * debug surface are not: SpringBoard lays out the status scene again when the
     * device is unlocked and after each aperture state transition.  Keep the
     * maintenance pass alive after the controller attempt has finished, otherwise
     * the portal returns to its native 125x36.7 frame exactly at desktop unlock. */
    if (finished) {
        if (bootarg_has("ipos=3")) {
            install_container_scale();
            nezha_suppress_rdar_bar();
            nezha_scale_top_pills();
        }
        return;
    }
    attempts++;
    install_canvas_override();
    install_container_scale();
    nezha_suppress_rdar_bar();
    nezha_scale_top_pills();

    /* THE GATE MUST BE PROBED AND FORCED FIRST.
     *
     * -[SBSystemApertureController initWithWindowScene:] is what returns nil on a
     * subtype it does not recognise, so the cached subtype has to be corrected
     * BEFORE the controller is built. This call used to sit after the early
     * `if (!controller) return;` below, which meant that on exactly the device
     * that needs it the function returned every time and the force never ran --
     * a single boot would have logged "aperture controller still absent" forever
     * with no evidence of why.
     *
     * subtype_probe() had the SAME bug: it was called only after a controller was
     * obtained, so on this phone (where the gate rejects the subtype, which is the
     * whole reason the force exists) it never ran -- no captured log contains a
     * single "subtype probe:" line, and the runtime value at SBF+0x4ea20fd0 has
     * therefore never been observed on the device. That value decides whether the
     * force may write at all, so it is read unconditionally now.
     * subtype_force_if_confirmed() is idempotent and refuses unless the cached value
     * is the artwork subtype 2436 (or is already one the gate accepts). */
    subtype_probe();
    subtype_force_if_confirmed();

    Object scene = main_display_scene();
    if (!scene) {
        if (attempts == 1 || (attempts % 50) == 0)
            NEZHA_LOG("attempt %u: no main display window scene yet", attempts);
        return;
    }
    Object controller = ensure_aperture_controller(scene);
    if (!controller) {
        if (attempts == 1 || (attempts % 20) == 0)
            NEZHA_LOG("attempt %u: aperture controller still absent", attempts);
        return;
    }
    /* WHERE THE ARBITER COMES FROM (instruction stream, 2026-11-23):
     *   -[SBSystemApertureController createHighLevelSystemApertureWindowWithWindowScene:]
     *     0x1c5e8ee3c  bl 0x1c6229c40   ; _objc_msgSend$associatedWindowScene
     *     0x1c5e8ee48  bl 0x1c62a4400   ; _objc_msgSend$traitsArbiter
     *     0x1c5e8ee58  cbz x22, 0x1c5e8efd0   ; nil -> assertion at .m:229
     * so the arbiter is `[controller.associatedWindowScene traitsArbiter]`, and at 22 s of
     * boot that scene has not been given one yet. The previous build tried ONCE, at
     * attempt 2, and gave up -- which is why `done after` was 0 and no window existed.
     * This version retries on every layout callback, logging the arbiter it sees. */
    if (!window_created) {
        window_attempts++;
        Object scene_arbiter = responds(scene, "traitsArbiter") ? send0(scene, "traitsArbiter") : NULL;
        if (!scene_arbiter) {
            /* Nothing arbiter-shaped on the scene yet: fall back to the controller's own
             * ivars (this also keeps the ivar-name dump in the log). */
            scene_arbiter = arbiter_value_of(controller, "controller");
        }
        Object ctx = NULL, ctx_arbiter = NULL;
        Object delegate = send0(scene, "_abstractWindowSceneDelegate");
        if (delegate) ctx = send0(delegate, "_sbWindowSceneContext");
        if (ctx && responds(ctx, "traitsArbiter")) ctx_arbiter = send0(ctx, "traitsArbiter");
        if (window_attempts <= 6 || (window_attempts % 10) == 0) {
            NEZHA_LOG("window attempt %d: scene traitsArbiter=%p (responds %d), "
                      "context traitsArbiter=%p, associatedWindowScene responds=%d",
                      window_attempts, scene_arbiter,
                      responds(scene, "traitsArbiter") ? 1 : 0, ctx_arbiter,
                      responds(controller, "setAssociatedWindowScene:") ? 1 : 0);
        }
        /* Measured 2026-11-23 19:45 (epoch 1795434187): the scene's traitsArbiter was
         * NON-nil on every attempt, and the call STILL asserted -- because the method
         * reads `[<an intermediate object>.associatedWindowScene traitsArbiter]`, not the
         * scene we pass. Until that link is understood, the call runs only when asked for
         * explicitly; an assertion here kills SpringBoard 80 times. */
        if (!bootarg_has("win=1")) {
            /* No arbiter yet: the scene has not finished wiring itself. Keep the loop
             * alive so a later callback can succeed; the assertion must never be reached. */
            if (window_attempts >= 24) {
                NEZHA_LOG("window: gave up after %d attempts (scene has no traitsArbiter)",
                          window_attempts);
            }
        } else {
            if (responds(controller, "setAssociatedWindowScene:")) {
                ((void (*)(Object, Selector, Object))objc_msgSend)(
                    controller, sel_registerName("setAssociatedWindowScene:"), scene);
                NEZHA_LOG("window: set associatedWindowScene to the main display scene");
            }
            if (responds(controller,
                         "createHighLevelSystemApertureWindowWithWindowScene:")) {
                _Bool ok = ((_Bool (*)(Object, Selector, Object))objc_msgSend)(
                    controller,
                    sel_registerName("createHighLevelSystemApertureWindowWithWindowScene:"),
                    scene);
                window_created = ok ? 1 : 0;
                NEZHA_LOG("window: createHighLevel... -> %d (arbiter %p, attempt %d)",
                          ok ? 1 : 0, scene_arbiter, window_attempts);
            }
        }
    }
    /* THE SYSTEM DRAWS ITS OWN ISLAND AT ITS OWN SIZE.
     *
     * Evidence 2026-11-23 20:42 (epoch 1795437523): the constructor-level subtype force
     * made SpringBoard create the aperture itself (`window=created`), the element view is
     * 70x26 (`island view: built 70x26 black capsule, radius 13`), and the frame still shows
     * a 128x38 black capsule at x=124..251 -- because subtype 2556 is the iPhone 14 Pro
     * profile, whose island is 126x37 pt, so the host lays ITS window out at that size and
     * our provided view sits inside it. The user's black mask is 70x26, so the window has to
     * be scaled/centred the way VisibleIsland does it (frame/transform on
     * SBSystemApertureWindow).
     *
     * Applied on the first few layout callbacks (the host rewrites its own frame during
     * layout, so a single early attempt would be undone).                                 */
    /* Re-applied on every pass: the host re-runs its own layout after we change a window,
     * and the first version stopped after one attempt -- the pixels kept the host size
     * (measured 22:18 epoch 1795443266: frame still 128x38 while our logged frame was 70x26,
     * because a second SBSystemApertureWindow stayed unscaled). */
    /* OFF by default since 22:42: with the window scaled, the host stopped asking for the
     * element view at all (`island view: built` 0 in e19d and e19e, against 1 in e18z which
     * did not scale), so the transform breaks the element pipeline. Kept behind `ipos=1` for
     * the size experiment; the element pipeline matters more than the window frame. */
    /* ipos=1 / ipos=2: size every SBSystemApertureWindow (or its island subview).
     * Re-applied on every layout pass while the experiment is on (bounded at 120 passes so a
     * stuck layout loop cannot spin forever): SpringBoard rewrites its own frame during
     * layout, and the 22:18 measurement showed a single early attempt is undone. The old
     * gate stopped at pass 5, which is why "scaled" could be logged once and never again.
     * See the helper comment for the assignment bugs this replaces. */
    if (window_created && attempts <= 120 && bootarg_has("island_hide=1"))
        island_hide_pass();
    if (window_created && attempts <= 120 && bootarg_has("island2=1") &&
        (bootarg_has("ipos=1") || bootarg_has("ipos=2"))) {
        int log_pass = attempts <= 3 || (attempts % 10) == 0;
        Class app_cls = objc_getClass("UIApplication");
        Object app = app_cls ? send0(app_cls, "sharedApplication") : NULL;
        Object windows = app ? send0(app, "windows") : NULL;
        unsigned long count = windows ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
            windows, sel_registerName("count")) : 0;
        int aperture_windows = 0;
        int scaled_any = 0;
        int window_mode = bootarg_has("ipos=1");
        for (unsigned long i = 0; i < count; i++) {
            Object w = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
                windows, sel_registerName("objectAtIndex:"), i);
            if (!w) continue;
            const char *cls = class_getName(object_getClass(w));
            Rect f = ((Rect (*)(Object, Selector))objc_msgSend)(w, sel_registerName("frame"));
            if (log_pass) {
                NEZHA_LOG("window[%lu] %s frame {{%.1f,%.1f},{%.1f,%.1f}}", i, cls,
                          f.origin.x, f.origin.y, f.size.width, f.size.height);
            }
            /* Exact class family: "Aperture" alone also matches controller/settings classes. */
            if (!strstr(cls, "SystemApertureWindow")) continue;
            aperture_windows++;
            if (window_mode) {
                /* Compact host only: an expanded window (height > 60) must keep its layout. */
                if (f.size.width >= 60.0 && f.size.width <= 200.0 &&
                    f.size.height >= 20.0 && f.size.height <= 60.0) {
                    scaled_any += ipos_scale_view(w, f.size.width, f.size.height, "aperture", i);
                } else if (log_pass) {
                    NEZHA_LOG("aperture[%lu] skipped: frame %.1fx%.1f is not a compact host",
                              i, f.size.width, f.size.height);
                }
            } else {
                Object subs = ((Object (*)(Object, Selector))objc_msgSend)(
                    w, sel_registerName("subviews"));
                unsigned long n = subs ? ((unsigned long (*)(Object, Selector))objc_msgSend)(
                    subs, sel_registerName("count")) : 0;
                int window_scaled = 0;
                for (unsigned long k = 0; k < n && k < NEZHA_IPOS_MAX_SUBVIEWS; k++) {
                    Object sv = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
                        subs, sel_registerName("objectAtIndex:"), k);
                    if (!sv) continue;
                    Rect sf = ((Rect (*)(Object, Selector))objc_msgSend)(sv, sel_registerName("frame"));
                    /* bounds stays untransformed, so an already-scaled subview is still
                     * matched (and re-centred) on later passes instead of disappearing from
                     * the 108..140 range. */
                    double bw = sf.size.width, bh = sf.size.height;
                    if (responds(sv, "bounds")) {
                        Rect sb = ((Rect (*)(Object, Selector))objc_msgSend)(
                            sv, sel_registerName("bounds"));
                        if (sb.size.width > 1.0 && sb.size.height > 1.0) {
                            bw = sb.size.width;
                            bh = sb.size.height;
                        }
                    }
                    if (bw >= 108.0 && bw <= 140.0 && bh >= 28.0 && bh <= 46.0) {
                        window_scaled += ipos_scale_view(sv, bw, bh, "island view", k);
                    }
                }
                scaled_any += window_scaled;
                if (!window_scaled && log_pass) {
                    NEZHA_LOG("aperture[%lu] no 108..140 x 28..46 subview (%lu total)", i, n);
                }
            }
        }
        if (!aperture_windows) {
            if (log_pass) {
                NEZHA_LOG("ipos: no SBSystemApertureWindow among %lu (mask-only pixels)", count);
            }
        } else if (log_pass) {
            NEZHA_LOG("ipos: %d aperture window(s), scaled=%d, target=%.1fx%.1f @ %.1f,%.1f",
                      aperture_windows, scaled_any, NEZHA_IPOS_W, NEZHA_IPOS_H,
                      NEZHA_IPOS_CX, NEZHA_IPOS_CY);
        }
    }
    /* Open Clock once so a real Live Activity is one tap away (Timer -> Start). The island is
     * driven by client activities (chronod -> SAUI, §50.1), and a hand-registered element is
     * never displayed, so the cheapest producer on this port is the system Clock app. Opened
     * through LSApplicationWorkspace so no SpringBoard-private launch API is involved. */
    if (!clock_launched && attempts == 3 && bootarg_has("icl=1")) {
        clock_launched = 1;
        Class ws_cls = objc_getClass("LSApplicationWorkspace");
        Object ws = ws_cls ? send0(ws_cls, "defaultWorkspace") : NULL;
        if (ws) {
            _Bool ok = ((_Bool (*)(Object, Selector, Object))objc_msgSend)(
                ws, sel_registerName("openApplicationWithBundleID:"),
                nezha_string("com.apple.mobiletimer"));
            NEZHA_LOG("clock: openApplicationWithBundleID com.apple.mobiletimer -> %d", ok ? 1 : 0);
        } else {
            NEZHA_LOG("clock: LSApplicationWorkspace unavailable");
        }
    }
    /* START A REAL TIMER so a real Live Activity exists (the aperture's content comes from
     * client activities, §50.1). ClockAngel.app carries the timer's island UI packages
     * (timer-compact-left.ca / timer-expanded-playpause.ca), so a running timer is exactly the
     * thing the system should present. MobileTimer.framework's MTTimerManager talks to
     * mobiletimerd (already running) over XPC; the timer's STATE in -initWithState:duration:
     * is what makes it run, and addTimer: publishes it. */
    if (!timer_started && attempts == 4 && bootarg_has("itm=1")) {
        timer_started = 1;
        void *handle = dlopen("/System/Library/PrivateFrameworks/MobileTimer.framework/MobileTimer", 2);
        NEZHA_LOG("timer: dlopen MobileTimer -> %p", handle);
        Class mgr_cls = objc_getClass("MTTimerManager");
        Class timer_cls = objc_getClass("MTTimer");
        if (mgr_cls && timer_cls) {
            Object mgr = send0(((Object (*)(Object, Selector))objc_msgSend)(
                                   mgr_cls, sel_registerName("alloc")),
                               sel_registerName("init"));
            Object dur = send0(mgr_cls, "defaultDuration");
            Object timer = ((Object (*)(Object, Selector, long, Object))objc_msgSend)(
                ((Object (*)(Object, Selector))objc_msgSend)(timer_cls, sel_registerName("alloc")),
                sel_registerName("initWithState:duration:"), 1, dur);
            NEZHA_LOG("timer: manager %p duration %p timer %p", mgr, dur, timer);
            if (mgr && timer) {
                _Bool ok = ((_Bool (*)(Object, Selector, Object))objc_msgSend)(
                    mgr, sel_registerName("addTimer:"), timer);
                Object cur = send0(mgr, "currentTimer");
                long state = ((long (*)(Object, Selector))objc_msgSend)(timer, sel_registerName("state"));
                NEZHA_LOG("timer: addTimer -> %d, state %ld, currentTimer %p", ok ? 1 : 0, state, cur);
                /* ClockAngel IS the island host for the timer: its binary carries
                 * systemApertureElementProvider, <SBUISystemApertureElement>,
                 * <SBUISystemApertureAccessoryView> and "Aperture Controller Going into AOD mode".
                 * It observes the timer data store, so a running timer plus a running ClockAngel
                 * should put the timer into the aperture. ClockAngel lives in /Applications (a
                 * SYSTEM app), so LaunchServices has a much better chance than with the
                 * containerised Clock app. */
                Class ws_cls = objc_getClass("LSApplicationWorkspace");
                Object ws = ws_cls ? send0(ws_cls, "defaultWorkspace") : NULL;
                if (ws) {
                    _Bool launched = ((_Bool (*)(Object, Selector, Object))objc_msgSend)(
                        ws, sel_registerName("openApplicationWithBundleID:"),
                        nezha_string("com.apple.ClockAngel"));
                    NEZHA_LOG("clockangel: openApplicationWithBundleID -> %d", launched ? 1 : 0);
                }
                /* Second launch path: LSApplicationWorkspace answers 0 for both the containerised
                 * Clock and the /Applications ClockAngel (measured 02:17), so try FrontBoard's
                 * FBSSystemService with an empty options dictionary. The completion block is nil;
                 * if that is not tolerated this boot crashes SpringBoard and the next boot
                 * without itm=1 is unaffected. */
                Class fbs_cls = objc_getClass("FBSSystemService");
                Class opt_cls = objc_getClass("FBSOpenApplicationOptions");
                Class dict_cls = objc_getClass("NSDictionary");
                Object svc = fbs_cls ? send0(fbs_cls, "sharedService") : NULL;
                Object dict = dict_cls ? send0(dict_cls, "dictionary") : NULL;
                Object opts = (opt_cls && dict) ? ((Object (*)(Object, Selector, Object))objc_msgSend)(
                    opt_cls, sel_registerName("optionsWithDictionary:"), dict) : NULL;
                if (svc && opts) {
                    ((void (*)(Object, Selector, Object, Object, void *))objc_msgSend)(
                        svc, sel_registerName("openApplication:options:withResult:"),
                        nezha_string("com.apple.ClockAngel"), opts, NULL);
                    NEZHA_LOG("clockangel: FBSSystemService openApplication sent (nil block)");
                } else {
                    NEZHA_LOG("clockangel: FBSSystemService/options unavailable (%p/%p)", svc, opts);
                }
            }
        } else {
            NEZHA_LOG("timer: MTTimerManager/MTTimer missing");
        }
    }
    if (island_probe_enabled()) report_default_island_frame(controller);
    nezha_island_element_register(controller);
    /* A screenshot AFTER the kernel self-test has opened Control Center: NSTimer needs no
     * blocks (the shim is built -std=c11 without -fblocks), and 78 s lands a few seconds after
     * `pandora_selftest=60`'s CC step (~73 s). The shot goes to SpringBoard's own tmp dir and
     * the path is logged, which is what lets us measure the Control Center layout. */
    if (!shot_scheduled && bootarg_has("ishot=1")) {
        shot_scheduled = 1;
        Object timer_cls = objc_getClass("NSTimer");
        if (timer_cls) {
            extern Object nezha_island_element(void);
            Object target = nezha_island_element();
            if (target) {
                ((Object (*)(Object, Selector, double, Object, Selector, Object, _Bool))objc_msgSend)(
                    timer_cls, sel_registerName("scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:"),
                    45.0, target, sel_registerName("nezhaSnapshotTick:"), NULL, 0);
                NEZHA_LOG("shot: delayed CC dump in 45 s (target=element)");
            } else {
                NEZHA_LOG("shot: no element object for the timer");
            }
        }
    }
    /* No UIGraphics snapshot here: it crashed SpringBoard four times in the 02:5x boots and
     * the sandbox never let the file reach /private/var/tmp anyway. The delayed tick only
     * introspects the view tree (no drawing), which is what the coordinate hunt needs. */
    /* Keep the attempt loop alive when the window was not created: the scene wires the
     * arbiter on its own schedule, and `finished` used to stop every retry. */
    if (attempts >= 5 || window_attempts >= 24) {
        finished = 1;
        NEZHA_LOG("done after %u layout callback(s), %u window attempt(s) (window=%s)",
                  attempts, window_attempts, window_created ? "created" : "absent");
    }
}

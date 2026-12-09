/* Wallpaper fallback hook for the Nezha iOS 16 port.
 *
 * Root cause this addresses (docs/WALLPAPER_RENDER_HOOK_2026-11-28.md): HOME
 * shows the constant #057FFF because -[PBUIWallpaperRemoteViewController
 * _updateFallbackView] paints the wallpaper's legibility contentColor, and the
 * poster provider (PridePosterExtension) never delivers an image. The colour
 * itself is runtime data, not a Mach-O constant, so a byte patch is impossible.
 *
 * This hook keeps the original implementation and, after it returns, replaces
 * only the fallback view's background colour with a pattern colour built from a
 * real image (H1). With `nezha_wallpaper_fallback=2` it also returns that image
 * from -[PBUIWallpaperView _fallbackImageWithOriginalSize:] (H2).
 *
 * Safety:
 *   - Off unless the boot argument `nezha_wallpaper_fallback=1|2` is present.
 *   - SpringBoard only; every other process returns immediately.
 *   - Every class/selector/type-encoding used is checked first; on any mismatch
 *     the hook installs nothing and the original contentColor stays visible.
 *   - The original IMP is always called before the override, and the method
 *     table entry is de-duplicated so an inherited Method cannot be replaced
 *     twice (that would make the saved IMP point at the hook itself).
 *   - Every objc_msgSend call that carries arguments goes through an exact,
 *     non-variadic prototype. On arm64-apple, arguments to a variadic
 *     function are passed on the stack; objc_msgSend is declared `...` here,
 *     so a plain `objc_msgSend(receiver, sel, arg)` would leave the callee's
 *     x2/d0 holding stale data. That is what crashed the 2026-11-28 boot:
 *     the first `stringWithUTF8String:` call did strlen() on an argument that
 *     was never in x2. See docs/WALLPAPER_HOOK_FIX_2026-11-28.md §2.
 *
 * This object is compiled by tools/build_nezha_statusbar.py with the same
 * freestanding rule as statusbar.c (-std=c11, no sysroot), so libc and ObjC
 * runtime entry points are declared here instead of pulled from headers.
 */
typedef unsigned long size_t;
typedef void *Object;
typedef void *Selector;
typedef void *Method;
typedef void *Implementation;
typedef struct { double width, height; } Size;
typedef struct { double x, y; } Point;
typedef struct { Point origin; Size size; } Rect;

typedef struct {
    Method method;
    Implementation original;
} HookedMethod;

extern Object objc_getClass(const char *);
extern Object object_getClass(Object);
extern const char *class_getName(Object);
extern Selector sel_registerName(const char *);
extern Object objc_msgSend(Object, Selector, ...);
extern Method class_getInstanceMethod(Object, Selector);
extern const char *method_getTypeEncoding(Method);
extern Implementation method_getImplementation(Method);
extern Implementation method_setImplementation(Method, Implementation);
extern void *dlopen(const char *, int);
extern const char *dlerror(void);
extern const char *getprogname(void);
extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
extern int access(const char *, int);
extern int strcmp(const char *, const char *);
extern char *strstr(const char *, const char *);
extern size_t strlen(const char *);
extern int snprintf(char *, size_t, const char *, ...);
extern double fabs(double);
extern void syslog(int, const char *, ...);
extern int dprintf(int, const char *, ...);
extern int nezha_poster_boot_path(char *, size_t);

/* Exact prototypes for objc_msgSend. Required on arm64-apple: a variadic
 * call puts every variadic argument on the stack, while the real method IMP
 * reads them from x2..x7 / d0..d7. See the file header. */
typedef Object (*Send0)(Object, Selector);
typedef Object (*Send1)(Object, Selector, Object);
typedef Object (*SendPtr)(Object, Selector, const void *);
typedef Object (*Send2d)(Object, Selector, Object, double);
typedef long (*SendInteger)(Object, Selector);
typedef double (*SendDouble)(Object, Selector);
typedef Size (*SendSize)(Object, Selector);
typedef Rect (*SendRect)(Object, Selector);
typedef void (*SendVoid0)(Object, Selector);
typedef void (*SendVoid1)(Object, Selector, Object);

#define NEZHA_RTLD_NOW 0x2
#define NEZHA_RTLD_LOCAL 0x4

/* ---- boot arguments ---------------------------------------------------- */

static int bootarg_int(const char *name, int fallback)
{
    char args[2048];
    size_t length = sizeof args - 1;
    args[sizeof args - 1] = 0;
    if (sysctlbyname("kern.bootargs", args, &length, (void *)0, 0) != 0)
        return fallback;
    args[sizeof args - 1] = 0;
    size_t n = 0;
    while (name[n]) n++;
    const char *at = strstr(args, name);
    if (!at) return fallback;
    int value = 0;
    const char *p = at + n;
    while (*p >= '0' && *p <= '9') value = value * 10 + (*p++ - '0');
    return value;
}

/* Copy the value of `name` (which must include the trailing '=') up to the
 * next space. Boot arguments cannot carry spaces, so a path with a space is
 * rejected by construction and the default path is used instead. */
static int bootarg_text(const char *name, char *out, size_t capacity)
{
    char args[2048];
    size_t length = sizeof args - 1;
    args[sizeof args - 1] = 0;
    if (capacity < 2) return 0;
    out[0] = 0;
    if (sysctlbyname("kern.bootargs", args, &length, (void *)0, 0) != 0)
        return 0;
    args[sizeof args - 1] = 0;
    const char *at = strstr(args, name);
    if (!at) return 0;
    at += strlen(name);
    size_t n = 0;
    while (*at && *at != ' ' && *at != '\t' && n + 1 < capacity) out[n++] = *at++;
    out[n] = 0;
    return n > 0;
}

/* ---- selector / class lookup with existence checks --------------------- */

static int has_instance(Object cls, const char *name)
{
    return cls && class_getInstanceMethod(cls, sel_registerName(name));
}

static int has_class_method(Object cls, const char *name)
{
    return cls && class_getInstanceMethod(object_getClass(cls), sel_registerName(name));
}

static Object send_object(Object receiver, const char *name)
{
    return ((Send0)objc_msgSend)(receiver, sel_registerName(name));
}

static void send_release(Object object)
{
    if (object) ((SendVoid0)objc_msgSend)(object, sel_registerName("release"));
}

/* Bounded stage diagnostics: every stage prints once per process, so the
 * crash window can be located from a single boot log without flooding. */
enum {
    ST_INSTALL = 0,
    ST_ORIG_ENTER,
    ST_ORIG_RETURN,
    ST_VARIANT_SKIP,
    ST_VIEW,
    ST_BOUNDS,
    ST_ENSURE,
    ST_DATA,
    ST_PROBE,
    ST_DECODE,
    ST_READY,
    ST_APPLY,
    ST_APPLY_SKIP,
    ST_FAIL,
    ST_COUNT
};

static unsigned g_stage_seen;

static int stage_first(int stage)
{
    if (stage < 0 || stage >= ST_COUNT) return 0;
    if (g_stage_seen & (1u << stage)) return 0;
    g_stage_seen |= 1u << stage;
    return 1;
}

/* ---- wallpaper image cache -------------------------------------------- */

static Object g_data;                 /* NSData, retained for rescaling */
static Object g_image;                /* UIImage at g_scaled_width points */
static double g_pixel_width;
static double g_scaled_width;
static int g_load_failed;
static int g_apply_logged;
static char g_source_path[256];

static const char *const kDefaultPaths[] = {
    "/var/mobile/Library/NezhaWallpaper/wallpaper.jpg",
    "/var/mobile/Library/NezhaWallpaper/wallpaper.png",
};

static Object new_object(Object cls, const char *selector, Object argument)
{
    Object allocated = ((Send0)objc_msgSend)(cls, sel_registerName("alloc"));
    return allocated ? ((Send1)objc_msgSend)(allocated, sel_registerName(selector), argument) : (Object)0;
}

static Object new_image_at_scale(Object cls, Object data, double scale)
{
    Object allocated = ((Send0)objc_msgSend)(cls, sel_registerName("alloc"));
    return allocated ? ((Send2d)objc_msgSend)(allocated, sel_registerName("initWithData:scale:"),
                                              data, scale) : (Object)0;
}

/* Load the first readable candidate once; decode at the scale that makes the
 * image exactly `width` points wide so colorWithPatternImage: painted on a
 * view of that width tiles exactly once instead of repeating. */
static void ensure_image(double width, Object UIImageClass, Object NSDataClass, Object NSStringClass)
{
    if (g_scaled_width == width && g_image) return;
    if (g_load_failed && !g_data) return;
    if (!(width >= 1.0 && width <= 4096.0)) return;   /* also rejects NaN */
    if (!g_data) {
        if (!g_source_path[0] && !bootarg_text("nezha_wallpaper_path=", g_source_path, sizeof g_source_path)) {
            /* The pack installs a real PNG at kDefaultPaths[1]; prefer it over
             * the poster store so a stale manifest/poster cannot win. */
            if (access(kDefaultPaths[1], 4 /* R_OK */) == 0)
                snprintf(g_source_path, sizeof g_source_path, "%s", kDefaultPaths[1]);
            else if (!nezha_poster_boot_path(g_source_path, sizeof g_source_path))
                snprintf(g_source_path, sizeof g_source_path, "%s", kDefaultPaths[0]);
        }
        if (stage_first(ST_ENSURE))
            dprintf(2, "NEZHA wallpaper hook: stage=ensure path=%s width=%.0f\n", g_source_path, width);
        const char *candidates[2];
        unsigned count = 0;
        candidates[count++] = g_source_path;
        if (strcmp(g_source_path, kDefaultPaths[0]) == 0) candidates[count++] = kDefaultPaths[1];
        for (unsigned i = 0; i < count && !g_data; i++) {
            Object path = ((SendPtr)objc_msgSend)(NSStringClass, sel_registerName("stringWithUTF8String:"),
                                                  candidates[i]);
            if (!path) continue;
            Object data = new_object(NSDataClass, "initWithContentsOfFile:", path);
            if (data) {
                g_data = data;
                if (strcmp(g_source_path, candidates[i]) != 0)
                    snprintf(g_source_path, sizeof g_source_path, "%s", candidates[i]);
                if (stage_first(ST_DATA))
                    dprintf(2, "NEZHA wallpaper hook: stage=data %s\n", candidates[i]);
            }
        }
        if (!g_data) {
            g_load_failed = 1;
            dprintf(2, "NEZHA wallpaper hook: no image at %s; keeping contentColor\n", g_source_path);
            return;
        }
        Object probe = new_object(UIImageClass, "initWithData:", g_data);
        if (!probe) {
            g_load_failed = 1;
            dprintf(2, "NEZHA wallpaper hook: image data is not decodable; keeping contentColor\n");
            return;
        }
        Size points = ((SendSize)objc_msgSend)(probe, sel_registerName("size"));
        double scale = ((SendDouble)objc_msgSend)(probe, sel_registerName("scale"));
        g_pixel_width = points.width * (scale > 0.0 ? scale : 1.0);
        send_release(probe);
        if (stage_first(ST_PROBE))
            dprintf(2, "NEZHA wallpaper hook: stage=probe points=%.0fx%.0f scale=%.3f px=%.0f\n",
                    points.width, points.height, scale, g_pixel_width);
        if (!(g_pixel_width >= 1.0 && g_pixel_width <= 32768.0)) {
            g_load_failed = 1;
            dprintf(2, "NEZHA wallpaper hook: image reports an empty or absurd size (%.0f px)\n", g_pixel_width);
            return;
        }
    }
    double target = g_pixel_width / width;
    if (!(target >= 0.05 && target <= 8.0)) {   /* refuse absurd scaling, NaN included */
        if (stage_first(ST_FAIL))
            dprintf(2, "NEZHA wallpaper hook: stage=decode_refused target=%.3f width=%.0f\n", target, width);
        return;
    }
    if (stage_first(ST_DECODE))
        dprintf(2, "NEZHA wallpaper hook: stage=decode target=%.3f width=%.0f\n", target, width);
    Object image = new_image_at_scale(UIImageClass, g_data, target);
    if (!image) {
        if (stage_first(ST_FAIL))
            dprintf(2, "NEZHA wallpaper hook: stage=decode_fail target=%.3f\n", target);
        return;
    }
    if (g_image) send_release(g_image);
    g_image = image;
    g_scaled_width = width;
    dprintf(2, "NEZHA wallpaper hook: %s loaded, %.0f px wide, scale %.3f for %.0f pt\n",
            g_source_path, g_pixel_width, target, width);
}

/* ---- H1: _updateFallbackView ------------------------------------------- */

static HookedMethod g_hooked[4];
static int g_hooked_count;

static Implementation original_for(Object self, Selector selector)
{
    Method method = class_getInstanceMethod(object_getClass(self), selector);
    if (!method) return (Implementation)0;
    for (int i = 0; i < g_hooked_count; i++)
        if (g_hooked[i].method == method) return g_hooked[i].original;
    if (stage_first(ST_FAIL))
        dprintf(2, "NEZHA wallpaper hook: stage=orig_missing class=%s\n",
                class_getName(object_getClass(self)));
    return (Implementation)0;
}

static int g_mode;
static Object g_UIViewClass;
static Object g_UIColorClass;
static Object g_UIImageClass;
static Object g_NSDataClass;
static Object g_NSStringClass;

static void apply_pattern_background(Object view)
{
    if (!g_image) {
        if (stage_first(ST_APPLY_SKIP))
            dprintf(2, "NEZHA wallpaper hook: stage=apply_skip no_image\n");
        return;
    }
    Object color = ((Send1)objc_msgSend)(g_UIColorClass, sel_registerName("colorWithPatternImage:"), g_image);
    if (!color) {
        if (stage_first(ST_FAIL))
            dprintf(2, "NEZHA wallpaper hook: stage=apply_fail pattern_color\n");
        return;
    }
    ((SendVoid1)objc_msgSend)(view, sel_registerName("setBackgroundColor:"), color);
    if (!g_apply_logged) {
        g_apply_logged = 1;
        dprintf(2, "NEZHA wallpaper hook: fallback background replaced with %s\n", g_source_path);
    }
}

static void hooked_update_fallback(Object self, Selector selector)
{
    if (stage_first(ST_ORIG_ENTER))
        dprintf(2, "NEZHA wallpaper hook: stage=orig_enter class=%s\n", class_getName(object_getClass(self)));
    Implementation original = original_for(self, selector);
    if (original) ((SendVoid0)original)(self, selector);
    else if (stage_first(ST_FAIL))
        dprintf(2, "NEZHA wallpaper hook: stage=orig_skipped (no saved IMP)\n");
    if (stage_first(ST_ORIG_RETURN))
        dprintf(2, "NEZHA wallpaper hook: stage=orig_return mode=%d\n", g_mode);
    if (g_mode < 1) return;
    if (has_instance(object_getClass(self), "activeVariant")) {
        long variant = ((SendInteger)objc_msgSend)(self, sel_registerName("activeVariant"));
        if (variant < 0 || variant > 1) {
            if (stage_first(ST_VARIANT_SKIP))
                dprintf(2, "NEZHA wallpaper hook: stage=variant_skip variant=%ld\n", variant);
            return;   /* no wallpaper / unknown variant */
        }
    }
    Object view = send_object(self, "view");
    if (!view) {
        if (stage_first(ST_FAIL)) dprintf(2, "NEZHA wallpaper hook: stage=view_nil\n");
        return;
    }
    if (stage_first(ST_VIEW))
        dprintf(2, "NEZHA wallpaper hook: stage=view class=%s\n", class_getName(object_getClass(view)));
    Rect bounds = ((SendRect)objc_msgSend)(view, sel_registerName("bounds"));
    double width = bounds.size.width;
    if (stage_first(ST_BOUNDS))
        dprintf(2, "NEZHA wallpaper hook: stage=bounds x=%.1f y=%.1f w=%.1f h=%.1f\n",
                bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height);
    if (!(width >= 1.0 && width <= 4096.0)) width = 375.0;   /* NaN/empty -> phone width */
    ensure_image(width, g_UIImageClass, g_NSDataClass, g_NSStringClass);
    apply_pattern_background(view);
}

/* ---- H2: _fallbackImageWithOriginalSize: ------------------------------- */

static void *hooked_fallback_image(Object self, Selector selector, Size size)
{
    if (g_mode >= 2 && g_image) return g_image;   /* caller scales to `size` */
    Implementation original = original_for(self, selector);
    if (!original) return (Object)0;
    return ((void *(*)(Object, Selector, Size))original)(self, selector, size);
}

/* ---- installation ------------------------------------------------------ */

static int install_one(Object cls, const char *selector, Implementation replacement,
                       const char *required_encoding, int requires_view, const char *label)
{
    Method method = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : (Method)0;
    if (!method) {
        dprintf(2, "NEZHA wallpaper hook: %s method unavailable; skipped\n", label);
        return 0;
    }
    if (requires_view && !has_instance(cls, "view")) {
        dprintf(2, "NEZHA wallpaper hook: %s has no -view; skipped\n", label);
        return 0;
    }
    const char *encoding = method_getTypeEncoding(method);
    if (!encoding) {
        dprintf(2, "NEZHA wallpaper hook: %s has no type encoding; skipped\n", label);
        return 0;
    }
    if (required_encoding && !strstr(encoding, required_encoding)) {
        dprintf(2, "NEZHA wallpaper hook: %s ABI mismatch (%s); skipped\n", label, encoding);
        return 0;
    }
    for (int i = 0; i < g_hooked_count; i++) {
        if (g_hooked[i].method == method) {
            dprintf(2, "NEZHA wallpaper hook: %s shares a Method with an installed class\n", label);
            return 0;
        }
    }
    if (g_hooked_count >= (int)(sizeof g_hooked / sizeof g_hooked[0])) return 0;
    g_hooked[g_hooked_count].original = method_getImplementation(method);
    g_hooked[g_hooked_count].method = method;
    g_hooked_count++;
    method_setImplementation(method, replacement);
    dprintf(2, "NEZHA wallpaper hook: %s installed (type %s)\n", label, encoding);
    return 1;
}

/* Every selector this file sends is checked once. A missing selector in a
 * future OS must degrade to "no hook", never to an unrecognized-selector
 * exception inside SpringBoard. */
static int prerequisites_present(void)
{
    if (!g_UIViewClass || !g_UIColorClass || !g_UIImageClass || !g_NSDataClass || !g_NSStringClass)
        return 0;
    const char *uiview[] = {"bounds", "setBackgroundColor:", "release"};
    for (unsigned i = 0; i < sizeof uiview / sizeof uiview[0]; i++)
        if (!has_instance(g_UIViewClass, uiview[i])) return 0;
    if (!has_class_method(g_UIColorClass, "colorWithPatternImage:")) return 0;
    const char *uiimage[] = {"initWithData:", "initWithData:scale:", "size", "scale", "release"};
    for (unsigned i = 0; i < sizeof uiimage / sizeof uiimage[0]; i++)
        if (!has_instance(g_UIImageClass, uiimage[i])) return 0;
    if (!has_instance(g_NSDataClass, "initWithContentsOfFile:")) return 0;
    if (!has_class_method(g_NSStringClass, "stringWithUTF8String:")) return 0;
    return 1;
}

void nezha_wallpaper_render_hook_install(void)
{
    if (strcmp(getprogname(), "SpringBoard") != 0) return;
    g_mode = bootarg_int("nezha_wallpaper_fallback=", 0);
    if (g_mode < 1) return;
    if (g_mode > 2) g_mode = 2;

    Object remote = objc_getClass("PBUIWallpaperRemoteViewController");
    Object poster = objc_getClass("PBUIPosterWallpaperRemoteViewController");
    if (!remote && !poster) {
        /* SpringBoard links PaperBoardUI (LC_LOAD_DYLIB), so this should never
         * be needed; keep one explicit load attempt for any other carrier. */
        dlopen("/System/Library/PrivateFrameworks/PaperBoardUI.framework/PaperBoardUI",
               NEZHA_RTLD_NOW | NEZHA_RTLD_LOCAL);
        remote = objc_getClass("PBUIWallpaperRemoteViewController");
        poster = objc_getClass("PBUIPosterWallpaperRemoteViewController");
    }
    g_UIViewClass = objc_getClass("UIView");
    g_UIColorClass = objc_getClass("UIColor");
    g_UIImageClass = objc_getClass("UIImage");
    g_NSDataClass = objc_getClass("NSData");
    g_NSStringClass = objc_getClass("NSString");
    if (!prerequisites_present()) {
        dprintf(2, "NEZHA wallpaper hook: UIKit prerequisites missing; hook not installed\n");
        return;
    }
    int installed = 0;
    installed += install_one(remote, "_updateFallbackView",
                             (Implementation)hooked_update_fallback, "v16@0:8", 1,
                             "PBUIWallpaperRemoteViewController _updateFallbackView");
    installed += install_one(poster, "_updateFallbackView",
                             (Implementation)hooked_update_fallback, "v16@0:8", 1,
                             "PBUIPosterWallpaperRemoteViewController _updateFallbackView");
    if (g_mode >= 2) {
        installed += install_one(objc_getClass("PBUIWallpaperView"), "_fallbackImageWithOriginalSize:",
                                 (Implementation)hooked_fallback_image, "{CGSize=dd}", 0,
                                 "PBUIWallpaperView _fallbackImageWithOriginalSize:");
    }
    dprintf(2, "NEZHA wallpaper hook: mode=%d installed=%d classes(remote=%d poster=%d)\n",
            g_mode, installed, remote != 0, poster != 0);
    syslog(5, "NEZHA wallpaper hook: mode=%d installed=%d", g_mode, installed);
}
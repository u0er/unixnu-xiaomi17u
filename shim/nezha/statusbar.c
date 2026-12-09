/* A small Metal bundle entry point: retain the real renderer and adjust only
 * SpringBoard's existing 375-point status-bar profile around the static mask.
 * Also avoid a synchronous emergency-callback query while cellular is unavailable.
 * No replacement clock, battery reading, UIKit library, or island interaction. */
#include "metal_ios16.h"

typedef void *Object;
typedef void *Selector;
typedef void *Method;
typedef void (*Implementation)(void);
typedef struct { double top, left, bottom, right; } Insets;
typedef struct { double x, y; } Point;
typedef struct { double width, height; } Size;
typedef struct { Point origin; Size size; } Rect;

extern void *dlopen(const char *, int);
extern const char *dlerror(void);
extern const char *getprogname(void);
extern void nezha_wallpaper_location_install(void);
/* island.c: instantiate SpringBoard's own System Aperture (Dynamic Island) when the
 * boot argument nezha_system_island=1 asks for it. No-op otherwise. */
extern void nezha_system_island_attempt(void);
extern void nezha_suppress_rdar_in_view(Object root);
/* media_routes.c: stop SpringBoard's AirPlay/Now-Playing route enumeration from
 * invoking a NULL block (proved cause of the logo crash loop). No-op unless the
 * boot argument nezha_media_route_fix=1 asks for it. */
extern void nezha_media_routes_attempt(void);
extern int nezha_media_routes_install_early(void);
/* This object is built with -target arm64-apple-ios16.0 and no -isysroot, so libc
 * headers are not available; declare what the file needs (arm64 is LP64). */
typedef unsigned long size_t;
extern int strcmp(const char *, const char *);
extern void syslog(int, const char *, ...);
extern int dprintf(int, const char *, ...);
extern Object objc_getClass(const char *);
extern Object object_getClass(Object);
extern const char *class_getName(Object);
extern Object objc_msgSend(Object, Selector, ...);
extern Selector sel_registerName(const char *);
extern Method class_getInstanceMethod(Object, Selector);
extern const char *method_getTypeEncoding(Method);
extern Implementation method_getImplementation(Method);
extern Implementation method_setImplementation(Method, Implementation);
extern int class_addMethod(Object, Selector, Implementation, const char *);
extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
extern char *strstr(const char *, const char *);
/* The status bar's vertical anchor must sit on the capsule's BOTTOM edge.
 *
 * Capsule geometry (kernel nezha_draw_capsule, patch 0492): height in 375-point units
 * is nezha_island_h (default 32, i.e. the original mask), centred on row 29.5 pt. So the
 * bottom edge is 29.5 + h/2:
 *      h = 26  -> 42.5 pt   (the historical 70x26 case)
 *      h = 32  -> 45.5 pt   (the original 110x32 case)
 * The old code hardcoded 42.0, which happened to be right for 70x26 and is 3.5 pt too
 * high for 110x32 -- the status items would crowd into the mask. Now that the size is a
 * boot argument, the anchor has to follow it instead of being a constant.
 */
/* The capsule's width in 375-point units; the kernel default (patch 0492) is 110. */
static int bootarg_int(const char *name, int fallback)
{
    char args[2048] = {0};
    size_t length = sizeof args - 1;
    if (sysctlbyname("kern.bootargs", args, &length, (void *)0, 0) != 0)
        return fallback;
    size_t n = 0;
    while (name[n]) n++;
    const char *at = strstr(args, name);
    if (!at) return fallback;
    int value = 0;
    const char *p = at + n;
    while (*p >= '0' && *p <= '9') value = value * 10 + (*p++ - '0');
    return value;
}

/* Top edge of the kernel-drawn capsule, in points.
 *
 * Patch 0595 draws the capsule at `nezha_island_y` SURFACE PIXELS (default: the old
 * s->width*14/375 - (s->width*2+600)/1200 row, 40 px = 13.33 pt at 3x). The status items
 * sit on the capsule's BOTTOM edge, so the anchor is top + height. island7 passes
 * nezha_island_w=81 nezha_island_h=37 nezha_island_y=33 -> a 243x111 px pill, 11 pt from
 * the top, anchor 48.0 pt (iPhone 18 Pro Max: 81x37 pt, 13.49 mm wide). */
static double island_anchor_y(void)
{
    static double cached;
    if (cached != 0) return cached;
    int height = bootarg_int("nezha_island_h=", 32);
    if (height < 10 || height > 375) height = 32;
    int y = bootarg_int("nezha_island_y=", -1);
    double top = (y >= 0 && y <= 4096) ? y / 3.0 : 13.2;
    cached = top + height;
    return cached;
}

static Insets (*original_leading)(Object, Selector);
static Insets (*original_trailing)(Object, Selector);
static double (*original_centering)(Object, Selector);
static void (*original_teachable_layout)(Object, Selector);
static Object battery_view_class;
static Object ui_view_class;
static Insets leading(Object self, Selector selector)
{
    Insets value = original_leading(self, selector);
    value.top += 7.0;
    value.bottom -= 7.0;
    /* Keep enough width for the native clock; a larger inset shrinks its text. */
    value.left += 18.0;
    /* 2026-12-09: the installed shim reports no 18.0 constant, so this path may
     * never have run on the device. Log the real numbers: the status bar insets
     * propagate to the whole screen safeArea, and safeArea.left is what
     * UICollectionViewFlowLayout subtracts from the icon grid width. */
    {
        static int n;
        if (n < 8) {
            n++;
            dprintf(2, "NEZHA insets leading: t=%.2f l=%.2f b=%.2f r=%.2f\n",
                value.top, value.left, value.bottom, value.right);
        }
    }
    return value;
}

static Insets trailing(Object self, Selector selector)
{
    Insets value = original_trailing(self, selector);
    value.top += 7.0;
    value.bottom -= 7.0;
    /* The native 375-point profile may answer +notchSize with the iPhone X
     * 209x32 notch; load() zeros it unconditionally on this 18PM build, so the
     * offset below is 0 and Wi-Fi/battery keep their native right edge. The
     * formula stays as a guard for providers that answer a non-zero width. */
    Size notch = ((Size (*)(Object, Selector))objc_msgSend)(
        object_getClass(self), sel_registerName("notchSize"));
    int mask_width = bootarg_int("nezha_island_w=", 110);
    if (mask_width < 10 || mask_width > 375) mask_width = 110;
    double offset = notch.width > mask_width ? (notch.width - mask_width) / 4.0 : 0;
    value.left -= offset;
    value.right += offset;
    {
        static int n;
        if (n < 8) {
            n++;
            dprintf(2, "NEZHA insets trailing: t=%.2f l=%.2f b=%.2f r=%.2f notch=%.1f mask=%d off=%.2f\n",
                value.top, value.left, value.bottom, value.right, notch.width, mask_width, offset);
        }
    }
    return value;
}

static double clock_centering(Object self, Selector selector)
{
    /* Translation within the existing region leaves the clock's width intact. */
    return original_centering(self, selector) + 18.0;
}

static Object visible_battery(Object view, unsigned depth, unsigned *budget)
{
    if (!view || !depth || !*budget) return (Object)0;
    --*budget;
    if (((_Bool (*)(Object, Selector))objc_msgSend)(view, sel_registerName("isHidden")) ||
        ((double (*)(Object, Selector))objc_msgSend)(view, sel_registerName("alpha")) <= 0.01)
        return (Object)0;
    if (((_Bool (*)(Object, Selector, Object))objc_msgSend)(
            view, sel_registerName("isKindOfClass:"), battery_view_class)) return view;
    Object children = objc_msgSend(view, sel_registerName("subviews"));
    unsigned long count = ((unsigned long (*)(Object, Selector))objc_msgSend)(children, sel_registerName("count"));
    for (unsigned long i = 0; i < count && *budget; ++i) {
        Object child = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            children, sel_registerName("objectAtIndex:"), i);
        Object battery = visible_battery(child, depth - 1, budget);
        if (battery) return battery;
    }
    return (Object)0;
}

static Point convert_point(Object target, Point point, Object source)
{
    return ((Point (*)(Object, Selector, Point, Object))objc_msgSend)(
        target, sel_registerName("convertPoint:fromView:"), point, source);
}

/* One-shot geometry dump of the real status-bar items. The 18 Pro Max clearance
 * (time -> pill 56 pt, pill -> battery 58 pt, pill -> Wi-Fi 40 pt) can only be
 * checked from the device, and this line is the cheapest way to get the numbers
 * without a frame: the classes and frames below are the host's own layout. */
static void dump_status_item(Object view, unsigned depth, unsigned *budget, Object root)
{
    if (!view || !depth || !*budget) return;
    --*budget;
    const char *cls = class_getName(object_getClass(view));
    if (strstr(cls, "Time") || strstr(cls, "Battery") || strstr(cls, "Wifi") ||
        strstr(cls, "WiFi") || strstr(cls, "Cellular")) {
        Rect f = ((Rect (*)(Object, Selector))objc_msgSend)(view, sel_registerName("frame"));
        Point p = convert_point(root, (Point){f.origin.x, f.origin.y}, view);
        dprintf(2, "NEZHA status item: %s frame {{%.1f,%.1f},{%.1f,%.1f}} status {{%.1f,%.1f}}\n",
                cls, f.origin.x, f.origin.y, f.size.width, f.size.height, p.x, p.y);
    }
    Object subs = objc_msgSend(view, sel_registerName("subviews"));
    unsigned long n = ((unsigned long (*)(Object, Selector))objc_msgSend)(
        subs, sel_registerName("count"));
    for (unsigned long i = 0; i < n && *budget; ++i) {
        Object child = ((Object (*)(Object, Selector, unsigned long))objc_msgSend)(
            subs, sel_registerName("objectAtIndex:"), i);
        dump_status_item(child, depth - 1, budget, root);
    }
}

static void teachable_layout(Object self, Selector selector)
{
    original_teachable_layout(self, selector);
    /* Runs repeatedly during SpringBoard startup: the natural retry cadence for
     * bringing up the system aperture. Returns immediately unless enabled. */
    nezha_system_island_attempt();
    nezha_media_routes_attempt();
    Object view = objc_msgSend(self, sel_registerName("controlCenterGrabberContainerView"));
    if (!view) return;
    Point center = ((Point (*)(Object, Selector))objc_msgSend)(view, sel_registerName("center"));
    /* iOS 16 queries fittingTrailingPartIdentifier and follows that region's
     * center. Its frame already includes trailingEdgeInsets: translating x
     * again here applies a second, unrelated horizontal adjustment. */
    Object parent = objc_msgSend(view, sel_registerName("superview"));
    if (!parent) return;
    Object status = objc_msgSend(self, sel_registerName("statusBarToFollow"));
    nezha_suppress_rdar_in_view(status);
    Object battery = (Object)0;
    if (status && battery_view_class && ui_view_class &&
        ((_Bool (*)(Object, Selector, Object))objc_msgSend)(
            status, sel_registerName("isKindOfClass:"), ui_view_class)) {
        unsigned budget = 128;
        battery = visible_battery(status, 10, &budget);
    }
    double native_x = center.x;
    if (battery) {
        Rect bounds = ((Rect (*)(Object, Selector))objc_msgSend)(battery, sel_registerName("bounds"));
        if (bounds.size.width > 0 && bounds.size.height > 0) {
            Point midpoint = {bounds.origin.x + bounds.size.width / 2.0,
                              bounds.origin.y + bounds.size.height / 2.0};
            center.x = convert_point(parent, midpoint, battery).x;
        }
    }
    /* The 81x37 mask ends at surface row 144, in the native 3x profile. */
    center.y = convert_point(parent, (Point){0, island_anchor_y()}, self).y;
    ((void (*)(Object, Selector, Point))objc_msgSend)(view, sel_registerName("setCenter:"), center);
    /* Reset animations use the native placeholder as their destination. */
    Object placeholder = objc_msgSend(self, sel_registerName("controlCenterGrabberPositionPlaceholderView"));
    if (placeholder) {
        Object target = objc_msgSend(placeholder, sel_registerName("superview"));
        if (target) {
            Point point = convert_point(target, center, parent);
            ((void (*)(Object, Selector, Point))objc_msgSend)(placeholder, sel_registerName("setCenter:"), point);
        }
    }
    /* The geometry line below runs nine times per boot (measured), so this is the one reachable
     * place to take the view-tree dump in a mask-only boot: the layout callback runs once and the
     * NSTimer block never executes, but this path is hit every time. */
    if (bootarg_int("ndump=", -1) == 1) {
        static int dumped;
        if (!dumped) {
            dumped = 1;
            extern void nezha_island_dump_cc(void);
            dprintf(2, "NEZHA status: dump now (geometry path)\n");
            nezha_island_dump_cc();
        }
    }
    static unsigned found_reports, missing_reports;
    if ((battery && found_reports++ < 8) || (!battery && missing_reports++ < 4))
        dprintf(2, "NEZHA status geometry: status=%s battery=%d native_x=%.3f anchor_x=%.3f y=%.3f\n",
                status ? class_getName(object_getClass(status)) : "nil", battery != (Object)0,
                native_x, center.x, center.y);
    /* One shot, once the battery exists: the exact time/battery/Wi-Fi frames in the
     * status bar's own coordinate space. */
    static int items_dumped;
    if (status && battery && !items_dumped) {
        items_dumped = 1;
        unsigned budget = 256;
        dprintf(2, "NEZHA status items: dump now (status %s)\n",
                class_getName(object_getClass(status)));
        dump_status_item(status, 8, &budget, status);
    }
}

/* The black band at the top of this port is the iPhone X NOTCH MASK, not the island capsule:
 * UIKit asks the status bar class for +notchSize and draws a 209-pt black notch from it. With
 * `notch=0` we answer 0x0, so iOS stops drawing that band and only our own mask remains.
 * (Measured 2026-11-24 13:5x: nezha_island_w/h reach the shim -- y=34.500 for h=10 -- so the
 * capsule was already parameterised; the big shape was this notch.) */
static Size notch_zero(Object self, Selector selector)
{
    (void)self; (void)selector;
    return (Size){ 0.0, 0.0 };
}

/* UIKit's provider selector returns nil for the forced 2556 artwork subtype on
 * this port; UIKit then paints rdar://45025538 as a salmon fallback surface.
 * The Split1125 provider is present, ABI-compatible with the existing geometry
 * hooks, and is the provider that matches the 1125-wide presented surface. */
static Object (*original_provider_subclass)(Object, Selector, Object, Object);
static Object provider_subclass_for_screen(Object self, Selector selector,
                                           Object screen, Object info)
{
    Object chosen = original_provider_subclass
        ? original_provider_subclass(self, selector, screen, info) : (Object)0;
    if (chosen || bootarg_int("nezha_system_island=", 0) != 1) return chosen;
    Object fallback = objc_getClass("_UIStatusBarVisualProvider_Split1125");
    if (fallback) {
        dprintf(2, "NEZHA status: provider selector returned nil; forcing Split1125\n");
        return fallback;
    }
    return chosen;
}

static Implementation replace(Object cls, const char *name, Implementation impl)
{
    Selector selector = sel_registerName(name);
    Method method = class_getInstanceMethod(cls, selector);
    if (!method) return (Implementation)0;
    Implementation old = method_getImplementation(method);
    if (!class_addMethod(cls, selector, impl, method_getTypeEncoding(method)))
        method_setImplementation(method, impl);
    return old;
}

static _Bool no_emergency_callback(Object self, Selector selector)
{
    (void)self;
    (void)selector;
    return 0; /* Nezha has no active cellular stack in this port. */
}

static Object no_bootstrap_iccid(Object self, Selector selector)
{
    (void)self;
    (void)selector;
    return (Object)0; /* No SIM/bootstrap ICCID exists without a cellular stack. */
}

__attribute__((constructor)) static void load(void)
{
    if (!dlopen("/System/Library/Extensions/NativeAdrenoMetal.bundle/NativeAdrenoMetal", 0x2 | 0x8)) {
        syslog(3, "NEZHA status bar: Metal bundle load failed: %s", dlerror());
        return;
    }
    nezha_metal_ios16_install();
    /* Must run before SpringBoard's first render: the media route crash fires at
     * 18.7 s, earlier than the first status bar layout that would retry it. */
    nezha_media_routes_install_early();
    nezha_wallpaper_location_install();
    if (!strcmp(getprogname(), "Preferences")) {
        /* This specific About field synchronously waits on unavailable CommCenter. */
        dlopen("/System/Library/PrivateFrameworks/Settings/GeneralSettingsUI.framework/GeneralSettingsUI", 0x2 | 0x8);
        Object about = objc_getClass("PSGAboutDataSource");
        Method field = about ? class_getInstanceMethod(about, sel_registerName("_getBootStrapIccid")) : (Method)0;
        if (field && !strcmp(method_getTypeEncoding(field), "@16@0:8")) {
            replace(about, "_getBootStrapIccid", (Implementation)no_bootstrap_iccid);
            syslog(5, "NEZHA: About bootstrap ICCID unavailable without cellular");
        } else {
            syslog(3, "NEZHA: About bootstrap ICCID hook unavailable or ABI mismatch");
        }
        return;
    }
    if (strcmp(getprogname(), "SpringBoard")) return;
    Object telephony = objc_getClass("SBTelephonyManager");
    if (telephony && replace(telephony, "isInEmergencyCallbackMode", (Implementation)no_emergency_callback))
        syslog(5, "NEZHA: unavailable cellular emergency-callback query disabled");
    Object cls = objc_getClass("_UIStatusBarVisualProvider_Split1125");
    if (!cls || !class_getInstanceMethod(cls, sel_registerName("leadingEdgeInsets")) ||
        !class_getInstanceMethod(cls, sel_registerName("trailingEdgeInsets")) ||
        !class_getInstanceMethod(object_getClass(cls), sel_registerName("leadingCenteringOffset")) ||
        !class_getInstanceMethod(object_getClass(cls), sel_registerName("notchSize"))) return;
    Object split_base = objc_getClass("_UIStatusBarVisualProvider_Split");
    if (split_base) {
        original_provider_subclass = (void *)replace(
            object_getClass(split_base),
            "visualProviderSubclassForScreen:visualProviderInfo:",
            (Implementation)provider_subclass_for_screen);
        if (original_provider_subclass)
            dprintf(2, "NEZHA status: provider subclass selector hooked\n");
    }
    /* In mask-only boots the island attempt never runs, so the view-tree dump has to be
     * triggered from here: ndump=1 dumps the windows once, a second later. */
    if (bootarg_int("ndump=", -1) == 1) {
        /* Counting layout passes does not work: measured 14:4x, the callback runs ONCE per boot,
         * so `passes == 3` never held and the dump never ran. Schedule NSTimer 30 s instead and
         * let the element's existing tick take the dump (island.c already routes
         * `nezhaSnapshotTick:` to nezha_island_dump_cc; that tick only ran for ishot boots). */
        static int scheduled;
        if (!scheduled) {
            scheduled = 1;
            Object timer_cls = objc_getClass("NSTimer");
            extern Object nezha_island_element(void);
            if (timer_cls) {
                Object target = nezha_island_element();
                if (target) {
                    ((void (*)(Object, Selector, double, Object, Selector, Object, _Bool))objc_msgSend)(
                        timer_cls, sel_registerName("scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:"),
                        30.0, target, sel_registerName("nezhaSnapshotTick:"), (Object)0, 0);
                    dprintf(2, "NEZHA status: dump timer armed for 30 s\n");
                }
            }
        }
    }
    /* 18 Pro Max build: the 375-pt profile still answers +notchSize with the iPhone X
     * 209x32 notch. Two artefacts came from that number:
     *   1. UIKit draws the 209-pt black notch band from y=0, so the top of the screen is
     *      a wide black slab instead of the 81-pt Dynamic Island pill;
     *   2. trailingEdgeInsets computes (notch.width - mask)/4 = (209-81)/4 = 32 pt and
     *      moves the Wi-Fi/battery group 32 pt LEFT -- the "battery state abnormal"
     *      layout (battery squeezed against the pill, Wi-Fi dropped on some builds).
     * There is no notch on this device, so the answer is zero unconditionally. */
    Method notch = class_getInstanceMethod(object_getClass(cls), sel_registerName("notchSize"));
    if (notch) {
        method_setImplementation(notch, (Implementation)notch_zero);
        dprintf(2, "NEZHA status: +notchSize zeroed (18PM: no band, native trailing edge)\n");
    } else {
        dprintf(2, "NEZHA status: +notchSize missing; notch left as is\n");
    }
    original_centering = (void *)replace(object_getClass(cls), "leadingCenteringOffset", (Implementation)clock_centering);
    original_leading = (void *)replace(cls, "leadingEdgeInsets", (Implementation)leading);
    original_trailing = (void *)replace(cls, "trailingEdgeInsets", (Implementation)trailing);
    Object teachable = objc_getClass("CSTeachableMomentsContainerView");
    battery_view_class = objc_getClass("_UIBatteryView");
    ui_view_class = objc_getClass("UIView");
    if (teachable && class_getInstanceMethod(teachable, sel_registerName("controlCenterGrabberContainerView")) &&
        class_getInstanceMethod(teachable, sel_registerName("statusBarToFollow")) &&
        class_getInstanceMethod(teachable, sel_registerName("controlCenterGrabberPositionPlaceholderView")))
        original_teachable_layout = (void *)replace(teachable, "layoutSubviews", (Implementation)teachable_layout);
    syslog(5, "NEZHA status bar: native time and battery profile adjusted");
}

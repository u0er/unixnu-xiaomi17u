/* Nezha System Aperture element — an instrument, not a finished UI.
 *
 * Why an "instrument": the exact method signatures the System Aperture framework
 * asks of an element are protocol methods whose type encodings only exist in the
 * framework's code bytes, which we do not have (SystemApertureUI/SystemAperture are
 * in an uncaptured dyld subcache; only their symbol names were recovered — see
 * docs/research/APERTURE_SYMBOLS_2026-11-21.md). Guessing signatures wastes boot
 * windows and can corrupt registers.
 *
 * So this object answers EVERYTHING:
 *   - the handful of selectors we know it needs return sane defaults,
 *   - anything else goes through -forwardInvocation:, which LOGS the selector name
 *     and returns a safe zero/nil value.
 * One boot therefore produces the complete list of what the framework asks for,
 * in order, with arguments — after which the real implementation can be written
 * against facts instead of guesses.
 *
 * Safety: gated by boot argument `island_element=1`, installed only after the
 * aperture controller exists, and every entry point logs. It registers no UI that
 * could paint over the status bar unless the framework itself decides to show it.
 */
typedef unsigned long size_t;
#define NULL ((void *)0)

typedef void *Object;
typedef void *Selector;
typedef void *Class;
typedef void *Method;
typedef void (*Implementation)(void);
typedef struct { double x, y, width, height; } NezhaFrame;  /* -[UIView frame] */

extern Object objc_getClass(const char *);
extern Object object_getClass(Object);
extern const char *class_getName(Object);
extern Object objc_msgSend(Object, Selector, ...);
extern Selector sel_registerName(const char *);
extern int class_addMethod(Object, Selector, Implementation, const char *);
extern Method class_getInstanceMethod(Object, Selector);
extern const char *method_getTypeEncoding(Method);
extern Implementation method_getImplementation(Method);
extern Implementation method_setImplementation(Method, Implementation);
extern Class objc_allocateClassPair(Class, const char *, size_t);
extern void objc_registerClassPair(Class);
extern const char *sel_getName(Selector);
extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
extern char *strstr(const char *, const char *);
extern _Bool class_respondsToSelector(Class, Selector);
extern Object *objc_copyProtocolList(unsigned int *);
extern _Bool class_addProtocol(Class, Object);
extern void free(void *);
extern size_t strlen(const char *);
extern int dprintf(int, const char *, ...);
extern int strcmp(const char *, const char *);

#define NEZHA_LOG(fmt, ...) dprintf(2, "NEZHA element: " fmt "\n", ##__VA_ARGS__)

static int enabled = -1;
static int registered;
static int forwarded;
static Object element_object;

/* Token-boundary match on the boot arguments; see island.c for why this exists
 * (the command line is a fixed 608-byte field, and `island2=1` is the single
 * switch that turns on the gate force, the aperture bring-up and this element). */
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

/* Guarded send: an unimplemented selector aborts the process, so ask first. */
static int responds(Object obj, const char *name)
{
    if (!obj) return 0;
    return class_respondsToSelector(object_getClass(obj), sel_registerName(name)) ? 1 : 0;
}

static int element_enabled(void)
{
    if (enabled < 0) {
        /* The element belongs to the same experiment as the aperture bring-up,
         * so it follows that switch; island_element=1 forces it alone. */
        enabled = (bootarg_has("island_element=1") ||
                   bootarg_has("nezha_system_island=1") ||
                   bootarg_has("island2=1") ||
                   bootarg_has("nezha_island=1")) ? 1 : 0;
        NEZHA_LOG("element instrument %s", enabled ? "ENABLED" : "disabled");
    }
    return enabled;
}

/* ---- the selectors we already know are part of the contract ------------- */

static Object element_client_identifier(Object self, Selector selector)
{
    (void)self; (void)selector;
    Class s = objc_getClass("NSString");
    if (!s) return NULL;
    return ((Object (*)(Object, Selector, const char *))objc_msgSend)(
        s, sel_registerName("stringWithUTF8String:"), "com.apple.springboard.nezha-test");
}

static Object element_element_identifier(Object self, Selector selector)
{
    (void)self; (void)selector;
    Class s = objc_getClass("NSString");
    if (!s) return NULL;
    return ((Object (*)(Object, Selector, const char *))objc_msgSend)(
        s, sel_registerName("stringWithUTF8String:"), "NezhaIslandTestElement");
}

/* Layout modes: the framework's own enum. 0 = none/minimal, higher = more
 * expanded. Answering the same value for min/preferred/max keeps the element at
 * whatever the host chooses without asserting a layout policy of our own. */
static long element_layout_mode(Object self, Selector selector)
{
    (void)self; (void)selector;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("asked for a layout mode");
    return 1;
}

/* 2556 is the iPhone 14 Pro profile: SAUI's own modes run compact(1) .. expanded(2) and the
 * assertion at SAUIPreferredLayoutModeAssertion.m:29 fired while minimum and maximum BOTH
 * answered 1 with a preference of 1 (measured 21:40 epoch 1795441030: 12 aborts). A real
 * element declares the range it supports, so maximum is 2 (expanded) and the preference is
 * compact(1) -- inside the declared range. Measured 22:16 epoch 1795443266: with the
 * preference at 0 the assertion disappeared but the host stopped asking for the view, so the
 * element must keep a real preference. */
static long element_layout_mode_max(Object self, Selector selector)
{
    (void)self; (void)selector;
    NEZHA_LOG("asked for the maximum supported layout mode -> 2 (expanded)");
    return 2;
}

/* `layoutModePreference` is the modern, OBJECT-returning form of the preference. The framework
 * asked it four times in the 00:13 capture while our table had no entry, so the forwarder
 * answered a zero integer where an SAUILayoutModePreference was expected -- and the element was
 * never promoted to a displayed layout. Cache evidence (SystemApertureUI):
 *   -[SAUILayoutModePreference initWithPreferredLayoutMode:reason:]
 *   -[SAUILayoutModePreference preferredLayoutMode] / -layoutModeChangeReason
 * so the answer is a real object: preferred = compact(1), reason = 0 (unspecified). */
/* PROBE for the 00:23 assertion: the framework builds SAUIPreferredLayoutModeAssertion right
 * after asking layoutModePreference, and it asserts on a check we cannot see statically (the
 * checked slot at 0x214fd1d60 is zero in the file, filled at runtime). Log the protocol NAME
 * every time something asks the element about conformance -- that names the requirement. */
static signed char element_conforms(Object self, Selector selector, Object proto)
{
    (void)self; (void)selector;
    extern const char *protocol_getName(Object);
    const char *name = proto ? protocol_getName(proto) : "(nil)";
    NEZHA_LOG("conformsToProtocol: %s -> YES", name ? name : "?");
    return 1;
}

/* THE assertion (00:43 capture): the framework asks the element for `-element` and passes the
 * answer to -[SAUIPreferredLayoutModeAssertion initWithRepresentedElement:layoutModePreference:].
 * Our forwarding table had no `element` entry, so the answer was nil and the assertion at .m:29
 * fired four times per boot. An element IS the represented element, so it answers self. */
static Object element_self(Object self, Selector selector)
{
    (void)selector;
    NEZHA_LOG("element (represented element) -> self %p", self);
    return self;
}


/* NSTimer target selector: the timer fires on the main run loop, so the shot is taken at a
 * point where SpringBoard is idle and the screen shows whatever the self-test opened. */
static void element_snapshot_tick(Object self, Selector selector)
{
    (void)self; (void)selector;
    NEZHA_LOG("shot: timer tick");
    extern void nezha_island_dump_cc(void);
    nezha_island_dump_cc();
}

static Object element_layout_mode_preference(Object self, Selector selector)
{
    (void)self; (void)selector;
    Class cls = objc_getClass("SAUILayoutModePreference");
    if (!cls) {
        NEZHA_LOG("layoutModePreference: SAUILayoutModePreference missing -> nil");
        return (Object)0;
    }
    Object (*alloc)(Object, Selector) = (Object (*)(Object, Selector))objc_msgSend;
    Object (*init)(Object, Selector, long, long) =
        (Object (*)(Object, Selector, long, long))objc_msgSend;
    Object obj = init(alloc(cls, sel_registerName("alloc")),
                      sel_registerName("initWithPreferredLayoutMode:reason:"), 1, 0);
    NEZHA_LOG("layoutModePreference -> %p (preferred 1, reason 0)", obj);
    return obj;
}

static _Bool element_yes(Object self, Selector selector)
{
    (void)self; (void)selector;
    return 1;
}

/* Provider-side entry points, proven from the framework's own selector stubs
 * (`_objc_msgSend$leadingView`, `$minimalView`, `$fixedHeightForElementView`,
 * `$layoutModeForElementView`, `$isProvidedViewConcentric`,
 * `$concentricPaddingForProvidedView`, `$setProvidedView`). Those stubs only exist because
 * SystemApertureUI really sends those messages, so logging each call answers a question we
 * cannot answer offline: does the host reach our provider at all?
 *
 * Views are returned as nil deliberately. A nil view still proves the call arrived, while
 * building a UIView incorrectly could take the host down before the log line is flushed.
 */
/* L3b: hand a REAL UIView to the SystemAperture host instead of nil.
 *
 * Gated by the boot argument `island_view=1`. Default off on purpose: a malformed UIKit
 * call here takes SpringBoard down before any log line flushes, and this lane has already
 * spent a night debugging crash loops. With the flag absent the probe path stays exactly
 * as it was (return nil, log the call).
 *
 * Geometry is the single source of truth: 110x32 logical points at a 375-pt frame.
 */
static Object nezha_capsule_view(void)
{
    static Object cached;
    if (cached) return cached;

    Object uiView = objc_getClass("UIView");
    Object uiColor = objc_getClass("UIColor");
    if (!uiView || !uiColor) {
        NEZHA_LOG("island view: UIView/UIColor missing");
        return (Object)0;
    }
    /* POINTS, not pixels: keep the real aperture view at the current 16 Pro-sized
     * contract. This is the functional view, not a diagnostic mask. */
    double w = 110.0;
    double h = 32.0;

    Object (*send)(Object, Selector, ...) = (Object (*)(Object, Selector, ...))objc_msgSend;
    Object cls_alloc = send(uiView, sel_registerName("alloc"));
    Object (*initFrame)(Object, Selector, double, double, double, double) =
        (Object (*)(Object, Selector, double, double, double, double))objc_msgSend;
    Object view = initFrame(cls_alloc, sel_registerName("initWithFrame:"), 0, 0, w, h);
    if (!view) {
        NEZHA_LOG("island view: initWithFrame returned nil");
        return (Object)0;
    }
    Object black = send(uiColor, sel_registerName("blackColor"));
    void (*setBg)(Object, Selector, Object) = (void (*)(Object, Selector, Object))objc_msgSend;
    setBg(view, sel_registerName("setBackgroundColor:"), black);

    /* round corners so our view matches the kernel capsule's shape */
    Object layer = send(view, sel_registerName("layer"));
    if (layer) {
        void (*setRadius)(Object, Selector, double) =
            (void (*)(Object, Selector, double))objc_msgSend;
        setRadius(layer, sel_registerName("setCornerRadius:"), h / 2.0);
        /* 18PM: pure black fill, no stroke. The host may seed a 1-pt border on a
         * provided view; two vertical lines beside the pill were reported on the
         * device and a border is the one thing that draws exactly that. */
        if (((_Bool (*)(Object, Selector, Object))objc_msgSend)(
                layer, sel_registerName("respondsToSelector:"), sel_registerName("setBorderWidth:"))) {
            void (*setBorder)(Object, Selector, double) =
                (void (*)(Object, Selector, double))objc_msgSend;
            setBorder(layer, sel_registerName("setBorderWidth:"), 0.0);
        }
    }
    void (*setClips)(Object, Selector, signed char) =
        (void (*)(Object, Selector, signed char))objc_msgSend;
    setClips(view, sel_registerName("setClipsToBounds:"), 1);

    cached = view;
    NEZHA_LOG("island view: built %.0fx%.0f black capsule, radius %.0f", w, h, h / 2.0);
    return view;
}

static Object element_provided_view(Object self, Selector selector)
{
    (void)self;
    static unsigned reported;
    if (reported++ < 10) {
        NEZHA_LOG("provider: %s called", sel_getName(selector));
    }
    /* L3b: only hand back a real view when explicitly enabled -- see fragment_view.c */
    if (bootarg_has("island_view=1") || bootarg_has("island2=1") ||
        bootarg_has("nezha_island=1")) {
        Object view = nezha_capsule_view();
        /* Is it actually HOSTED? A view with a window is in the display hierarchy; a view
         * without one was merely handed to a provider. Log it every 200 calls so a later
         * layout pass shows whether the host attached it. */
        static unsigned hosted_reports;
        if (view && (hosted_reports++ % 200) == 0) {
            Object superview = ((Object (*)(Object, Selector))objc_msgSend)(
                view, sel_registerName("superview"));
            Object window = ((Object (*)(Object, Selector))objc_msgSend)(
                view, sel_registerName("window"));
            NEZHA_LOG("hosting: view=%p superview=%p (%s) window=%p (%s)", view, superview,
                      superview ? class_getName(object_getClass(superview)) : "nil", window,
                      window ? class_getName(object_getClass(window)) : "nil");
            /* The EFFECTIVE size: the host may resize the view it was handed, and the frame on
             * the phone is the only number the user's "too big" complaint is about. */
            NezhaFrame f = ((NezhaFrame (*)(Object, Selector))objc_msgSend)(
                view, sel_registerName("frame"));
            NEZHA_LOG("hosting: view %p %s, %s, frame {{%.1f,%.1f},{%.1f,%.1f}}", view,
                      superview ? "has a superview" : "unparented",
                      window ? "in a window" : "no window", f.x, f.y, f.width, f.height);
        }
        return view;
    }
    return (Object)0;
}

static void element_set_provided_view(Object self, Selector selector, Object view)
{
    (void)self; (void)selector; (void)view;
    NEZHA_LOG("provider: setProvidedView: called");
}

static double element_fixed_height(Object self, Selector selector, Object view)
{
    (void)self; (void)selector; (void)view;
    NEZHA_LOG("provider: fixedHeightForElementView: called -> 0");
    return 0.0;
}

static long element_layout_mode_for_view(Object self, Selector selector, Object view)
{
    (void)self; (void)selector; (void)view;
    return 1;
}

/* SAUIElementViewControlling's required trio, decoded from the dyld cache:
 *   elementViewProvider, handleTap:, handleLongPress:
 * (protocol_t 0x213ac0540, required list at 0x20f78f388, three selectors, verified by
 * reading the protocol's own name string back.)
 *
 * These three do not need a UIView, so they can be implemented now without the crash risk
 * that returning a hand-built UIView would carry. handleTap:/handleLongPress: also turn
 * a finger on the island into a log line, which is the only way to learn from a device we
 * do not have here.
 */
static Object element_view_provider(Object self, Selector selector)
{
    (void)selector;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("provider: elementViewProvider called -> self");
    return self;
}

static void element_handle_tap(Object self, Selector selector, Object recognizer)
{
    (void)self; (void)selector; (void)recognizer;
    NEZHA_LOG("provider: handleTap: <- the island received a tap");
}

static void element_handle_long_press(Object self, Selector selector, Object recognizer)
{
    (void)self; (void)selector; (void)recognizer;
    NEZHA_LOG("provider: handleLongPress: <- the island received a long press");
}

static _Bool element_no(Object self, Selector selector)
{
    (void)self; (void)selector;
    return 0;
}

/* A view is required for the element to have anything to show. Until we know the
 * exact provider protocol we hand back nil; the forwarder logs the request and the
 * host then tells us (by crashing or by logging) what it expected. Returning nil is
 * the safe branch: the host draws its own pill rather than our garbage. */
static Object element_nil_view(Object self, Selector selector)
{
    (void)self; (void)selector;
    static unsigned reported;
    if (reported++ < 6) NEZHA_LOG("view requested (%s) -> nil", sel_getName(selector));
    return NULL;
}

/* Keep a registered element in compact mode. The host's -1 sentinel means the
 * assertion was invalidated and removes the element from the aperture. */
static void element_set_layout_mode(Object self, Selector selector, long mode, Object reason)
{
    (void)self; (void)selector; (void)reason;
    static unsigned reported;
    if (reported++ < 8)
        NEZHA_LOG("setLayoutMode:reason: requested %ld -> keep compact 1", mode);
}

/* ---- sec 24: the host asks for scalars and structs too, not only objects ---- */

/* Each of these used to fall through to the forwarder. That is harmless for an object
 * (nil) or a void no-op, but NOT for a scalar or a struct: the caller reads a return
 * register (or an indirect buffer) the forwarder never wrote. Recorded in
 * docs/NATIVE_ISLAND_PLAN_2026-11-23.md section 24:
 *   concentricPaddingForProvidedView    double   -> real padding, not stale d0
 *   preferredEdgeOutsetsForLayoutMode   struct   -> 4 doubles, returned INDIRECTLY (x8)
 *   portalsProvidedView                 object   -> nil
 *   isMinimalViewIsolatedForElementView BOOL     -> NO
 *   preferredEdgeOutsetsDidInvalidate   void     -> no-op
 * Both spellings are installed: the framework's own stubs are named
 * `$concentricPaddingForProvidedView` / `$preferredEdgeOutsetsForLayoutMode`, while the
 * protocol table lists `concentricPaddingForProvidedView:`. Whichever is sent, one of
 * them answers instead of the forwarder.
 */
typedef struct { double top, leading, bottom, trailing; } NezhaEdgeInsets;

static double element_zero_padding(Object self, Selector selector)
{
    (void)self; (void)selector;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("provider: concentricPaddingForProvidedView -> 0");
    return 0.0;
}

static double element_zero_padding_for_view(Object self, Selector selector, Object view)
{
    (void)self; (void)selector; (void)view;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("provider: concentricPaddingForProvidedView: -> 0");
    return 0.0;
}

static NezhaEdgeInsets element_zero_outsets(Object self, Selector selector)
{
    (void)self; (void)selector;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("provider: preferredEdgeOutsetsForLayoutMode -> zeros");
    NezhaEdgeInsets outsets = { 0.0, 0.0, 0.0, 0.0 };
    return outsets;
}

static _Bool element_isolated(Object self, Selector selector, Object view)
{
    (void)self; (void)selector; (void)view;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("provider: isMinimalViewIsolatedForElementView -> NO");
    return 0;
}

static _Bool element_concentric_in_mode(Object self, Selector selector, Object view, long mode)
{
    (void)self; (void)selector; (void)view; (void)mode;
    return 0;
}

static Object element_portals_nil(Object self, Selector selector)
{
    (void)self; (void)selector;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("provider: portalsProvidedView -> nil");
    return NULL;
}

static void element_outsets_invalidated(Object self, Selector selector)
{
    (void)self; (void)selector;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG("provider: preferredEdgeOutsetsDidInvalidate -> no-op");
}

/* A void method that takes one object argument (host callbacks we only need to absorb). */
static void element_ignore_arg(Object self, Selector selector, Object arg)
{
    (void)self; (void)arg;
    static unsigned reported;
    if (reported++ < 8) NEZHA_LOG("asked: %s (absorbed)", sel_getName(selector));
}

/* 2026-12-02: the visible black capsule is the SBSystemApertureContainerView, i.e. the
 * portal SOURCE. It is not in the aperture window's subview tree, so ipos=1 (window) and
 * ipos=2 (window subview) both measured scaled=0. This callback is handed the container
 * directly by the layout host, so ipos=3 scales it here to the 18 Pro reference 80x31 pt
 * centred at (187.5, 27.5). Transform (not frame) so SB's next layout pass cannot undo it
 * by re-setting frame alone. */
typedef struct { double a, b, c, d, tx, ty; } NezhaAffine;
static void element_host_layout(Object self, Selector selector, Object container)
{
    (void)self; (void)selector;
    if (!bootarg_has("ipos=3") || !container) return;
    NezhaFrame b = ((NezhaFrame (*)(Object, Selector))objc_msgSend)(container, sel_registerName("bounds"));
    if (b.width < 40.0 || b.height < 12.0 || b.width > 400.0) return;
    double sx = 110.0 / b.width, sy = 32.0 / b.height;
    double cx = b.x + b.width / 2.0, cy = b.y + b.height / 2.0;
    NezhaAffine t = { sx, 0, 0, sy, 187.5 - sx * cx, 28.0 - sy * cy };
    ((void (*)(Object, Selector, NezhaAffine))objc_msgSend)(container, sel_registerName("setTransform:"), t);
    static unsigned reported;
    if (reported++ < 12)
        NEZHA_LOG("host container ipos3 scaled %.1fx%.1f -> 110.0x32.0 @187.5,28.0", b.width, b.height);
}

/* ---- an unknown selector must never kill SpringBoard --------------------- */

/* Measured 2026-11-23 18:45 (epoch 1795430739): the framework sent `viewProvider`, this
 * class had no such method, forwardingTargetForSelector: answered nil, and NSObject's
 * methodSignatureForSelector: could not describe it, so the runtime raised
 *   NSInvalidArgumentException: -[NezhaIslandElement viewProvider]: unrecognized selector
 * and SpringBoard terminated 20 times. Answering with a synthesised signature routes any
 * unknown selector into forwardInvocation:, which logs the name and zeroes the return. */
static Object element_method_signature(Object self, Selector selector)
{
    Class sig_cls = objc_getClass("NSMethodSignature");
    if (!sig_cls) return NULL;
    Method m = class_getInstanceMethod(object_getClass(self), selector);
    const char *types = m ? method_getTypeEncoding(m) : NULL;
    return ((Object (*)(Object, Selector, const char *))objc_msgSend)(
        sig_cls, sel_registerName("signatureWithObjCTypes:"), types ? types : "@@:");
}

static void element_outsets_invalidated_specifier(Object self, Selector selector, Object spec)
{
    (void)self; (void)selector; (void)spec;
    static unsigned reported;
    if (reported++ < 4) NEZHA_LOG(
        "provider: preferredEdgeOutsetsDidInvalidateForLayoutSpecifier: -> no-op");
}

/* ---- discovery: log every unknown selector ----------------------------- */

static Object element_forward(Object self, Selector selector, Object requested)
{
    (void)self; (void)selector;
    /* The third argument is the REQUESTED selector (this IMP implements
     * forwardingTargetForSelector:); logging `selector` printed our own _cmd instead --
     * measured 2026-11-23 19:07, every line read `asked: forwardingTargetForSelector:`. */
    const char *name = sel_getName((Selector)requested);
    if (forwarded++ < 120) NEZHA_LOG("asked: %s", name ? name : "(null)");
    return NULL;
}

static void element_forward_invocation(Object self, Selector selector, Object invocation)
{
    (void)self; (void)selector;
    /* Same trap as element_forward: the unknown selector lives on the invocation. */
    Object requested = ((Object (*)(Object, Selector))objc_msgSend)(
        invocation, sel_registerName("selector"));
    const char *name = requested ? sel_getName((Selector)requested) : "(null)";
    if (forwarded++ < 120) NEZHA_LOG("asked (invocation): %s", name ? name : "(null)");
    /* Zero the return: the caller reads it for every synthesised signature, and zeros are
     * nil / NO / 0.0 / a zero rect instead of stale memory from the previous call. */
    Object signature = ((Object (*)(Object, Selector))objc_msgSend)(
        invocation, sel_registerName("methodSignature"));
    if (!signature) return;
    unsigned long length = ((unsigned long (*)(Object, Selector))objc_msgSend)(
        signature, sel_registerName("methodReturnLength"));
    if (length == 0 || length > 64) return;
    unsigned char zeros[64];
    for (unsigned long i = 0; i < 64; i++) zeros[i] = 0;
    ((void (*)(Object, Selector, void *))objc_msgSend)(
        invocation, sel_registerName("setReturnValue:"), zeros);
}

static Class element_class(void)
{
    static Class cls;
    if (cls) return cls;
    Class base = objc_getClass("NSObject");
    if (!base) return NULL;
    cls = objc_allocateClassPair(base, "NezhaIslandElement", 0);
    if (!cls) return NULL;

    struct { const char *sel, *types; Implementation impl; } methods[] = {
        { "clientIdentifier",           "@16@0:8",  (Implementation)element_client_identifier },
        { "elementIdentifier",          "@16@0:8",  (Implementation)element_element_identifier },
        /* REQUIRED by SAUILayoutSpecifying (decoded from the dyld cache protocol_t at
         * 0x213ac05a0: required = layoutMode, preferredLayoutMode, maximumSupportedLayoutMode,
         * minimumSupportedLayoutMode, setLayoutMode:reason:). */
        { "layoutMode",                 "q16@0:8",  (Implementation)element_layout_mode },
        { "preferredLayoutMode",        "q16@0:8",  (Implementation)element_layout_mode },
        /* SAUI's assertion (disassembled 2026-11-23 23:4x at 0x20c9bba10) is a PROTOCOL /
         * selector check on the element, not a layout-mode value check: when the check answers
         * NO it raises SAUIPreferredLayoutModeAssertion.m:29. Our element is a bare NSObject
         * with a forwarding table, so the check could never answer YES. Both answers are safe
         * because every unknown selector already lands in forwardInvocation: and returns zero. */
        { "element",                    "@16@0:8",  (Implementation)element_self },
        { "nezhaSnapshotTick:",        "v16@0:8",  (Implementation)element_snapshot_tick },
        { "layoutModePreference",       "@16@0:8",  (Implementation)element_layout_mode_preference },
        { "conformsToProtocol:",        "c24@0:8^{__objc_protocol=}", (Implementation)element_conforms },
        { "respondsToSelector:",        "c24@0:8:",                 (Implementation)element_yes },
        { "minimumSupportedLayoutMode", "q16@0:8",  (Implementation)element_layout_mode },
        { "maximumSupportedLayoutMode", "q16@0:8",  (Implementation)element_layout_mode_max },
        { "hasActivityBehavior",        "B16@0:8",  (Implementation)element_yes },
        /* Asked four times per boot in the 00:50 capture and unanswered (the forwarder's zero
         * means NO). An element with no activity and no alert has nothing to show, so the host
         * never asks for its view -- which is exactly what `island view: built = 0` measured.
         * An INDICATOR element is the minimal thing the aperture displays permanently (the
         * mic/camera dots ride the same path), so this is the behaviour to claim. */
        { "hasIndicatorBehavior",       "B16@0:8",  (Implementation)element_yes },
        /* Asked THIRTEEN times per boot in the 01:00 capture and never answered (zero => NO).
         * An alert element is the one shape SAUI must render, so this is the next single
         * variable to try for `island view: built`. */
        { "hasAlertBehavior",           "B16@0:8",  (Implementation)element_yes },
        { "_canShowWhileLocked",        "B16@0:8",  (Implementation)element_no },
        { "setLayoutMode:reason:",      "v32@0:8q16@24", (Implementation)element_set_layout_mode },
        { "leadingView",                "@16@0:8",  (Implementation)element_provided_view },
        { "minimalView",                "@16@0:8",  (Implementation)element_provided_view },
        { "setProvidedView:",           "v24@0:8@16", (Implementation)element_set_provided_view },
        { "fixedHeightForElementView:", "d24@0:8@16", (Implementation)element_fixed_height },
        { "layoutModeForElementView:",  "q24@0:8@16", (Implementation)element_layout_mode_for_view },
        { "isProvidedViewConcentric",   "B16@0:8",  (Implementation)element_no },
        { "elementViewProvider",        "@16@0:8",  (Implementation)element_view_provider },
        { "handleTap:",                 "v24@0:8@16", (Implementation)element_handle_tap },
        { "handleLongPress:",           "v24@0:8@16", (Implementation)element_handle_long_press },
        /* sec 24: scalar / struct / void returns must not reach the forwarder. */
        { "concentricPaddingForProvidedView",  "d16@0:8",  (Implementation)element_zero_padding },
        { "concentricPaddingForProvidedView:", "d24@0:8@16", (Implementation)element_zero_padding_for_view },
        { "preferredEdgeOutsetsForLayoutMode", "{NSDirectionalEdgeInsets=dddd}16@0:8",
          (Implementation)element_zero_outsets },
        { "portalsProvidedView",               "@16@0:8",  (Implementation)element_portals_nil },
        { "isMinimalViewIsolatedForElementView", "B24@0:8@16", (Implementation)element_isolated },
        { "isProvidedViewConcentric:inLayoutMode:", "B32@0:8@16q24",
          (Implementation)element_concentric_in_mode },
        { "preferredEdgeOutsetsDidInvalidateForLayoutSpecifier", "v16@0:8",
          (Implementation)element_outsets_invalidated },
        { "preferredEdgeOutsetsDidInvalidateForLayoutSpecifier:", "v24@0:8@16",
          (Implementation)element_outsets_invalidated_specifier },
        /* The framework asked for `viewProvider` first (2026-11-23 18:45) and killed
         * SpringBoard when it was absent. Same role as elementViewProvider: this object. */
        { "viewProvider",                "@16@0:8",  (Implementation)element_view_provider },
        { "methodSignatureForSelector:", "@24@0:8:16", (Implementation)element_method_signature },
        /* Protocol members whose return type is an object, a BOOL or void -- safe to
         * answer here; struct-returning members are left to the zeroing forwarder. */
        { "alertingActivityAssertion",   "@16@0:8",  (Implementation)element_nil_view },
        { "owningView",                  "@16@0:8",  (Implementation)element_nil_view },
        { "obstacleIdentifier",          "@16@0:8",  (Implementation)element_nil_view },
        { "obstacleLayoutGuide",         "@16@0:8",  (Implementation)element_nil_view },
        { "layoutHost",                  "@16@0:8",  (Implementation)element_nil_view },
        { "isInteractiveDismissalEnabled", "B16@0:8", (Implementation)element_no },
        { "isMinimalPresentationPossible", "B16@0:8", (Implementation)element_yes },
        { "isRequestingMenuPresentation",  "B16@0:8", (Implementation)element_no },
        { "setLayoutHost:",              "v24@0:8@16", (Implementation)element_ignore_arg },
        { "alertWithReason:",            "v24@0:8@16", (Implementation)element_ignore_arg },
        { "layoutHostContainerViewDidLayoutSubviews:",  "v24@0:8@16",
          (Implementation)element_host_layout },
        { "layoutHostContainerViewWillLayoutSubviews:", "v24@0:8@16",
          (Implementation)element_ignore_arg },
        { "addElementViewControllingObserver:",    "v24@0:8@16",
          (Implementation)element_ignore_arg },
        { "removeElementViewControllingObserver:", "v24@0:8@16",
          (Implementation)element_ignore_arg },
        { "handleElementViewEvent",      "v16@0:8",  (Implementation)element_outsets_invalidated },
        /* leadingView/minimalView must appear exactly ONCE: a second entry for the
         * same selector used to sit here pointing at element_nil_view, so the table
         * read as "return nil" while class_addMethod silently kept the first one
         * (element_provided_view, which returns the real capsule under island_view=1).
         * A refused install is logged now instead of being swallowed. */
        { "trailingView",               "@16@0:8",  (Implementation)element_nil_view },
        { "keyColor",                   "@16@0:8",  (Implementation)element_nil_view },
        { "forwardingTargetForSelector:", "@24@0:8:16", (Implementation)element_forward },
        { "forwardInvocation:",         "v24@0:8@16", (Implementation)element_forward_invocation },
    };
    for (size_t i = 0; i < sizeof methods / sizeof methods[0]; i++) {
        if (!class_addMethod(cls, sel_registerName(methods[i].sel), methods[i].impl,
                             methods[i].types)) {
            NEZHA_LOG("!! class_addMethod refused %s -- the selector already exists in this "
                      "table; that entry is dead", methods[i].sel);
        }
    }
    objc_registerClassPair(cls);
    NEZHA_LOG("NezhaIslandElement class created (%zu methods, rest logged via forwardInvocation)",
              sizeof methods / sizeof methods[0]);
    /* The SAUI assertion at .m:29 is a CONFORMANCE check (disassembly 0x20c9bba10), and it never
     * came through -conformsToProtocol: (no such line in the 00:28 capture), so it is the
     * class-level form: class_conformsToProtocol(elementClass, <one protocol>). A plain NSObject
     * subclass answers NO for all of them. Adopting every protocol the runtime knows makes that
     * check pass no matter which one it asks about; class_addProtocol is metadata only, so
     * nothing is promised that the forwarding table cannot already answer. */
    {
        unsigned int protocol_count = 0;
        Object *protocols = objc_copyProtocolList(&protocol_count);
        int adopted = 0;
        if (protocols) {
            for (unsigned int i = 0; i < protocol_count; i++) {
                if (protocols[i] && class_addProtocol(cls, protocols[i])) adopted++;
            }
            free(protocols);
        }
        NEZHA_LOG("adopted %d of %u runtime protocols on the element class", adopted, protocol_count);
    }
    return cls;
}

/* ---- registration ------------------------------------------------------ */

/* Called once the aperture controller exists (see island.c). The manager wants an
 * "element authority"; the controller owns one in SpringBoard, so prefer whatever
 * the controller hands out and only build our own if that fails. */
/* The element object, so island.c can aim a selector at the class that implements it. The
 * 03:0x boots crashed SpringBoard four times because the timer's target was the controller,
 * which does not implement nezhaSnapshotTick:. */
Object nezha_island_element(void)
{
    return element_object;
}

int nezha_island_element_register(Object controller)
{
    if (registered || !element_enabled()) return registered;
    Class cls = element_class();
    if (!cls) {
        NEZHA_LOG("could not create the element class");
        return 0;
    }
    element_object = ((Object (*)(Object, Selector))objc_msgSend)(cls, sel_registerName("alloc"));
    element_object = ((Object (*)(Object, Selector))objc_msgSend)(element_object, sel_registerName("init"));
    if (!element_object) {
        NEZHA_LOG("element init returned nil");
        return 0;
    }

    Class manager_cls = objc_getClass("SAUISystemApertureManager");
    if (!manager_cls) {
        NEZHA_LOG("SAUISystemApertureManager absent in this process");
        return 0;
    }

    /* Prefer the controller's OWN registrar.
     *
     * docs/DYNAMIC_ISLAND_STATIC_ANALYSIS_2026-11-20.md §8.13 records
     * -[SBSystemApertureController registerElement:] at 0x1c5e8f25c. Registering into a
     * manager this code builds itself puts the element into an object the controller's
     * layout never consults -- the element would exist and be laid out by nobody. If the
     * controller implements it, use it; the manager route stays as the fallback. */
    if (controller && responds(controller, "registerElement:")) {
        _Bool ok = ((_Bool (*)(Object, Selector, Object))objc_msgSend)(
            controller, sel_registerName("registerElement:"), element_object);
        NEZHA_LOG("controller registerElement: %s", ok ? "YES" : "NO");
        registered = 1;
        if (ok) return registered;
    } else if (controller) {
        NEZHA_LOG("%s does not respond to registerElement: -- falling back to a manager",
                  class_getName(object_getClass(controller)));
    }

    /* `elementAuthority` is a GUESS: the symbol index shows SBSystemApertureElementAuthority,
     * not a getter with this name on the controller. An unguarded send would abort
     * SpringBoard instead of logging a miss, so it is guarded here. */
    Object authority = NULL;
    if (controller && responds(controller, "elementAuthority")) {
        authority = ((Object (*)(Object, Selector))objc_msgSend)(
            controller, sel_registerName("elementAuthority"));
    } else {
        NEZHA_LOG("controller has no elementAuthority getter; creating one");
    }
    if (!authority) {
        Class auth_cls = objc_getClass("SBSystemApertureElementAuthority");
        if (auth_cls) {
            Object alloc = ((Object (*)(Object, Selector))objc_msgSend)(auth_cls, sel_registerName("alloc"));
            authority = ((Object (*)(Object, Selector))objc_msgSend)(alloc, sel_registerName("init"));
        }
    }
    NEZHA_LOG("authority=%s", authority ? class_getName(object_getClass(authority)) : "nil");

    Object mgr = ((Object (*)(Object, Selector, Object))objc_msgSend)(
        ((Object (*)(Object, Selector))objc_msgSend)(manager_cls, sel_registerName("alloc")),
        sel_registerName("initWithElementAuthority:"), authority);
    if (!mgr) {
        NEZHA_LOG("SAUISystemApertureManager init failed");
        return 0;
    }
    NEZHA_LOG("manager created: %s", class_getName(object_getClass(mgr)));
    if (((_Bool (*)(Object, Selector, Object))objc_msgSend)(
            mgr, sel_registerName("registerElement:"), element_object)) {
        NEZHA_LOG("registerElement: YES");
    } else {
        NEZHA_LOG("registerElement: NO (host refused; see the 'asked:' lines that follow)");
    }
    registered = 1;
    return registered;
}

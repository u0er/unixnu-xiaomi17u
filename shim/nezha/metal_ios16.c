/* iOS 16 private Metal/Objective-C compatibility boundary.
 * No GPU registers, kernel object layouts or hardware policy belong here. */
#include "metal_ios16.h"
#include "metal_library.h"
typedef void *Object;
typedef void *Selector;
typedef void *Method;
typedef void (*Implementation)(void);
extern Object objc_getClass(const char *);
extern Object objc_getProtocol(const char *);
extern _Bool class_addProtocol(Object, Object);
/* Only zero-argument messages may use this declaration directly. Messages with
 * arguments require an exact cast, so ARM64 never uses the C varargs ABI. */
extern Object objc_msgSend(Object, Selector);
extern Selector sel_registerName(const char *);
extern Method class_getInstanceMethod(Object, Selector);
extern const char *method_getTypeEncoding(Method);
extern Implementation method_getImplementation(Method);
extern Implementation method_setImplementation(Method, Implementation);
extern int class_addMethod(Object, Selector, Implementation, const char *);
extern int dprintf(int, const char *, ...);
extern void objc_setAssociatedObject(Object, const void *, Object, unsigned long);
extern Object objc_getAssociatedObject(Object, const void *);
extern Object dispatch_data_create_map(Object, const void **, unsigned long *);
extern void dispatch_release(Object);
extern void nezha_metal_stitching_library(void *, const void *, unsigned long);
extern void nezha_metal_stitching_install(void);
extern void nezha_metal_texture_layout_install(void);

static Object (*original_library_data)(Object, Selector, Object, Object *);
static Object (*original_library_file)(Object, Selector, Object, Object *);
static char extern_names_key;

static int append_extern_name(void *names, const char *text, MetalSize length)
{
    /* Explicit length preserves the container's complete UTF-8 name. */
    Object name = objc_msgSend(objc_getClass("NSString"), sel_registerName("alloc"));
    name = ((Object (*)(Object, Selector, const void *, unsigned long, unsigned long))objc_msgSend)(
        name, sel_registerName("initWithBytes:length:encoding:"), text, (unsigned long)length, 4UL);
    if (!name) return 0;
    ((void (*)(Object, Selector, Object))objc_msgSend)(names, sel_registerName("addObject:"), name);
    objc_msgSend(name, sel_registerName("release"));
    return 1;
}

static void attach_extern_names(Object library, const void *bytes, unsigned long length)
{
    Object names = objc_msgSend(objc_getClass("NSMutableArray"), sel_registerName("array"));
    int parsed = metal_library_externs(bytes, length, append_extern_name, names);
    if (parsed < 0) {
        dprintf(2, "NEZHA Metal: invalid external-function metadata\n");
        return;
    }
    Object snapshot = objc_msgSend(names, sel_registerName("copy"));
    objc_setAssociatedObject(library, &extern_names_key, snapshot, 1UL); /* RETAIN_NONATOMIC */
    objc_msgSend(snapshot, sel_registerName("release"));
    nezha_metal_stitching_library(library, bytes, length);
    unsigned long count = ((unsigned long (*)(Object, Selector))objc_msgSend)(names, sel_registerName("count"));
    static unsigned reports;
    if (count && __atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 12)
        dprintf(2, "NEZHA Metal: external functions=%lu bytes=%lu\n", count, length);
}

static Object extern_function_names(Object self, Selector selector)
{
    (void)selector;
    Object names = objc_getAssociatedObject(self, &extern_names_key);
    return names ? names : objc_msgSend(objc_getClass("NSArray"), sel_registerName("array"));
}

static void report_library_error(Object error)
{
    static unsigned count;
    if (!error || __atomic_fetch_add(&count, 1, __ATOMIC_RELAXED) >= 24) return;
    Object description = objc_msgSend(error, sel_registerName("localizedDescription"));
    const char *text = (const char *)objc_msgSend(description, sel_registerName("UTF8String"));
    dprintf(2, "NEZHA Metal library: %s\n", text ? text : "unknown error");
}

static Object library_data(Object self, Selector selector, Object data, Object *error)
{
    Object local = (Object)0;
    Object result = original_library_data(self, selector, data, error ? error : &local);
    if (!result) report_library_error(error ? *error : local);
    else {
        const void *bytes = 0;
        unsigned long length = 0;
        Object mapped = dispatch_data_create_map(data, &bytes, &length);
        if (mapped) {
            attach_extern_names(result, bytes, length);
            dispatch_release(mapped);
        }
    }
    return result;
}

static Object library_file(Object self, Selector selector, Object path, Object *error)
{
    Object local = (Object)0;
    Object result = original_library_file(self, selector, path, error ? error : &local);
    if (!result) report_library_error(error ? *error : local);
    else {
        /* NativeMetal's file entry point bypasses its dispatch-data entry point. */
        Object data = ((Object (*)(Object, Selector, Object))objc_msgSend)(
            objc_getClass("NSData"), sel_registerName("dataWithContentsOfFile:"), path);
        if (data) {
            const void *bytes = ((const void *(*)(Object, Selector))objc_msgSend)(data, sel_registerName("bytes"));
            unsigned long length = ((unsigned long (*)(Object, Selector))objc_msgSend)(data, sel_registerName("length"));
            attach_extern_names(result, bytes, length);
        }
    }
    return result;
}

static _Bool no_function_pointers(Object self, Selector selector)
{
    (void)self; (void)selector;
    return 0;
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

void nezha_metal_ios16_install(void)
{
    Object library = objc_getClass("NBLibrary");
    if (library)
        class_addMethod(library, sel_registerName("externFunctionNames"), (Implementation)extern_function_names, "@16@0:8");
    /* Backport the protocol declarations from data-a-live wip/metal-step1.
     * NSObject's protocol checks (including Swift casts) otherwise reject
     * these real Metal objects. This adds no methods or device capabilities. */
    static const struct { const char *cls, *protocol; } protocols[] = {
        {"NBQueue", "MTLCommandQueue"}, {"NBCommandBuffer", "MTLCommandBuffer"},
        {"NBRenderEncoder", "MTLRenderCommandEncoder"},
        {"NBComputeEncoder", "MTLComputeCommandEncoder"},
        {"NBBlitEncoder", "MTLBlitCommandEncoder"}, {"NBTexture", "MTLTexture"},
        {"NBBuffer", "MTLBuffer"}, {"NBHeap", "MTLHeap"}, {"NBLibrary", "MTLLibrary"},
        {"NBFunction", "MTLFunction"}, {"NBRenderPipeline", "MTLRenderPipelineState"},
        {"NBComputePipeline", "MTLComputePipelineState"}, {"NBSampler", "MTLSamplerState"},
        {"NBDepthStencil", "MTLDepthStencilState"}, {"NBEvent", "MTLEvent"},
        {"NBSharedEvent", "MTLSharedEvent"}, {"NBFence", "MTLFence"},
        {"NBBinaryArchive", "MTLBinaryArchive"}
    };
    for (unsigned i = 0; i < sizeof(protocols) / sizeof(protocols[0]); i++) {
        Object target = objc_getClass(protocols[i].cls);
        Object protocol = objc_getProtocol(protocols[i].protocol);
        if (target && protocol) class_addProtocol(target, protocol);
    }
    /* NativeMetal copies this template into its dynamic _MTLDevice subclass
     * when the first device is created. Install before that copy. */
    Object cls = objc_getClass("NBDeviceMethods");
    if (!cls) return;
    class_addMethod(cls, sel_registerName("supportsFunctionPointers"), (Implementation)no_function_pointers, "B16@0:8");
    class_addMethod(cls, sel_registerName("supportsFunctionPointersFromRender"), (Implementation)no_function_pointers, "B16@0:8");
    original_library_data = (void *)replace(cls, "newLibraryWithData:error:", (Implementation)library_data);
    original_library_file = (void *)replace(cls, "newLibraryWithFile:error:", (Implementation)library_file);
    nezha_metal_stitching_install();
    nezha_metal_texture_layout_install();
    dprintf(2, "NEZHA Metal: native library compatibility installed\n");
}


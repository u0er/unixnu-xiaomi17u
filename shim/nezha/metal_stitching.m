/* iOS 16's compiler ABI stays here, outside the Vulkan translator and KMD. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "metal_library.h"

static char library_modules_key, function_module_key;
typedef id (*NewFunction)(id, SEL, NSString *) __attribute__((ns_returns_retained));
typedef id (*NewSpecializedFunction)(id, SEL, NSString *, MTLFunctionConstantValues *, NSError **)
    __attribute__((ns_returns_retained));
static NewFunction original_function;
static NewSpecializedFunction original_specialized;

@protocol NZOriginalLibrary
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
- (NSString *)newDagStringWithGraphs:(NSArray *)graphs;
@end

/* An external function describes a real AIR definition for the stitcher. It
 * has no NmbFunction handle and the frontend refuses it as a pipeline entry. */
@interface NZCoreImageFunction : NSObject
@property(nonatomic, copy) NSString *name;
@property(nonatomic, copy) NSString *label;
@property(nonatomic, strong) id device;
@end
@implementation NZCoreImageFunction
- (MTLFunctionType)functionType { return MTLFunctionTypeVisible; }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (NSDictionary *)functionConstantsDictionary { return @{}; }
@end

@interface NZLibraryModule : NSObject
@property(nonatomic, strong) NSData *bytes;
@property(nonatomic) unsigned type;
@end
@implementation NZLibraryModule
@end

/* The temporary dictionary owns one copy per distinct wrapped module. TYPE 5
 * names can all refer to the same module; ordinary graphics entry points need
 * no retained metadata for this path. */
struct ModuleCollector {
    __unsafe_unretained NSMutableDictionary *entries;
    __unsafe_unretained NSMutableDictionary *modules;
};

static int collect_module(void *raw, const char *name, MetalSize length, unsigned type,
                          const unsigned char *bytes, MetalSize size)
{
    if (type != 4 && type != 5) return 1;
    struct ModuleCollector *state = raw;
    NSString *text = [[NSString alloc] initWithBytes:name length:(NSUInteger)length encoding:NSUTF8StringEncoding];
    if (!text || !size || state->entries[text]) return 0;
    NSValue *key = [NSValue valueWithPointer:bytes];
    NSData *module = state->modules[key];
    if (!module) {
        module = [NSData dataWithBytes:bytes length:(NSUInteger)size];
        state->modules[key] = module;
    } else if (module.length != size) return 0;
    NZLibraryModule *entry = [NZLibraryModule new];
    entry.bytes = module;
    entry.type = type;
    state->entries[text] = entry;
    return 1;
}

void nezha_metal_stitching_library(void *raw, const void *bytes, unsigned long length)
{
    id library = (__bridge id)raw;
    NSMutableDictionary *entries = [NSMutableDictionary dictionary];
    NSMutableDictionary *modules = [NSMutableDictionary dictionary];
    struct ModuleCollector state = { entries, modules };
    int parsed = metal_library_entries(bytes, length, collect_module, &state);
    if (parsed == 1 && entries.count)
        objc_setAssociatedObject(library, &library_modules_key, [entries copy], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static NSError *stitch_error(NSString *message, MTLLibraryError code)
{
    return [NSError errorWithDomain:MTLLibraryErrorDomain code:code
                          userInfo:@{NSLocalizedDescriptionKey:message}];
}

typedef void (^CompilerReply)(int32_t, const void *, size_t, const char *);
typedef void (*CompilerBuild)(void *, uint32_t, uint32_t, const void *, size_t, CompilerReply);
static void *compiler_service;
static CompilerBuild compiler_build;
static dispatch_once_t compiler_once;
static NSObject *compiler_lock;

static void *compile_thread(void *raw)
{
    @autoreleasepool { ((__bridge void (^)(void))raw)(); }
    return NULL;
}

static NSData *compile_dag(NSData *request, NSError **error)
{
    dispatch_once(&compiler_once, ^{
        /* Confirmed in this target's iOS 16 shared-cache exports and request
         * parser. Later OS compiler protocols must be audited separately. */
        void *library = dlopen("/System/Library/PrivateFrameworks/MTLCompiler.framework/MTLCompiler", RTLD_NOW | RTLD_LOCAL);
        void *(*create)(const char *) = library ? dlsym(library, "MTLCodeGenServiceCreate") : NULL;
        compiler_build = library ? dlsym(library, "MTLCodeGenServiceBuildRequest") : NULL;
        if (create && compiler_build) compiler_service = create("nezha-metal");
        compiler_lock = [NSObject new];
    });
    if (!compiler_service) {
        if (error) *error = stitch_error(@"The iOS 16 Metal compiler service is unavailable", MTLLibraryErrorUnsupported);
        return nil;
    }
    __block NSData *metallib = nil;
    __block NSString *failure = nil;
    __block BOOL answered = NO;
    void (^body)(void) = ^{
        compiler_build(compiler_service, 0, 14, request.bytes, request.length,
                       ^(int32_t status, const void *reply, size_t length, const char *message) {
            answered = YES;
            uint32_t header = 0, warnings = 0;
            if (reply && length >= 16) {
                memcpy(&header, (const char *)reply + 8, 4);
                memcpy(&warnings, (const char *)reply + 12, 4);
            }
            if (status || !reply || header < 16 || header > length || warnings > length - header) {
                failure = message && *message ? @(message) : [NSString stringWithFormat:@"Metal stitching failed (status %d)", status];
                return;
            }
            metallib = [NSData dataWithBytes:(const char *)reply + header + warnings length:length - header - warnings];
        });
    };
    int thread_error;
    @synchronized (compiler_lock) {
        /* Compiler recursion must not borrow a 512 KiB dispatch-worker stack. */
        pthread_attr_t attr;
        pthread_t thread;
        thread_error = pthread_attr_init(&attr);
        if (!thread_error) {
            thread_error = pthread_attr_setstacksize(&attr, 16UL << 20);
            if (!thread_error) thread_error = pthread_create(&thread, &attr, compile_thread, (__bridge void *)body);
            pthread_attr_destroy(&attr);
            if (!thread_error) thread_error = pthread_join(thread, NULL);
        }
    }
    if (thread_error) failure = [NSString stringWithFormat:@"Metal compiler thread failed (%d)", thread_error];
    else if (!answered) failure = @"The Metal compiler returned without a reply";
    else if (!metallib.length && !failure) failure = @"The Metal compiler returned an empty library";
    if (failure) {
        if (error) *error = stitch_error(failure, MTLLibraryErrorCompileFailure);
        return nil;
    }
    return metallib;
}

static void append_word(NSMutableData *request, uint32_t value)
{
    [request appendBytes:&value length:sizeof value];
}

@interface NZMetalStitchingMethods : NSObject
@end
@implementation NZMetalStitchingMethods
- (id)newFunctionWithName:(NSString *)name
{
    NZLibraryModule *entry = name ? objc_getAssociatedObject(self, &library_modules_key)[name] : nil;
    id function;
    if (entry.type == 5) {
        NZCoreImageFunction *external = [NZCoreImageFunction new];
        external.name = name;
        external.device = [(id<MTLLibrary>)self device];
        function = external;
    } else function = original_function(self, _cmd, name);
    if (function && entry) objc_setAssociatedObject(function, &function_module_key, entry.bytes, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return function;
}

- (id)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error
{
    NZLibraryModule *entry = name ? objc_getAssociatedObject(self, &library_modules_key)[name] : nil;
    BOOL unspecialized = values && [values respondsToSelector:@selector(newIndexedConstantArray)] &&
        [values respondsToSelector:@selector(newNamedConstantArray)] &&
        ![(id<NZOriginalLibrary>)values newIndexedConstantArray].count && ![(id<NZOriginalLibrary>)values newNamedConstantArray].count;
    if (entry.type == 5) {
        if (!unspecialized) {
            if (error) *error = stitch_error(@"Core Image external-function constants require a specialization script", MTLLibraryErrorUnsupported);
            return nil;
        }
        if (error) *error = nil;
        return [(id<MTLLibrary>)self newFunctionWithName:name];
    }
    id function = original_specialized(self, _cmd, name, values, error);
    if (function && entry && unspecialized)
        objc_setAssociatedObject(function, &function_module_key, entry.bytes, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return function;
}

- (id)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:(NSError **)error
{
    NSArray *graphs = descriptor.functionGraphs, *functions = descriptor.functions;
    if (!graphs.count || !functions.count || functions.count > UINT32_MAX) {
        if (error) *error = stitch_error(@"A stitched library requires graphs and functions", MTLLibraryErrorCompileFailure);
        return nil;
    }
    NSString *dag = [(id<NZOriginalLibrary>)self newDagStringWithGraphs:graphs];
    NSData *text = [dag dataUsingEncoding:NSUTF8StringEncoding];
    if (!text.length) {
        if (error) *error = stitch_error(@"The stitching graphs have no DAG text", MTLLibraryErrorCompileFailure);
        return nil;
    }
    NSMutableArray<NSData *> *modules = [NSMutableArray array];
    NSHashTable *seen = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality | NSPointerFunctionsStrongMemory];
    for (id function in functions) {
        NSData *module = objc_getAssociatedObject(function, &function_module_key);
        if (!module || module.length > UINT32_MAX) {
            if (error) *error = stitch_error(@"A stitched function has no unspecialized AIR module", MTLLibraryErrorUnsupported);
            return nil;
        }
        if (![seen containsObject:module]) { [seen addObject:module]; [modules addObject:module]; }
    }
    NSMutableData *request = [NSMutableData data];
    append_word(request, 0x64616720); /* dag : NUL-terminated UTF-8. */
    [request appendData:text];
    const char nul = 0;
    [request appendBytes:&nul length:1];
    append_word(request, 0x6e756d66); /* numf: module count. */
    append_word(request, (uint32_t)modules.count);
    for (NSData *module in modules) {
        append_word(request, 0x62697463); /* bitc: wrapped AIR bytes. */
        append_word(request, (uint32_t)module.length);
        [request appendData:module];
    }
    NSError *failure = nil;
    NSData *metallib = compile_dag(request, &failure);
    if (!metallib) {
        static unsigned reports;
        if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 12)
            dprintf(2, "NEZHA Metal: stitching refused: %s\n", failure.localizedDescription.UTF8String);
        if (error) *error = failure;
        return nil;
    }
    dispatch_data_t data = dispatch_data_create(metallib.bytes, metallib.length, NULL, ^{ (void)metallib; });
    id library = [(id<MTLDevice>)self newLibraryWithData:data error:error];
    static unsigned reports;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 12)
        dprintf(2, "NEZHA Metal: stitched library graphs=%lu functions=%lu modules=%lu bytes=%lu loaded=%d\n",
                (unsigned long)graphs.count, (unsigned long)functions.count, (unsigned long)modules.count,
                (unsigned long)metallib.length, library != nil);
    return library;
}

- (id)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
             destinationBinaryArchive:(id)archive error:(NSError **)error
{
    if (archive) {
        if (error) *error = stitch_error(@"Stitching into a destination binary archive is unsupported", MTLLibraryErrorUnsupported);
        return nil;
    }
    return [(id<MTLDevice>)self newLibraryWithStitchedDescriptor:descriptor error:error];
}

- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                     completionHandler:(MTLNewLibraryCompletionHandler)handler
{
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id library = [(id<MTLDevice>)self newLibraryWithStitchedDescriptor:descriptor error:&error];
        if (handler) handler(library, error);
    });
}
@end

static IMP install_method(Class target, SEL selector)
{
    Method replacement = class_getInstanceMethod([NZMetalStitchingMethods class], selector);
    Method original = class_getInstanceMethod(target, selector);
    IMP previous = original ? method_getImplementation(original) : NULL;
    if (!class_addMethod(target, selector, method_getImplementation(replacement), method_getTypeEncoding(replacement)))
        class_replaceMethod(target, selector, method_getImplementation(replacement), method_getTypeEncoding(replacement));
    return previous;
}

void nezha_metal_stitching_install(void)
{
    Class library = objc_getClass("NBLibrary"), device = objc_getClass("NBDeviceMethods");
    if (!library || !device || !class_getInstanceMethod(objc_getClass("_MTLDevice"), @selector(newDagStringWithGraphs:))) return;
    original_function = (NewFunction)install_method(library, @selector(newFunctionWithName:));
    original_specialized = (NewSpecializedFunction)install_method(library, @selector(newFunctionWithName:constantValues:error:));
    install_method(device, @selector(newLibraryWithStitchedDescriptor:error:));
    install_method(device, @selector(newLibraryWithStitchedDescriptor:destinationBinaryArchive:error:));
    install_method(device, @selector(newLibraryWithStitchedDescriptor:completionHandler:));
}

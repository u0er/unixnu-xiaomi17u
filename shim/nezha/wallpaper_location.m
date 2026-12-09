/* A synchronous CoreLocation authorization query must not prevent a wallpaper
 * extension from checking in. Preserve the service's answer or report failure;
 * never invent an authorization decision or a location. */
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>

extern const char *getprogname(void);

@protocol NZLocationInternalService
- (void)getAuthorizationStatusForBundleID:(NSString *)bundleID orBundlePath:(NSString *)path
                              replyBlock:(void (^)(NSError *, int))reply;
@end

@protocol NZLocationInternalConnection
- (NSXPCConnection *)connection;
@end

@interface NZAuthorizationReply : NSObject
@property(nonatomic) int status;
@property(nonatomic) BOOL succeeded;
@end
@implementation NZAuthorizationReply
@end

static void (*diagnostic_reporter)(const char *);
static BOOL authorization_hook_installed;

@protocol NZPrivacyController
- (void)set_cachedLocationServicesAvailableValue:(NSNumber *)available;
@end

/* iOS asks each SIM's carrier bundle for LocationServicesAvailable. Nezha has
 * no cellular subscriptions, while its CoreLocation service and network-based
 * location are verified working. This flag controls the settings entry only;
 * the real location switch, per-app permissions and location data stay with
 * CoreLocation. Missing carrier information must not hide these controls. */
static void refresh_noncellular_location_availability(id<NZPrivacyController> self, SEL selector)
{
    (void)selector;
    [self set_cachedLocationServicesAvailableValue:@YES];
}

static void install_privacy_availability(void)
{
    if (!dlopen("/System/Library/PrivateFrameworks/Settings/PrivacySettingsUI.framework/PrivacySettingsUI", RTLD_NOW | RTLD_LOCAL)) {
        syslog(LOG_ERR, "NEZHA location: privacy framework unavailable: %s", dlerror()); return;
    }
    Class controller = objc_getClass("PUIPrivacyController");
    SEL refresh = sel_registerName("refreshLocationServicesAvailable");
    Method method = controller ? class_getInstanceMethod(controller, refresh) : NULL;
    Method setter = controller ? class_getInstanceMethod(controller, sel_registerName("set_cachedLocationServicesAvailableValue:")) : NULL;
    if (!method || !setter || strcmp(method_getTypeEncoding(method), "v16@0:8") ||
        strcmp(method_getTypeEncoding(setter), "v24@0:8@16")) {
        syslog(LOG_ERR, "NEZHA location: privacy availability ABI unavailable"); return;
    }
    if (!class_addMethod(controller, refresh, (IMP)refresh_noncellular_location_availability, method_getTypeEncoding(method)))
        method_setImplementation(method, (IMP)refresh_noncellular_location_availability);
    syslog(LOG_NOTICE, "NEZHA location: noncellular settings availability installed");
}

@protocol NZSettingsLaunchContext <NSCopying>
- (NSString *)bundleIdentifier;
- (NSDictionary *)environment;
- (void)setEnvironment:(NSDictionary *)environment;
@end
static void (*encode_launch_context)(id, SEL, id);

/* Settings does not need a Metal device, so the plugin's lazy shim loader is
 * insufficient. Serialize a copied context only for the exact Settings app;
 * preserve all existing variables and inserted libraries. MH_DYLIB is required
 * for startup loading; the same image remains loadable by the Metal bundle. */
static void encode_settings_launch(id<NZSettingsLaunchContext> self, SEL selector, id coder)
{
    if (![[self bundleIdentifier] isEqualToString:@"com.apple.Preferences"]) {
        encode_launch_context(self, selector, coder); return;
    }
    NSDictionary *old = [self environment];
    if (old && ![old isKindOfClass:NSDictionary.class]) {
        syslog(LOG_ERR, "NEZHA location: invalid Settings launch environment");
        encode_launch_context(self, selector, coder); return;
    }
    NSMutableDictionary *environment = old ? [old mutableCopy] : [NSMutableDictionary dictionary];
    NSString *libraries = environment[@"DYLD_INSERT_LIBRARIES"];
    if (!environment || (libraries && ![libraries isKindOfClass:NSString.class])) {
        syslog(LOG_ERR, "NEZHA location: Settings environment allocation/type failure");
        encode_launch_context(self, selector, coder); return;
    }
    NSString *path = @"/System/Library/Extensions/NativeAdrenoMetal.bundle/NezhaStatusBar";
    if (![[libraries componentsSeparatedByString:@":"] containsObject:path])
        environment[@"DYLD_INSERT_LIBRARIES"] = libraries.length ? [libraries stringByAppendingFormat:@":%@", path] : path;
    id<NZSettingsLaunchContext> copy = [self copyWithZone:NULL];
    if (!copy || copy == self) {
        syslog(LOG_ERR, "NEZHA location: Settings launch context allocation failed");
        encode_launch_context(self, selector, coder); return;
    }
    [copy setEnvironment:environment];
    encode_launch_context(copy, selector, coder);
}

static void install_settings_launch(void)
{
    Class context = objc_getClass("RBSLaunchContext");
    const char *names[] = {"encodeWithRBSXPCCoder:", "bundleIdentifier", "environment", "setEnvironment:"};
    const char *types[] = {"v24@0:8@16", "@16@0:8", "@16@0:8", "v24@0:8@16"};
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        Method method = context ? class_getInstanceMethod(context, sel_registerName(names[i])) : NULL;
        if (!method || strcmp(method_getTypeEncoding(method), types[i])) {
            syslog(LOG_ERR, "NEZHA location: Settings launch ABI unavailable for %s", names[i]); return;
        }
    }
    SEL selector = sel_registerName(names[0]);
    Method method = class_getInstanceMethod(context, selector);
    encode_launch_context = (void *)method_getImplementation(method);
    if (!class_addMethod(context, selector, (IMP)encode_settings_launch, method_getTypeEncoding(method)))
        method_setImplementation(method, (IMP)encode_settings_launch);
    syslog(LOG_NOTICE, "NEZHA location: Settings startup compatibility installed");
}

/* Extensions have no stderr console. Reuse the plugin's existing bounded
 * diagnostic transport, when present, so this result survives logd stalls. */
void nezha_wallpaper_location_set_reporter(void (*reporter)(const char *))
{
    __atomic_store_n(&diagnostic_reporter, reporter, __ATOMIC_RELEASE);
    if (reporter) reporter(authorization_hook_installed ? "authorization hook installed" : "authorization hook unavailable");
}

static unsigned char bounded_authorization(id self, SEL selector, int *status,
                                          CFStringRef bundleID, CFStringRef bundlePath)
{
    (void)selector;
    if (!status) return 0;
    NSXPCConnection *connection = [(id<NZLocationInternalConnection>)self connection];
    if (!connection) return 0;
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    NZAuthorizationReply *answer = [NZAuthorizationReply new];
    if (!ready || !answer) return 0;
    id<NZLocationInternalService> proxy = [connection remoteObjectProxyWithErrorHandler:^(NSError *error) {
        (void)error;
        dispatch_semaphore_signal(ready);
    }];
    if (!proxy) return 0;
    /* The original iOS 16 reply block checks error==nil, then copies the int
     * and reports success. Heap ownership keeps a late reply off caller memory. */
    [proxy getAuthorizationStatusForBundleID:(__bridge NSString *)bundleID
                               orBundlePath:(__bridge NSString *)bundlePath
                                 replyBlock:^(NSError *error, int value) {
        @synchronized (answer) {
            answer.succeeded = error == nil;
            if (!error) answer.status = value;
        }
        dispatch_semaphore_signal(ready);
    }];
    BOOL completed = dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)) == 0;
    unsigned char succeeded = 0;
    @synchronized (answer) {
        if (completed && answer.succeeded) {
            *status = answer.status;
            succeeded = 1;
        }
    }
    static unsigned reports;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 16) {
        dprintf(2, "NEZHA wallpaper: authorization query success=%u timeout=%u\n", succeeded, !completed);
        void (*reporter)(const char *) = __atomic_load_n(&diagnostic_reporter, __ATOMIC_ACQUIRE);
        if (reporter) {
            char text[64];
            snprintf(text, sizeof(text), "authorization success=%u timeout=%u", succeeded, !completed);
            reporter(text);
        }
    }
    return succeeded;
}

void nezha_wallpaper_location_install(void)
{
    if (!strcmp(getprogname(), "SpringBoard")) { install_settings_launch(); return; }
    if (!strcmp(getprogname(), "Preferences")) { install_privacy_availability(); return; }
    /* Both poster main threads query this same iOS 16 API while connecting their
     * editor scenes. The location daemon can be unavailable on this port, so an
     * unbounded synchronous XPC send prevents the editor from ever checking in. */
    if (strcmp(getprogname(), "AegirPoster") && strcmp(getprogname(), "WeatherPoster")) return;
    if (!dlopen("/System/Library/Frameworks/CoreLocation.framework/CoreLocation", RTLD_NOW | RTLD_LOCAL)) return;
    Class client = objc_getClass("CLLocationInternalClient");
    SEL selector = sel_registerName("getAuthorizationStatus:forBundleID:orBundlePath:");
    Method method = client ? class_getInstanceMethod(client, selector) : NULL;
    /* Verified against the target's method table, including its C unsigned-char
     * result and caller-owned int output. Other OS ABIs need their own audit. */
    const char *encoding = "C40@0:8^i16r^{__CFString=}24r^{__CFString=}32";
    if (!method || strcmp(method_getTypeEncoding(method), encoding)) {
        dprintf(2, "NEZHA wallpaper: authorization query ABI unavailable\n");
        return;
    }
    method_setImplementation(method, (IMP)bounded_authorization);
    authorization_hook_installed = YES;
    dprintf(2, "NEZHA wallpaper: bounded authorization query installed\n");
}

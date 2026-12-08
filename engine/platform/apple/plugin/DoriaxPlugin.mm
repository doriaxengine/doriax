// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

// Plugins of the Info.plist, and DoriaxApple's backend

#import "DoriaxPlugin.h"

#import "../Renderer.h"
#include "../DoriaxApple.h"
#include "service/NativePlugin.h"
#include "Log.h"

#import <objc/runtime.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>
#include <vector>

static NSMutableDictionary<NSString*, DoriaxPlugin*>* plugins = nil;

static std::string toString(NSString* text){
    const char* utf8 = text.UTF8String;
    return utf8 ? std::string(utf8) : std::string();
}

static NSString* toNSString(const std::string& text){
    NSString* value = [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
    return value ? value : @"";
}

static doriax::PluginValue toPluginValue(id value){
    if (!value || value == NSNull.null){
        return doriax::PluginValue();
    }
    if ([value isKindOfClass:NSNumber.class]){
        NSNumber* number = value;
        if (CFGetTypeID((__bridge CFTypeRef)number) == CFBooleanGetTypeID()){
            return doriax::PluginValue(number.boolValue ? true : false);
        }
        const char type = number.objCType[0];
        if (type == 'f' || type == 'd'){
            return doriax::PluginValue(number.doubleValue);
        }
        return doriax::PluginValue(number.longLongValue);
    }
    if ([value isKindOfClass:NSString.class]){
        return doriax::PluginValue(toString(value));
    }
    return doriax::PluginValue(toString([value description]));
}

@interface DoriaxPlugin ()
@property (nonatomic, readwrite, copy) NSString *pluginName;
@end

@implementation DoriaxPlugin

- (instancetype)init {
    self = [super init];
    if (self) {
        _pluginName = @"";
    }
    return self;
}

#if TARGET_OS_IPHONE
- (UIViewController *)viewController {
    // the game's window, also before it is the key one
    UIWindow* gameWindow = Renderer.view.window;
    for (UIScene* scene in UIApplication.sharedApplication.connectedScenes) {
        if (gameWindow) break;
        if (![scene isKindOfClass:UIWindowScene.class]) continue;
        for (UIWindow* window in ((UIWindowScene*)scene).windows) {
            if (window.isKeyWindow) {
                gameWindow = window;
                break;
            }
        }
    }
    UIViewController* controller = gameWindow.rootViewController;
    while (controller.presentedViewController) controller = controller.presentedViewController;
    return controller;
}
#else
- (NSWindow *)window {
    // the game's window, also while the app is in the background, when none is main or key
    return Renderer.view.window ?: (NSApplication.sharedApplication.mainWindow ?: NSApplication.sharedApplication.keyWindow);
}
#endif

- (void)onCreate {}
- (void)onPause {}
- (void)onResume {}
- (void)onOpenURL:(NSURL *)url {}

- (void)emit:(NSString *)event {
    [self emit:event values:@[]];
}

- (void)emit:(NSString *)event values:(NSArray *)values {
    std::vector<doriax::PluginValue> list;
    for (id value in values) {
        list.push_back(toPluginValue(value));
    }
    doriax::NativePlugin::systemEvent(toString(self.pluginName), toString(event), list);
}

+ (void)startPlugins {
    if (plugins) return;
    plugins = [NSMutableDictionary dictionary];

    NSDictionary* classes = [NSBundle.mainBundle objectForInfoDictionaryKey:@"DoriaxPlugins"];
    if (![classes isKindOfClass:NSDictionary.class]) return;

    // sorted, so every device creates them in the same order
    NSArray<NSString*>* names = [classes.allKeys sortedArrayUsingSelector:@selector(compare:)];
    for (NSString* name in names) {
        NSString* className = classes[name];
        Class pluginClass = [className isKindOfClass:NSString.class] ? NSClassFromString(className) : nil;
        if (!pluginClass || ![pluginClass isSubclassOfClass:DoriaxPlugin.class]) {
            // NSLog: this runs before the engine, and its log, exist
            NSLog(@"Plugin %@ has no DoriaxPlugin class named %@", name, className);
            continue;
        }
        DoriaxPlugin* plugin = [[pluginClass alloc] init];
        plugin.pluginName = name;
        plugins[name] = plugin;
    }
    for (NSString* name in names) {
        [plugins[name] onCreate];
    }

    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
#if TARGET_OS_IPHONE
    NSNotificationName pause = UISceneDidEnterBackgroundNotification;
    NSNotificationName resume = UISceneDidActivateNotification;
#else
    NSNotificationName pause = NSApplicationDidResignActiveNotification;
    NSNotificationName resume = NSApplicationDidBecomeActiveNotification;
#endif
    [center addObserverForName:pause object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification* note) {
        for (NSString* name in [plugins.allKeys sortedArrayUsingSelector:@selector(compare:)]) [plugins[name] onPause];
    }];
    [center addObserverForName:resume object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification* note) {
        for (NSString* name in [plugins.allKeys sortedArrayUsingSelector:@selector(compare:)]) [plugins[name] onResume];
    }];
}

+ (void)openURL:(NSURL *)url {
    [self startPlugins];
    for (NSString* name in [plugins.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        [plugins[name] onOpenURL:url];
    }
}

@end

namespace {

    // BOOL is a signed char where it isn't bool: Intel Macs
    constexpr bool charIsBool = !OBJC_BOOL_IS_BOOL;

    // A type encoding without its qualifiers, like const
    char baseType(const char* encoding){
        while (*encoding && strchr("rnNoORV", *encoding)) encoding++;
        return *encoding;
    }

    bool isIntegerType(char type){
        return type && (strchr("islqCISLQ", type) || (type == 'c' && !charIsBool));
    }

    // Whether a selector is in an ARC family, like init
    bool inFamily(const std::string& selector, const char* family){
        const size_t start = selector.find_first_not_of('_');
        const size_t length = strlen(family);
        if (start == std::string::npos || selector.compare(start, length, family) != 0) return false;
        const size_t next = start + length;
        return next >= selector.size() || !islower(static_cast<unsigned char>(selector[next]));
    }

    // These families return an object the caller owns
    bool returnsRetained(const std::string& selector){
        return inFamily(selector, "alloc") || inFamily(selector, "new") || inFamily(selector, "copy") || inFamily(selector, "mutableCopy");
    }

    // How well a value fits a parameter: -1 not at all, higher is closer
    int fit(char type, const doriax::PluginValue& value){
        const doriax::PluginValueType valueType = value.getType();
        if (type == '@') return 1;
        if (type == 'B') return (valueType == doriax::PluginValueType::BOOLEAN) ? 2 : -1;
        if (type == 'c' && charIsBool) return (valueType == doriax::PluginValueType::BOOLEAN) ? 2 : (valueType == doriax::PluginValueType::INTEGER) ? 1 : -1;
        // a float loses its fraction, so it fits least
        if (isIntegerType(type)) return (valueType == doriax::PluginValueType::INTEGER) ? 2 : (valueType == doriax::PluginValueType::NUMBER) ? 0 : -1;
        if (type == 'f' || type == 'd') return (valueType == doriax::PluginValueType::NUMBER) ? 2 : (valueType == doriax::PluginValueType::INTEGER) ? 1 : -1;
        return -1;
    }

    id toObject(const doriax::PluginValue& value){
        switch (value.getType()){
            case doriax::PluginValueType::BOOLEAN: return @(value.asBool());
            case doriax::PluginValueType::INTEGER: return @(value.asInteger());
            case doriax::PluginValueType::NUMBER: return @(value.asNumber());
            case doriax::PluginValueType::STRING: return toNSString(value.asString());
            default: return nil;
        }
    }

    template<typename T>
    void setArgument(NSInvocation* invocation, NSInteger index, T value){
        [invocation setArgument:&value atIndex:index];
    }

    // Methods its own class defines, not the base class's nor NSObject's
    std::vector<Method> findMethods(Class pluginClass, const std::string& name, size_t arity){
        std::vector<Method> methods;
        for (Class cls = pluginClass; cls && cls != DoriaxPlugin.class; cls = class_getSuperclass(cls)){
            unsigned int count = 0;
            Method* list = class_copyMethodList(cls, &count);
            for (unsigned int i = 0; i < count; i++){
                const SEL selector = method_getName(list[i]);
                const std::string selectorName = sel_getName(selector);
                const size_t colon = selectorName.find(':');
                const std::string first = selectorName.substr(0, colon);
                const size_t colons = std::count(selectorName.begin(), selectorName.end(), ':');
                if (first != name || colons != arity) continue;
                if ([DoriaxPlugin instancesRespondToSelector:selector] || first == "dealloc" || first[0] == '.') continue;
                // initializers take self over; a void initSDK is a method
                char returnType[16] = {};
                method_getReturnType(list[i], returnType, sizeof(returnType));
                if (inFamily(first, "init") && baseType(returnType) == '@') continue;
                methods.push_back(list[i]);
            }
            free(list);
        }
        return methods;
    }

    class ApplePlugins: public doriax::NativePluginBackend{
    public:
        virtual std::vector<std::string> getPlugins() override {
            std::vector<std::string> names;
            for (NSString* name in [plugins.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
                names.push_back(toString(name));
            }
            return names;
        }

        virtual bool hasPlugin(const std::string& plugin) override {
            return plugins[toNSString(plugin)] != nil;
        }

        virtual doriax::PluginValue call(const std::string& pluginName, const std::string& method, const std::vector<doriax::PluginValue>& args) override {
            DoriaxPlugin* plugin = plugins[toNSString(pluginName)];
            if (!plugin) return doriax::PluginValue();

            // the closest fit, the first found on a tie
            NSMethodSignature* signature = nil;
            SEL selector = nullptr;
            int bestFit = -1;
            for (Method candidate : findMethods(object_getClass(plugin), method, args.size())){
                NSMethodSignature* candidateSignature = [plugin methodSignatureForSelector:method_getName(candidate)];
                int total = 0;
                for (size_t i = 0; i < args.size() && total >= 0; i++){
                    const int argumentFit = fit(baseType([candidateSignature getArgumentTypeAtIndex:i + 2]), args[i]);
                    total = (argumentFit < 0) ? -1 : total + argumentFit;
                }
                if (total > bestFit){
                    bestFit = total;
                    signature = candidateSignature;
                    selector = method_getName(candidate);
                }
            }
            if (!signature){
                doriax::Log::error("Plugin %s has no method %s taking %zu arguments of these types", pluginName.c_str(), method.c_str(), args.size());
                return doriax::PluginValue();
            }

            NSInvocation* invocation = [NSInvocation invocationWithMethodSignature:signature];
            invocation.target = plugin;
            invocation.selector = selector;
            // the objects live until the call ends
            NSMutableArray* objects = [NSMutableArray array];
            for (size_t i = 0; i < args.size(); i++){
                const NSInteger index = static_cast<NSInteger>(i) + 2;
                const doriax::PluginValue& value = args[i];
                switch (baseType([signature getArgumentTypeAtIndex:index])){
                    case 'c': setArgument<char>(invocation, index, value.getType() == doriax::PluginValueType::BOOLEAN ? (value.asBool() ? 1 : 0) : static_cast<char>(value.asInteger())); break;
                    case 'B': setArgument<bool>(invocation, index, value.asBool()); break;
                    case 'i': setArgument<int>(invocation, index, static_cast<int>(value.asInteger())); break;
                    case 's': setArgument<short>(invocation, index, static_cast<short>(value.asInteger())); break;
                    case 'l': setArgument<long>(invocation, index, static_cast<long>(value.asInteger())); break;
                    case 'q': setArgument<long long>(invocation, index, value.asInteger()); break;
                    case 'C': setArgument<unsigned char>(invocation, index, static_cast<unsigned char>(value.asInteger())); break;
                    case 'I': setArgument<unsigned int>(invocation, index, static_cast<unsigned int>(value.asInteger())); break;
                    case 'S': setArgument<unsigned short>(invocation, index, static_cast<unsigned short>(value.asInteger())); break;
                    case 'L': setArgument<unsigned long>(invocation, index, static_cast<unsigned long>(value.asInteger())); break;
                    case 'Q': setArgument<unsigned long long>(invocation, index, static_cast<unsigned long long>(value.asInteger())); break;
                    case 'f': setArgument<float>(invocation, index, static_cast<float>(value.asNumber())); break;
                    case 'd': setArgument<double>(invocation, index, value.asNumber()); break;
                    default: {
                        id object = toObject(value);
                        if (object) [objects addObject:object];
                        __unsafe_unretained id argument = object;
                        [invocation setArgument:&argument atIndex:index];
                        break;
                    }
                }
            }

            @try {
                [invocation invoke];
            } @catch (NSException* exception) {
                doriax::Log::error("Plugin %s.%s failed: %s", pluginName.c_str(), method.c_str(), toString(exception.reason ?: exception.name).c_str());
                return doriax::PluginValue();
            }

            const char returnType = baseType(signature.methodReturnType);
            switch (returnType){
                case 'v': return doriax::PluginValue();
                case 'c': {
                    char value = 0;
                    [invocation getReturnValue:&value];
                    return charIsBool ? doriax::PluginValue(value != 0) : doriax::PluginValue(static_cast<int>(value));
                }
                case 'B': { bool value = false; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'i': { int value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 's': { short value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'l': { long value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'q': { long long value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'C': { unsigned char value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'I': { unsigned int value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'S': { unsigned short value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'L': { unsigned long value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'Q': { unsigned long long value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'f': { float value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case 'd': { double value = 0; [invocation getReturnValue:&value]; return doriax::PluginValue(value); }
                case '@': {
                    __unsafe_unretained id value = nil;
                    [invocation getReturnValue:&value];
                    if (returnsRetained(sel_getName(selector))){
                        // released when this ends, as the call gave it
                        id owned = (__bridge_transfer id)(__bridge void*)value;
                        return toPluginValue(owned);
                    }
                    return toPluginValue(value);
                }
                default:
                    doriax::Log::warn("Plugin %s.%s returns a type the game can't take", pluginName.c_str(), method.c_str());
                    return doriax::PluginValue();
            }
        }
    };

}

doriax::NativePluginBackend* DoriaxApple::getNativePluginBackend(){
    [DoriaxPlugin startPlugins];
    static ApplePlugins backend;
    return &backend;
}

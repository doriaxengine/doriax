// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#import <Foundation/Foundation.h>
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#import <UIKit/UIKit.h>
#else
#import <AppKit/AppKit.h>
#endif

NS_ASSUME_NONNULL_BEGIN

// Base of an iOS or macOS plugin, created before the engine starts.
// NativePlugin calls its own methods on the main thread.
@interface DoriaxPlugin : NSObject

// The name NativePlugin calls it by
@property (nonatomic, readonly, copy) NSString *pluginName;

#if TARGET_OS_IPHONE
// What to present a screen from
@property (nonatomic, readonly, nullable) UIViewController *viewController;
#else
@property (nonatomic, readonly, nullable) NSWindow *window;
#endif

// On the main thread. onCreate runs before the engine starts.
- (void)onCreate;
- (void)onPause;
- (void)onResume;
// The app was opened with a URL, like a link of one of its schemes
- (void)onOpenURL:(NSURL *)url;

// To NativePlugin.onEvent, from any thread. Values are NSNumber,
// NSString or NSNull; others go as their description
- (void)emit:(NSString *)event;
- (void)emit:(NSString *)event values:(NSArray *)values;

// Called by the app
+ (void)startPlugins;
+ (void)openURL:(NSURL *)url;

@end

NS_ASSUME_NONNULL_END

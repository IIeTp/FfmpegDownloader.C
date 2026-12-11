#import <UIKit/UIKit.h>

#include "mobile_runtime_contract.h"

@interface FmdRuntimeDelegate : UIResponder <UIApplicationDelegate>
@end

@interface FmdRuntimeScene : UIResponder <UIWindowSceneDelegate>
@property(strong, nonatomic) UIWindow *window;
@end

@implementation FmdRuntimeDelegate
@end

@implementation FmdRuntimeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)connectionOptions
{
    (void)session;
    (void)connectionOptions;
    if (![scene isKindOfClass:[UIWindowScene class]]) {
        return;
    }
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [[UIViewController alloc] init];
    [self.window makeKeyAndVisible];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSBundle *bundle = [NSBundle mainBundle];
        NSURL *documents = [NSURL fileURLWithPath:[NSHomeDirectory() stringByAppendingPathComponent:@"Documents"]
                                     isDirectory:YES];
        NSURL *input = [bundle URLForResource:@"input" withExtension:@"ts"];
        NSURL *output = [documents URLByAppendingPathComponent:@"output.mkv"];
        if (![[NSFileManager defaultManager] createDirectoryAtURL:documents withIntermediateDirectories:YES
                                                       attributes:nil error:NULL]) {
            NSLog(@"Could not create fixture output directory");
            return;
        }
        bool ok = bundle.privateFrameworksURL != nil && input != nil &&
            fmd_mobile_runtime_contract(bundle.privateFrameworksURL.fileSystemRepresentation,
                                        input.fileSystemRepresentation, output.fileSystemRepresentation);
        NSURL *status = [documents URLByAppendingPathComponent:@"result.txt"];
        NSString *result = ok ? @"pass\n" : @"fail\n";
        NSError *error = nil;
        if (![result writeToURL:status atomically:YES encoding:NSUTF8StringEncoding error:&error]) {
            NSLog(@"Could not publish fixture status: %@", error);
        }
    });
}
@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([FmdRuntimeDelegate class]));
    }
}

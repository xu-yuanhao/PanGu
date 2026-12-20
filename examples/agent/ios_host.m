/* UIKit only supplies the application sandbox and reports the C check. */
#import <UIKit/UIKit.h>
#include "embedded.h"

@interface SessionCheck : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation SessionCheck
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
  (void)app;
  (void)options;
  self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
  UIViewController *controller = [UIViewController new];
  UILabel *label = [[UILabel alloc] initWithFrame:self.window.bounds];
  label.textAlignment = NSTextAlignmentCenter;
  label.text = @"Checking PanGu sessions";
  controller.view = label;
  self.window.rootViewController = controller;
  [self.window makeKeyAndVisible];
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    @autoreleasepool {
      NSFileManager *files = [NSFileManager defaultManager];
      NSURL *dir = [files.temporaryDirectory URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
      NSString *result = @"FAIL directory";
      if ([files createDirectoryAtURL:dir withIntermediateDirectories:NO attributes:nil error:nil]) {
        result = @"PASS JSONL SQLite";
        for (NSString *name in @[@"session.jsonl", @"session.sqlite"]) {
          NSURL *file = [dir URLByAppendingPathComponent:name];
          NSData *path = [file.path dataUsingEncoding:NSUTF8StringEncoding];
          pg_session_backend backend = [name hasSuffix:@"jsonl"] ? PG_STORE_JSONL : PG_STORE_SQLITE;
          int rc = pg_example_embedded_check(backend, (pangu_slice){path.bytes, path.length});
          if (rc) {
            result = [NSString stringWithFormat:@"FAIL %@ embedded.c %d", name, rc];
            break;
          }
        }
        if (![files removeItemAtURL:dir error:nil]) result = @"FAIL cleanup";
      }
      NSString *token = NSProcessInfo.processInfo.environment[@"PANGU_CHECK_ID"];
      if (token && [[NSUUID alloc] initWithUUIDString:token]) {
        NSURL *receipt = [files.temporaryDirectory URLByAppendingPathComponent:token];
        if (![result writeToURL:receipt atomically:YES encoding:NSUTF8StringEncoding error:nil])
          result = @"FAIL receipt";
      }
      dispatch_async(dispatch_get_main_queue(), ^{ label.text = result; });
    }
  });
  return YES;
}
@end

int main(int argc, char **argv) {
  @autoreleasepool {
    return UIApplicationMain(argc, argv, nil, NSStringFromClass(SessionCheck.class));
  }
}

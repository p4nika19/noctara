#include "ui/TrackNotifier.hpp"

#include <Foundation/Foundation.h>
#include <UserNotifications/UserNotifications.h>

namespace noctara::ui {

void TrackNotifier::sendNative(const QString& title, const QString& artist, const QString& cover)
{
    @autoreleasepool {
        // UNUserNotificationCenter requires a real .app bundle (calling it from an unbundled CLI/test binary
        // throws NSInternalInconsistencyException).
        if ([NSBundle mainBundle].bundleIdentifier == nullptr) {
            return;
        }
        UNUserNotificationCenter* center = [UNUserNotificationCenter currentNotificationCenter];
        NSString* nsTitle = title.toNSString();
        NSString* nsBody = artist.toNSString();
        NSString* nsCover = cover.isEmpty() ? nullptr : cover.toNSString();

        [center requestAuthorizationWithOptions:UNAuthorizationOptionAlert
                              completionHandler:^(BOOL granted, NSError* /*error*/) {
                                if (!granted) {
                                    return;
                                }
                                UNMutableNotificationContent* content = [[UNMutableNotificationContent alloc] init];
                                content.title = nsTitle;
                                content.body = nsBody;
                                if (nsCover != nullptr) {
                                    // UNNotificationAttachment moves the file into its own store, so copy it first.
                                    NSString* tempPath = [NSTemporaryDirectory()
                                        stringByAppendingPathComponent:[[[NSUUID UUID] UUIDString]
                                                                           stringByAppendingPathExtension:@"png"]];
                                    NSFileManager* fm = [NSFileManager defaultManager];
                                    if ([fm copyItemAtPath:nsCover toPath:tempPath error:nullptr]) {
                                        NSURL* fileUrl = [NSURL fileURLWithPath:tempPath];
                                        UNNotificationAttachment* attachment =
                                            [UNNotificationAttachment attachmentWithIdentifier:@"cover"
                                                                                           URL:fileUrl
                                                                                       options:nullptr
                                                                                         error:nullptr];
                                        if (attachment != nullptr) {
                                            content.attachments = @[ attachment ];
                                        } else {
                                            [fm removeItemAtPath:tempPath error:nullptr];
                                        }
                                    }
                                }
                                UNNotificationRequest* request =
                                    [UNNotificationRequest requestWithIdentifier:@"noctara.track"
                                                                         content:content
                                                                         trigger:nullptr];
                                [center addNotificationRequest:request withCompletionHandler:nullptr];
                              }];
    }
}

}  // namespace noctara::ui

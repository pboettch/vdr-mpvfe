// SPDX-License-Identifier: GPL-2.0-or-later
//
// After a patch by stegro (vdr-portal.de), tested on a Mac with --vo=gpu-next.
#import "macos_app.h"

#import <AppKit/AppKit.h>

#include <atomic>
#include <thread>

namespace vdrfe {

int run_with_cocoa_loop(std::function<int()> client)
{
  @autoreleasepool {
    NSApplication *app = [NSApplication sharedApplication];
    // a regular app: a Dock icon, and the window can take the keyboard
    [app setActivationPolicy:NSApplicationActivationPolicyRegular];
    [app finishLaunching];

    std::atomic<int> rc{0};
    std::thread worker([&] {
      rc = client();
      dispatch_async(dispatch_get_main_queue(), ^{
        [NSApp stop:nil];
        // [NSApp run] looks at the stop flag only after an event: post one
        NSEvent *ev = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                         location:NSZeroPoint
                                    modifierFlags:0
                                        timestamp:0
                                     windowNumber:0
                                          context:nil
                                          subtype:0
                                            data1:0
                                            data2:0];
        [NSApp postEvent:ev atStart:YES];
      });
    });

    [app run];
    worker.join();
    return rc.load();
  }
}

} // namespace vdrfe

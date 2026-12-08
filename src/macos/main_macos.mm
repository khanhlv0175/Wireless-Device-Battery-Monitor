// macOS front end for BatteryHub.
//
// Two modes in one binary:
//   * CLI:  --list / --dump / --once print device readings to stdout and exit (no GUI). These mirror
//           the Windows/Linux diagnostic switches and are what you paste into a device-report issue.
//   * GUI:  a menu-bar (NSStatusItem) app that polls on a worker thread and lists each device with
//           its battery level, refreshed on a timer. Quit from the menu.
//
// The device polling itself is fully shared: PollAllDevices() / DumpHidCollections() come from
// devices_macos.cpp and the portable vendor drivers.

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include <mutex>
#include <string>
#include <vector>

#include "../devices.h"
#include "../platform_compat.h"

namespace {

const int kRefreshSeconds = 30;

// The HID backend keeps process-wide state (manager, open devices) and schedules input callbacks on
// the polling thread's run loop, so only one poll may run at a time. "Refresh now" and the timer
// loop both go through here.
std::mutex g_pollMutex;
std::vector<DeviceStatus> PollSerialized() {
    std::lock_guard<std::mutex> lock(g_pollMutex);
    return PollAllDevices();
}

std::string LevelText(const DeviceStatus& d) {
    if (d.percent >= 0) {
        std::string s = std::to_string(d.percent) + "%";
        if (d.full) s += " (full)";
        else if (d.charging) s += " (charging)";
        return s;
    }
    if (!d.levelText.empty()) return WideToUtf8(d.levelText);
    if (d.full) return "full";
    if (d.charging) return "charging";
    if (!d.note.empty()) return WideToUtf8(d.note);
    return "--";
}

NSString* Ns(const std::string& s) {
    return [NSString stringWithUTF8String:s.c_str()];
}

int RunCli(const std::string& mode) {
    if (mode == "--dump") {
        fputs(WideToUtf8(DumpHidCollections()).c_str(), stdout);
        ShutdownDevices();
        return 0;
    }
    // --list / --once: poll and print one line per device. The poll runs on a worker thread while
    // the main run loop spins, exactly like the menu-bar app, so the CLI exercises the same path.
    __block std::vector<DeviceStatus> devs;
    __block BOOL done = NO;
    [NSThread detachNewThreadWithBlock:^{
        devs = PollSerialized();
        done = YES;
    }];
    while (!done) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
    if (devs.empty()) {
        printf("No supported devices found.\n");
    }
    for (const auto& d : devs) {
        std::string name = WideToUtf8(d.name);
        std::string via = WideToUtf8(d.via);
        std::string detail = WideToUtf8(d.detail);
        printf("%-32s %-14s %s%s%s\n", name.c_str(), via.c_str(), LevelText(d).c_str(),
               detail.empty() ? "" : "  ", detail.c_str());
    }
    ShutdownDevices();
    return 0;
}

}  // namespace

// ---- GUI ---------------------------------------------------------------------------------------

@interface AppController : NSObject
@property(strong) NSStatusItem* statusItem;
@property(assign) BOOL running;
@end

@implementation AppController {
    std::vector<DeviceStatus> _latest;
}

- (void)applicationDidFinishLaunching:(NSNotification*)note {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.statusItem.button.title = @"BAT";
    [self rebuildMenu];
    self.running = YES;
    [NSThread detachNewThreadSelector:@selector(pollLoop) toTarget:self withObject:nil];
}

- (void)applicationWillTerminate:(NSNotification*)note {
    self.running = NO;
    ShutdownDevices();
}

// Worker thread: poll, then hand the results to the main thread to update the UI.
- (void)pollLoop {
    while (self.running) {
        std::vector<DeviceStatus> devs = PollSerialized();
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_latest = devs;
            [self rebuildMenu];
        });
        for (int i = 0; i < kRefreshSeconds && self.running; i++) PlatSleep(1000);
    }
}

- (void)rebuildMenu {
    NSMenu* menu = [[NSMenu alloc] init];
    int lowest = -1;

    if (_latest.empty()) {
        [menu addItemWithTitle:@"Scanning for devices..." action:nil keyEquivalent:@""];
    } else {
        for (const auto& d : _latest) {
            std::string title = WideToUtf8(d.name) + "  —  " + LevelText(d);
            NSMenuItem* item = [menu addItemWithTitle:Ns(title) action:nil keyEquivalent:@""];
            std::string sub = WideToUtf8(d.via);
            if (!d.detail.empty()) sub += (sub.empty() ? "" : "  ·  ") + WideToUtf8(d.detail);
            if (!sub.empty()) item.toolTip = Ns(sub);
            if (d.percent >= 0 && (lowest < 0 || d.percent < lowest)) lowest = d.percent;
        }
    }

    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:@"Refresh now" action:@selector(refreshNow) keyEquivalent:@"r"].target = self;
    [menu addItemWithTitle:@"Quit BatteryHub" action:@selector(quit) keyEquivalent:@"q"].target = self;
    self.statusItem.menu = menu;

    self.statusItem.button.title = lowest >= 0
        ? [NSString stringWithFormat:@"%d%%", lowest]
        : @"BAT";
}

- (void)refreshNow {
    [NSThread detachNewThreadSelector:@selector(refreshOnce) toTarget:self withObject:nil];
}

- (void)refreshOnce {
    std::vector<DeviceStatus> devs = PollSerialized();
    dispatch_async(dispatch_get_main_queue(), ^{
        self->_latest = devs;
        [self rebuildMenu];
    });
}

- (void)quit {
    self.running = NO;
    [NSApp terminate:nil];
}

@end

int main(int argc, const char* argv[]) {
    if (argc > 1) {
        std::string arg = argv[1];
        if (arg == "--list" || arg == "--once" || arg == "--dump") return RunCli(arg);
        if (arg == "--help" || arg == "-h") {
            printf("BatteryHub (macOS)\n"
                   "  (no args)   run the menu-bar app\n"
                   "  --list      print each device and its battery level, then exit\n"
                   "  --dump      print every HID collection (for reporting a new device)\n");
            return 0;
        }
    }
    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];  // menu-bar only, no Dock icon
        AppController* controller = [[AppController alloc] init];
        app.delegate = (id<NSApplicationDelegate>)controller;
        [app run];
    }
    return 0;
}

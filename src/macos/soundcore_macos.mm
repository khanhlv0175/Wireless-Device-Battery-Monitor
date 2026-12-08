// Anker Soundcore Bluetooth headphones and earbuds on macOS.
//
// Same protocol as src/drivers/soundcore.cpp (Windows), which this mirrors: battery level and
// charging status are read over the Soundcore RFCOMM control channel (vendor service
// 0cf12d31-fac3-4553-bd80-d6832e7XXXXX), with the Google Fast Pair message stream and standard SPP
// as fallbacks. Packet framing and decoding are shared through soundcore_protocol.h; only the
// transport differs: IOBluetooth instead of Winsock AF_BTH sockets.
//
// Only paired devices that macOS reports as connected and that either expose a Soundcore vendor
// RFCOMM service or carry a Soundcore/Anker name are queried. If another app holds the RFCOMM
// channel, the open fails and the last known level is kept for the grace period.
//
// Threading: IOBluetooth delivers channel callbacks on the run loop of the thread that opened the
// channel, so every wait below pumps the current thread's run loop.
#import <Foundation/Foundation.h>
#import <IOBluetooth/IOBluetooth.h>

#include <algorithm>
#include <cwctype>
#include <map>
#include <string>
#include <vector>

#include "../drivers/drivers.h"
#include "../drivers/soundcore_protocol.h"

@interface SCChannelSink : NSObject <IOBluetoothRFCOMMChannelDelegate>
@property(nonatomic, readonly) NSMutableData* data;
@property(nonatomic) BOOL closed;
@end

@implementation SCChannelSink
- (instancetype)init {
    if ((self = [super init])) _data = [NSMutableData data];
    return self;
}
- (void)rfcommChannelData:(IOBluetoothRFCOMMChannel*)ch data:(void*)ptr length:(size_t)len {
    if (_data.length < 8192) [_data appendBytes:ptr length:len];
}
- (void)rfcommChannelClosed:(IOBluetoothRFCOMMChannel*)ch {
    _closed = YES;
}
@end

namespace {

enum class Svc { Vendor, FastPair, Spp };

struct Candidate {
    Svc kind;
    BluetoothRFCOMMChannelID channel;
};

struct SoundcoreDev {
    IOBluetoothDevice* dev = nil;
    std::wstring name;
    std::wstring addrText;  // 12 upper-case hex digits, like the Windows key
    std::vector<Candidate> channels;  // vendor first, then Fast Pair, then SPP
};

std::wstring ToWide(NSString* s) {
    return s ? Utf8ToWide(std::string(s.UTF8String ? s.UTF8String : "")) : std::wstring();
}

std::string LowerAscii(const std::wstring& s) {
    std::string out;
    out.reserve(s.size());
    for (wchar_t ch : s) out.push_back(ch < 128 ? (char)towlower(ch) : '?');
    return out;
}

// Kept in step with LooksLikeSoundcore() in src/drivers/soundcore.cpp.
bool LooksLikeSoundcore(const std::wstring& name) {
    std::string n = LowerAscii(name);
    static const char* const kHints[] = {
        "soundcore", "anker",
        "life q20", "life q30", "life q35", "life tune", "life p3", "life a3", "life dot", "life note",
        "space q45", "space one", "space a40",
        "liberty ", "sport x10", "sport x20", "aerofit", "aeroclip", "vr p10", "sleep a10", "sleep a20",
    };
    for (const char* h : kHints)
        if (n.find(h) != std::string::npos) return true;
    return false;
}

// Classifies one SDP service-class UUID (any length, normalised to 128 bits).
bool ClassifyUuid(IOBluetoothSDPUUID* raw, Svc& kind) {
    IOBluetoothSDPUUID* u = [raw getUUIDWithLength:16];
    if (!u || u.length != 16) return false;
    const uint8_t* b = (const uint8_t*)u.bytes;
    static const uint8_t kVendorPrefix[13] = { 0x0C, 0xF1, 0x2D, 0x31, 0xFA, 0xC3, 0x45, 0x53,
                                               0xBD, 0x80, 0xD6, 0x83, 0x2E };
    static const uint8_t kFastPair[16] = { 0xDF, 0x21, 0xFE, 0x2C, 0x25, 0x15, 0x4F, 0xDB,
                                           0x88, 0x86, 0xF1, 0x2C, 0x4D, 0x67, 0x92, 0x7C };
    if (memcmp(b, kVendorPrefix, 13) == 0 && (b[13] & 0xF0) == 0x70) { kind = Svc::Vendor; return true; }
    if (memcmp(b, kFastPair, 16) == 0) { kind = Svc::FastPair; return true; }
    if ([u isEqualToUUID:[[IOBluetoothSDPUUID uuid16:kBluetoothSDPUUID16ServiceClassSerialPort]
                             getUUIDWithLength:16]]) {
        kind = Svc::Spp;
        return true;
    }
    return false;
}

std::vector<Candidate> RfcommServices(IOBluetoothDevice* dev) {
    std::vector<Candidate> vendor, fastPair, spp;
    for (IOBluetoothSDPServiceRecord* rec in dev.services ?: @[]) {
        BluetoothRFCOMMChannelID ch = 0;
        if ([rec getRFCOMMChannelID:&ch] != kIOReturnSuccess || ch == 0) continue;
        IOBluetoothSDPDataElement* list =
            [rec getAttributeDataElement:kBluetoothSDPAttributeIdentifierServiceClassIDList];
        if (!list) continue;
        // IOBluetooth hands a one-entry class-ID list back as the bare UUID element, not a sequence.
        NSArray* items = [list getTypeDescriptor] == kBluetoothSDPDataElementTypeUUID
                             ? @[ list ]
                             : ([list getArrayValue] ?: @[]);
        for (IOBluetoothSDPDataElement* el in items) {
            IOBluetoothSDPUUID* u = [el getUUIDValue];
            Svc kind;
            if (!u || !ClassifyUuid(u, kind)) continue;
            (kind == Svc::Vendor ? vendor : kind == Svc::FastPair ? fastPair : spp).push_back({kind, ch});
            break;
        }
    }
    std::vector<Candidate> out = vendor;
    out.insert(out.end(), fastPair.begin(), fastPair.end());
    out.insert(out.end(), spp.begin(), spp.end());
    return out;
}

std::vector<SoundcoreDev> FindConnectedSoundcore() {
    std::vector<SoundcoreDev> out;
    for (IOBluetoothDevice* dev in [IOBluetoothDevice pairedDevices] ?: @[]) {
        if (![dev isConnected]) continue;  // never page a device that is not connected
        std::wstring name = ToWide(dev.name ?: dev.nameOrAddress);
        std::vector<Candidate> chans = RfcommServices(dev);
        bool hasVendor = !chans.empty() && chans.front().kind == Svc::Vendor;
        if (!hasVendor && !LooksLikeSoundcore(name)) continue;
        if (chans.empty()) continue;  // nothing to talk to (SDP not cached yet)

        SoundcoreDev d;
        d.dev = dev;
        d.name = name;
        NSString* addr = [[dev.addressString uppercaseString] stringByReplacingOccurrencesOfString:@"-"
                                                                                       withString:@""];
        addr = [addr stringByReplacingOccurrencesOfString:@":" withString:@""];
        d.addrText = ToWide(addr);
        d.channels = std::move(chans);
        out.push_back(std::move(d));
    }
    return out;
}

// Pumps this thread's run loop until `done()` or the deadline.
template <class Done>
void PumpUntil(ULONGLONG deadline, Done done) {
    while (!done() && GetTickCount64() < deadline)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, true);
}

// Sends a 10-byte empty Soundcore command and waits for the matching inbound packet.
bool Exchange(IOBluetoothRFCOMMChannel* ch, SCChannelSink* sink, Soundcore::Command cmd,
              Soundcore::Packet& reply, int timeoutMs) {
    auto req = Soundcore::BuildEmptyRequest(cmd);
    sink.data.length = 0;
    if ([ch writeSync:req.data() length:(UInt16)req.size()] != kIOReturnSuccess) return false;
    bool found = false;
    PumpUntil(GetTickCount64() + (ULONGLONG)timeoutMs, [&] {
        if (sink.closed) return true;
        found = Soundcore::FindInboundPacket((const uint8_t*)sink.data.bytes, sink.data.length, cmd, reply);
        return found;
    });
    return found;
}

struct CachedModel {
    Soundcore::Scale scale;
    bool dualHint = false;
    bool probed = false;
    int lastPercent = -1;
    bool lastCharging = false;
    bool lastDual = false;
    int lastLeft = -1;
    int lastRight = -1;
    BluetoothRFCOMMChannelID workingChannel = 0;  // tried first next time (e.g. R60i NC refuses its vendor channel)
};
std::map<std::wstring, CachedModel> g_modelCache;  // polls are serialized by the caller

bool QueryDevice(const SoundcoreDev& dev, const Candidate& svc, Soundcore::BatteryStatus& st) {
    SCChannelSink* sink = [[SCChannelSink alloc] init];
    IOBluetoothRFCOMMChannel* ch = nil;
    if ([dev.dev openRFCOMMChannelSync:&ch withChannelID:svc.channel delegate:sink] != kIOReturnSuccess || !ch)
        return false;
    // Let the channel finish opening (openRFCOMMChannelSync can return before it is writable).
    PumpUntil(GetTickCount64() + 2500, [&] { return [ch isOpen] || sink.closed; });

    bool ok = false;
    if ([ch isOpen]) {
        if (svc.kind == Svc::FastPair) {
            // The Fast Pair stream pushes its battery packet unprompted right after connecting.
            PumpUntil(GetTickCount64() + 3000, [&] {
                ok = Soundcore::ParseFastPairStream((const uint8_t*)sink.data.bytes, sink.data.length, st);
                return ok || sink.closed;
            });
        } else {
            CachedModel& cache = g_modelCache[dev.addrText];
            if (!cache.probed) {
                cache.probed = true;
                cache.scale = Soundcore::ScaleFromNameLower(LowerAscii(dev.name));
                Soundcore::Packet sn;
                if (Exchange(ch, sink, Soundcore::kCmdSerialAndFw, sn, 600)) {
                    std::string code = Soundcore::ExtractModelCode(sn.body);
                    if (!code.empty()) {
                        cache.scale = Soundcore::ScaleForModelCode(code);
                        cache.dualHint = Soundcore::IsDualModelCode(code);
                    }
                }
            }
            Soundcore::Packet lvl;
            if (Exchange(ch, sink, Soundcore::kCmdBatteryLevel, lvl, 1000) &&
                Soundcore::ParseBatteryLevelBody(lvl.body, cache.scale, st)) {
                ok = true;
                Soundcore::Packet chg;
                if (Exchange(ch, sink, Soundcore::kCmdBatteryCharging, chg, 800))
                    Soundcore::ApplyBatteryChargingBody(chg.body, st);
            } else {
                // Fallback for models that only report battery inside the 01 01 state update packet.
                Soundcore::Packet state;
                if (Exchange(ch, sink, Soundcore::kCmdState, state, 1200)) {
                    std::string code = Soundcore::ExtractModelCode(state.body);
                    if (!code.empty()) {
                        cache.scale = Soundcore::ScaleForModelCode(code);
                        cache.dualHint = Soundcore::IsDualModelCode(code);
                    }
                    ok = Soundcore::ParseStateUpdateBody(state.body, cache.scale, cache.dualHint, st);
                }
            }
        }
    }
    [ch setDelegate:nil];
    [ch closeChannel];
    return ok;
}

std::wstring Pct(int v) { return v >= 0 ? std::to_wstring(v) + L"%" : L"-"; }

}  // namespace

namespace {
void PollSoundcoreOnThisThread(PollContext& ctx);
}

// IOBluetooth only finds devices and delivers RFCOMM callbacks on the main thread (off it, the paired
// list comes back without the connected earbuds), so the query runs there. The poll worker waits;
// the waits inside pump the main run loop, so the menu bar stays responsive meanwhile.
void PollSoundcore(PollContext& ctx) {
    if ([NSThread isMainThread]) {
        PollSoundcoreOnThisThread(ctx);
        return;
    }
    // Not dispatch_sync on the main queue: openRFCOMMChannelSync waits on work IOBluetooth queues to
    // the main queue, which cannot run while we are already inside a main-queue block (the open
    // fails with kIOReturnError). A run-loop block leaves the main queue free to drain.
    PollContext* p = &ctx;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    CFRunLoopRef mainLoop = CFRunLoopGetMain();
    CFRunLoopPerformBlock(mainLoop, kCFRunLoopCommonModes, ^{
        PollSoundcoreOnThisThread(*p);
        dispatch_semaphore_signal(done);
    });
    CFRunLoopWakeUp(mainLoop);
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
}

namespace {
void PollSoundcoreOnThisThread(PollContext& ctx) {
    @autoreleasepool {
        for (const SoundcoreDev& d : FindConnectedSoundcore()) {
            CachedModel& cache = g_modelCache[d.addrText];
            Soundcore::BatteryStatus st;
            bool ok = false;
            std::vector<Candidate> order = d.channels;
            std::stable_partition(order.begin(), order.end(), [&](const Candidate& c) {
                return c.channel == cache.workingChannel;
            });
            for (const Candidate& svc : order) {
                st = Soundcore::BatteryStatus();
                if (QueryDevice(d, svc, st)) { ok = true; cache.workingChannel = svc.channel; break; }
            }
            if (ok && st.percent >= 0) {
                cache.lastPercent = st.percent;
                cache.lastCharging = st.charging;
                cache.lastDual = st.dual;
                cache.lastLeft = st.left;
                cache.lastRight = st.right;
            } else if (cache.lastPercent >= 0) {
                // Keep the last known level if a query timed out momentarily while connected.
                st.percent = cache.lastPercent;
                st.charging = cache.lastCharging;
                st.dual = cache.lastDual;
                st.left = cache.lastLeft;
                st.right = cache.lastRight;
                ok = true;
            }
            if (!ok || st.percent < 0) continue;

            DeviceStatus s;
            s.key = L"soundcore:" + d.addrText;
            s.name = d.name;
            s.via = L"Bluetooth";
            s.kind = DeviceKind::Headset;
            s.percent = st.percent;
            s.charging = st.charging;
            if (st.dual) s.detail = L"L " + Pct(st.left) + L", R " + Pct(st.right);
            s.graceSec = 1800;
            ctx.out.push_back(s);
        }
    }
}
}  // namespace

// macOS HID backend for the shared vendor drivers.
//
// Uses the IOKit HID Manager directly, so no third-party HID library is required. The report-buffer
// conventions are deliberately identical to the Windows and Linux backends (and to hidapi):
//   * Write/SetFeature: data[0] is the report ID (0 for unnumbered), zero-padded to report length.
//   * Read: a leading zero report ID is stripped; a numbered report keeps its ID in data[0].
// That lets every portable vendor driver in src/drivers/ compile and run unchanged.
//
// IOKit framing (same as hidapi's mac backend): for a numbered report the buffer passed to
// IOHIDDeviceSetReport/GetReport and handed to the input-report callback already starts with the
// report ID. Only an unnumbered report (ID 0) has the leading byte skipped.
//
// macOS publishes one IOHIDDevice per top-level (application) collection, so a device's vendor
// collection shows up next to its generic mouse/keyboard collection, matching the per-collection
// HIDP_CAPS model the Windows drivers were written against. Report lengths are taken from the raw
// report descriptor (kIOHIDReportDescriptorKey) parsed exactly like the Linux backend does, so the
// in/out/feature byte lengths match byte-for-byte across platforms.

#ifndef __APPLE__
// Intentionally empty on other platforms.
#else

#include "../hid.h"

#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <deque>
#include <map>
#include <memory>
#include <vector>

namespace {

// ---- report-descriptor parsing (identical semantics to the Linux backend) ----------------------

struct ReportInfo {
    int in = 0, out = 0, feat = 0;
    USHORT usagePage = 0, usage = 0;
};
using ReportBits = std::map<int, std::array<int, 3>>;  // report id -> {input, output, feature} bits

// Lengths follow HIDP_CAPS on Windows, which the drivers' collection filters were written against:
// every report type that exists counts one report-ID byte, even when the device does not number its
// reports (an unnumbered 32-byte report is 33), and a type the collection lacks stays 0.
void FinalizeCollection(ReportInfo& r, const ReportBits& bits, bool) {
    for (const auto& [id, arr] : bits) {
        (void)id;
        if (arr[0] > 0) r.in = std::max(r.in, (arr[0] + 7) / 8 + 1);
        if (arr[1] > 0) r.out = std::max(r.out, (arr[1] + 7) / 8 + 1);
        if (arr[2] > 0) r.feat = std::max(r.feat, (arr[2] + 7) / 8 + 1);
    }
}

unsigned ItemData(const unsigned char* p, int n) {
    unsigned v = 0;
    for (int i = 0; i < n; i++) v |= ((unsigned)p[i]) << (8 * i);
    return v;
}

// Split a report descriptor into application collections so the vendor drivers' page/usage filters
// see the same collections they do on Windows.
std::vector<ReportInfo> ParseReportDescriptor(const unsigned char* d, size_t n) {
    std::vector<ReportInfo> result;
    ReportInfo cur;
    ReportBits bits;
    int reportSize = 0, reportCount = 0, reportId = 0, depth = 0;
    USHORT usagePage = 0, usage = 0;
    bool hasIds = false;
    size_t i = 0;
    auto flush = [&]() {
        FinalizeCollection(cur, bits, hasIds);
        result.push_back(cur);
        cur = ReportInfo();
        bits.clear();
    };
    while (i < n) {
        unsigned char prefix = d[i++];
        int size = prefix & 3;
        if (size == 3) size = 4;
        if (i + (size_t)size > n) break;
        unsigned data = ItemData(d + i, size);
        i += (size_t)size;
        int type = (prefix >> 2) & 3;  // 0 main, 1 global, 2 local
        int tag = (prefix >> 4) & 0x0F;
        if (type == 1) {  // global
            if (tag == 0) usagePage = (USHORT)data;
            else if (tag == 7) reportSize = (int)data;
            else if (tag == 9) reportCount = (int)data;
            else if (tag == 8) { reportId = (int)data; if (reportId) hasIds = true; }
        } else if (type == 2) {  // local
            if (tag == 0 && !usage) usage = (USHORT)data;
        } else if (type == 0) {  // main
            if (tag == 0x0A) {  // Collection
                if (data == 1 && depth == 0 && !bits.empty()) flush();  // Application
                if (data == 1 && depth == 0) { cur.usagePage = usagePage; cur.usage = usage; }
                depth++;
                usage = 0;
            } else if (tag == 0x0C) {  // End Collection
                depth--;
                if (depth <= 0 && !bits.empty()) { flush(); depth = 0; }
                usage = 0;
            } else if (tag == 8 || tag == 9 || tag == 0x0B) {  // Input / Output / Feature
                int idx = tag == 8 ? 0 : (tag == 9 ? 1 : 2);
                bits[reportId][idx] += reportSize * reportCount;
                usage = 0;
            }
        }
    }
    if (!bits.empty()) flush();
    if (result.empty()) result.push_back(cur);
    return result;
}

// ---- CoreFoundation property helpers -----------------------------------------------------------

long NumProp(IOHIDDeviceRef d, CFStringRef key) {
    CFTypeRef r = IOHIDDeviceGetProperty(d, key);
    long v = 0;
    if (r && CFGetTypeID(r) == CFNumberGetTypeID())
        CFNumberGetValue((CFNumberRef)r, kCFNumberLongType, &v);
    return v;
}

std::wstring StrProp(IOHIDDeviceRef d, CFStringRef key) {
    CFTypeRef r = IOHIDDeviceGetProperty(d, key);
    if (!r || CFGetTypeID(r) != CFStringGetTypeID()) return L"";
    CFStringRef s = (CFStringRef)r;
    CFIndex len = CFStringGetLength(s);
    std::vector<char> buf((size_t)len * 4 + 1, 0);
    if (!CFStringGetCString(s, buf.data(), (CFIndex)buf.size(), kCFStringEncodingUTF8)) return L"";
    return Utf8ToWide(std::string(buf.data()));
}

// USB interface number, found by walking the IORegistry parents of the HID device.
int IfaceOf(IOHIDDeviceRef d) {
    io_service_t svc = IOHIDDeviceGetService(d);
    if (svc == MACH_PORT_NULL) return -1;
    CFTypeRef p = IORegistryEntrySearchCFProperty(
        svc, kIOServicePlane, CFSTR("bInterfaceNumber"), kCFAllocatorDefault,
        kIORegistryIterateParents | kIORegistryIterateRecursively);
    int iface = -1;
    if (p) {
        if (CFGetTypeID(p) == CFNumberGetTypeID()) {
            long v = 0;
            CFNumberGetValue((CFNumberRef)p, kCFNumberLongType, &v);
            iface = (int)v;
        }
        CFRelease(p);
    }
    return iface;
}

std::wstring MakePath(USHORT vid, USHORT pid, int iface, USHORT page, USHORT usage) {
    wchar_t b[64];
    swprintf(b, 64, L"iohid:%04X:%04X:%d:%04X:%04X", vid, pid, iface, page, usage);
    return b;
}

// ---- open-device state -------------------------------------------------------------------------

struct MacDev {
    IOHIDDeviceRef dev = nullptr;
    HidColl coll;
    std::vector<uint8_t> inbuf;            // persistent buffer for the input-report callback
    std::deque<std::vector<BYTE>> queue;   // received input reports, hidapi-framed
    bool scheduled = false;
};

std::map<int, std::shared_ptr<MacDev>> g_open;
int g_nextId = 1;

// Devices from the most recent EnumHid(). The retained CFSet keeps the IOHIDDeviceRefs alive, and
// g_byPath maps a HidColl path back to the device that can service it.
IOHIDManagerRef g_mgr = nullptr;
CFSetRef g_devs = nullptr;
std::map<std::wstring, IOHIDDeviceRef> g_byPath;

void InputReportCb(void* ctx, IOReturn res, void*, IOHIDReportType, uint32_t,
                   uint8_t* report, CFIndex len) {
    if (res != kIOReturnSuccess || len <= 0) return;
    MacDev* d = (MacDev*)ctx;
    // IOKit already includes the report ID as byte 0 of a numbered report, and omits it for an
    // unnumbered one, which is exactly the hidapi Read() framing.
    d->queue.emplace_back(report, report + len);
    if (d->queue.size() > 64) d->queue.pop_front();  // bound memory if nobody reads
}

// Send `buf` (hidapi framing, buf[0] = report ID) as an output or feature report.
IOReturn SendReport(IOHIDDeviceRef dev, IOHIDReportType type, const std::vector<BYTE>& buf) {
    BYTE id = buf[0];
    const BYTE* p = buf.data();
    CFIndex n = (CFIndex)buf.size();
    if (id == 0) { p++; n--; }  // unnumbered: the ID byte is not sent
    return IOHIDDeviceSetReport(dev, type, id, p, n);
}

// Fetch a report into `out` (pre-sized, out[0] = report ID). The buffer keeps its full report
// length, like HidD_GetFeature on Windows, so drivers can index it without bounds surprises.
bool FetchReport(IOHIDDeviceRef dev, IOHIDReportType type, BYTE id, std::vector<BYTE>& out) {
    BYTE* p = out.data();
    CFIndex n = (CFIndex)out.size();
    if (id == 0) { p++; n--; }
    if (IOHIDDeviceGetReport(dev, type, id, p, &n) != kIOReturnSuccess) return false;
    out[0] = id;
    return true;
}

MacDev* Lookup(int id) {
    auto it = g_open.find(id);
    return it == g_open.end() ? nullptr : it->second.get();
}

}  // namespace

std::vector<HidColl> EnumHid() {
    std::vector<HidColl> out;

    if (g_devs) { CFRelease(g_devs); g_devs = nullptr; }
    if (g_mgr) { IOHIDManagerClose(g_mgr, kIOHIDOptionsTypeNone); CFRelease(g_mgr); g_mgr = nullptr; }
    g_byPath.clear();

    g_mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!g_mgr) return out;
    IOHIDManagerSetDeviceMatching(g_mgr, nullptr);  // match every HID device
    IOHIDManagerOpen(g_mgr, kIOHIDOptionsTypeNone);
    g_devs = IOHIDManagerCopyDevices(g_mgr);
    if (!g_devs) return out;

    CFIndex n = CFSetGetCount(g_devs);
    std::vector<const void*> raw((size_t)n, nullptr);
    CFSetGetValues(g_devs, raw.data());

    struct Pending { IOHIDDeviceRef dev; HidColl coll; };
    std::vector<Pending> primary, secondary;

    for (CFIndex k = 0; k < n; k++) {
        IOHIDDeviceRef dev = (IOHIDDeviceRef)raw[(size_t)k];
        if (!dev) continue;

        USHORT vid = (USHORT)NumProp(dev, CFSTR(kIOHIDVendorIDKey));
        USHORT pid = (USHORT)NumProp(dev, CFSTR(kIOHIDProductIDKey));
        USHORT ver = (USHORT)NumProp(dev, CFSTR(kIOHIDVersionNumberKey));
        USHORT upage = (USHORT)NumProp(dev, CFSTR(kIOHIDPrimaryUsagePageKey));
        USHORT usage = (USHORT)NumProp(dev, CFSTR(kIOHIDPrimaryUsageKey));
        std::wstring product = StrProp(dev, CFSTR(kIOHIDProductKey));
        int iface = IfaceOf(dev);

        std::vector<ReportInfo> infos;
        CFTypeRef rd = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDReportDescriptorKey));
        if (rd && CFGetTypeID(rd) == CFDataGetTypeID()) {
            CFDataRef data = (CFDataRef)rd;
            infos = ParseReportDescriptor(CFDataGetBytePtr(data), (size_t)CFDataGetLength(data));
        }

        auto build = [&](USHORT page, USHORT us, const ReportInfo* inf) {
            HidColl c;
            c.vid = vid; c.pid = pid; c.version = ver; c.iface = iface; c.product = product;
            c.caps.UsagePage = page;
            c.caps.Usage = us;
            if (inf) {
                c.caps.InputReportByteLength = (USHORT)inf->in;
                c.caps.OutputReportByteLength = (USHORT)inf->out;
                c.caps.FeatureReportByteLength = (USHORT)inf->feat;
            } else {
                // No descriptor: fall back to the reported maxima (payload only).
                c.caps.InputReportByteLength = (USHORT)NumProp(dev, CFSTR(kIOHIDMaxInputReportSizeKey));
                c.caps.OutputReportByteLength = (USHORT)NumProp(dev, CFSTR(kIOHIDMaxOutputReportSizeKey));
                c.caps.FeatureReportByteLength = (USHORT)NumProp(dev, CFSTR(kIOHIDMaxFeatureReportSizeKey));
            }
            c.path = MakePath(vid, pid, iface, page, us);
            return c;
        };

        // Match this collection-device's primary usage to a parsed collection for exact lengths.
        const ReportInfo* primInfo = nullptr;
        for (const auto& inf : infos)
            if (inf.usagePage == upage && inf.usage == usage) { primInfo = &inf; break; }
        primary.push_back({dev, build(upage, usage, primInfo)});

        // Also surface any extra application collections the descriptor carries. On a system that
        // did not split per collection, this is where the vendor collection comes from; where it
        // did split, these are deduplicated below against the other devices' primaries.
        for (const auto& inf : infos) {
            if (inf.usagePage == upage && inf.usage == usage) continue;
            if (!inf.usagePage && !inf.usage) continue;
            secondary.push_back({dev, build(inf.usagePage, inf.usage, &inf)});
        }
    }

    auto claim = [&](const Pending& p) {
        if (g_byPath.find(p.coll.path) != g_byPath.end()) return;
        g_byPath[p.coll.path] = p.dev;
        out.push_back(p.coll);
    };
    for (const auto& p : primary) claim(p);     // primaries win their own path first
    for (const auto& p : secondary) claim(p);   // then fill in any collection no primary covered
    return out;
}

// ---- HidDev ------------------------------------------------------------------------------------

bool HidDev::Open(const HidColl& c) {
    Close();
    auto it = g_byPath.find(c.path);
    if (it == g_byPath.end()) return false;
    IOHIDDeviceRef dev = it->second;
    if (IOHIDDeviceOpen(dev, kIOHIDOptionsTypeNone) != kIOReturnSuccess) return false;
    CFRetain(dev);  // keep it alive even if a later EnumHid() drops the manager's device set

    auto md = std::make_shared<MacDev>();
    md->dev = dev;
    md->coll = c;
    // The IOHIDDevice may carry several collections; size for its largest input report.
    size_t maxIn = (size_t)std::max<long>(NumProp(dev, CFSTR(kIOHIDMaxInputReportSizeKey)), 0);
    md->inbuf.assign(std::max<size_t>({(size_t)c.inLen(), maxIn, (size_t)64}), 0);
    IOHIDDeviceRegisterInputReportCallback(dev, md->inbuf.data(), (CFIndex)md->inbuf.size(),
                                           InputReportCb, md.get());
    IOHIDDeviceScheduleWithRunLoop(dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    md->scheduled = true;

    c_ = c;
    fd_ = g_nextId++;
    g_open[fd_] = md;
    return true;
}

bool HidDev::OpenReadOnly(const HidColl& c) { return Open(c); }
bool HidDev::OpenFeatureOnly(const HidColl& c) { return Open(c); }

void HidDev::Close() {
    if (fd_ < 0) return;
    if (MacDev* d = Lookup(fd_)) {
        if (d->scheduled) {
            IOHIDDeviceRegisterInputReportCallback(d->dev, d->inbuf.data(), (CFIndex)d->inbuf.size(),
                                                   nullptr, nullptr);
            IOHIDDeviceUnscheduleFromRunLoop(d->dev, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        }
        IOHIDDeviceClose(d->dev, kIOHIDOptionsTypeNone);
        CFRelease(d->dev);
        g_open.erase(fd_);
    }
    fd_ = -1;
}

bool HidDev::Write(const std::vector<BYTE>& data, int timeoutMs) {
    (void)timeoutMs;
    MacDev* d = Lookup(fd_);
    if (!d || data.empty()) return false;
    std::vector<BYTE> buf = data;
    if (c_.outLen() && buf.size() < c_.outLen()) buf.resize(c_.outLen(), 0);
    return SendReport(d->dev, kIOHIDReportTypeOutput, buf) == kIOReturnSuccess;
}

int HidDev::Read(std::vector<BYTE>& buf, int timeoutMs) {
    MacDev* d = Lookup(fd_);
    if (!d) return -1;
    ULONGLONG end = GetTickCount64() + (ULONGLONG)(timeoutMs > 0 ? timeoutMs : 0);
    // Always pump once without blocking, so a zero timeout still collects reports already pending.
    if (d->queue.empty()) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
    while (d->queue.empty()) {
        LONGLONG left = (LONGLONG)end - (LONGLONG)GetTickCount64();
        if (left <= 0) break;
        // Pump this thread's run loop so the input-report callback can fire. Returns as soon as one
        // source is handled, so a reply is picked up promptly without busy-waiting.
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, (CFTimeInterval)left / 1000.0, true);
    }
    if (d->queue.empty()) return -1;
    buf = std::move(d->queue.front());
    d->queue.pop_front();
    return (int)buf.size();
}

int HidDev::WriteAndRead(const std::vector<BYTE>& data, std::vector<BYTE>& buf, int timeoutMs,
                         bool* writeSucceeded) {
    if (writeSucceeded) *writeSucceeded = false;
    MacDev* d = Lookup(fd_);
    if (!d || data.empty() || timeoutMs <= 0) return -1;
    d->queue.clear();  // discard anything queued before this request
    if (!Write(data, timeoutMs)) return -1;
    if (writeSucceeded) *writeSucceeded = true;
    return Read(buf, timeoutMs);
}

int HidDev::SetOutputAndRead(const std::vector<BYTE>& data, std::vector<BYTE>& buf, int timeoutMs) {
    // IOHIDDeviceSetReport already uses the control pipe when there is no interrupt OUT endpoint,
    // so this is the same path as Write() followed by Read().
    MacDev* d = Lookup(fd_);
    if (!d || data.empty()) return -1;
    d->queue.clear();
    if (!Write(data, timeoutMs)) return -1;
    return Read(buf, timeoutMs);
}

void HidDev::Flush() {
    MacDev* d = Lookup(fd_);
    if (!d) return;
    // Drain any reports already delivered to the callback, then anything still pending.
    d->queue.clear();
    while (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true) == kCFRunLoopRunHandledSource) {}
    d->queue.clear();
}

bool HidDev::SetFeature(const std::vector<BYTE>& data) {
    MacDev* d = Lookup(fd_);
    if (!d || !c_.featLen() || data.empty()) return false;
    std::vector<BYTE> buf = data;
    if (buf.size() < c_.featLen()) buf.resize(c_.featLen(), 0);
    return SendReport(d->dev, kIOHIDReportTypeFeature, buf) == kIOReturnSuccess;
}

bool HidDev::GetFeature(BYTE reportId, std::vector<BYTE>& out) {
    MacDev* d = Lookup(fd_);
    if (!d || !c_.featLen()) return false;
    out.assign(c_.featLen(), 0);
    out[0] = reportId;  // hidapi framing: byte 0 is the report ID
    if (FetchReport(d->dev, kIOHIDReportTypeFeature, reportId, out)) return true;
    out.assign(c_.featLen(), 0);
    out[0] = reportId;
    return false;
}

bool HidDev::GetInputReport(BYTE reportId, std::vector<BYTE>& out) {
    MacDev* d = Lookup(fd_);
    if (!d || !c_.inLen()) return false;
    out.assign(c_.inLen(), 0);
    out[0] = reportId;
    if (FetchReport(d->dev, kIOHIDReportTypeInput, reportId, out)) return true;
    out.assign(c_.inLen(), 0);
    out[0] = reportId;
    return false;
}

bool HidDev::GetFeatureByte(BYTE reportId, BYTE& value) {
    MacDev* d = Lookup(fd_);
    if (!d || !reportId || c_.featLen() < 2) return false;
    std::vector<BYTE> buf = {reportId, 0xff};  // numbered: IOKit fills [ID, payload]
    if (!FetchReport(d->dev, kIOHIDReportTypeFeature, reportId, buf) || buf.size() < 2) return false;
    value = buf[1];
    return true;
}

// ---- helpers (same behaviour as the Windows and Linux backends) --------------------------------

std::wstring HidProduct(const HidColl& c) { return c.product; }

std::wstring Hex4(USHORT v) {
    wchar_t b[8];
    swprintf(b, 8, L"%04X", v);
    return b;
}

int Clamp100(int v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }

int MapTo100(int v, int lo, int hi) {
    if (hi <= lo) return Clamp100(v);
    return Clamp100((v - lo) * 100 / (hi - lo));
}

int Interpolate(int mv, const int* mvTable, const int* pctTable, int n) {
    if (mv >= mvTable[0]) return pctTable[0];
    for (int i = 1; i < n; i++) {
        if (mv >= mvTable[i]) {
            int span = mvTable[i - 1] - mvTable[i];
            return pctTable[i] + (pctTable[i - 1] - pctTable[i]) * (mv - mvTable[i]) / (span ? span : 1);
        }
    }
    return pctTable[n - 1];
}

static bool Contains(const std::wstring& hay, const wchar_t* needle) {
    return hay.find(needle) != std::wstring::npos;
}

DeviceKind GuessKind(const std::wstring& name) {
    std::wstring n;
    for (wchar_t ch : name) n.push_back((wchar_t)towlower((wint_t)ch));
    if (Contains(n, L"mouse") || Contains(n, L"mice") || Contains(n, L"trackball")) return DeviceKind::Mouse;
    if (Contains(n, L"keyboard") || Contains(n, L"keys")) return DeviceKind::Keyboard;
    if (Contains(n, L"controller") || Contains(n, L"gamepad") || Contains(n, L"xbox") ||
        Contains(n, L"dualsense") || Contains(n, L"dualshock") || Contains(n, L"joy-con"))
        return DeviceKind::Gamepad;
    if (Contains(n, L"head") || Contains(n, L"buds") || Contains(n, L"pods") || Contains(n, L"ear") ||
        Contains(n, L"wh-") || Contains(n, L"wf-") || Contains(n, L"audio") || Contains(n, L"speaker") ||
        Contains(n, L"arctis") || Contains(n, L"cloud") || Contains(n, L"void") || Contains(n, L"virtuoso"))
        return DeviceKind::Headset;
    return DeviceKind::Other;
}

DeviceKind KindFromCollections(const std::vector<HidColl>& all, USHORT vid, USHORT pid) {
    bool mouse = false, pad = false, kbd = false;
    for (const auto& c : all) {
        if (c.vid != vid || c.pid != pid || (c.caps.UsagePage && c.caps.UsagePage != 0x01)) continue;
        if (!c.caps.Usage) continue;
        mouse |= c.caps.Usage == 0x02;
        pad |= c.caps.Usage == 0x04 || c.caps.Usage == 0x05;
        kbd |= c.caps.Usage == 0x06;
    }
    if (mouse) return DeviceKind::Mouse;
    if (pad) return DeviceKind::Gamepad;
    if (kbd) return DeviceKind::Keyboard;
    return DeviceKind::Other;
}

#endif  // __APPLE__

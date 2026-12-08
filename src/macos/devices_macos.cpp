// macOS driver orchestration.
//
// Deliberately separate from src/devices.cpp (Windows) and src/linux/devices_linux.cpp so neither
// of those builds is touched. Phase 1 enables the same portable vendor subset the Linux port does:
// well-known vendors whose drivers talk to USB/Bluetooth HID collections and need no
// platform-specific device paths. Add more Poll* calls here (and the matching .cpp to the build)
// in later phases.
#include "../devices.h"

#include <cstdio>

#include "../drivers/drivers.h"
#include "../hid.h"

std::vector<DeviceStatus> PollAllDevices() {
    PollContext ctx;
    ctx.colls = EnumHid();

    // Phase 1: famous vendors, HID only (kept in step with src/linux/devices_linux.cpp).
    PollZebronics(ctx);      // Compx 3554:FC0A before Kysona, which also scans VID 3554
    PollGlorious(ctx);       // also G-Wolves / Hitscan (defines the shared G-Wolves model table)
    PollKysona(ctx);         // also Pulsar, ATK/VXE and other popular Chinese mice
    PollKeychron(ctx);       // Keychron mice and trackballs
    PollLogitech(ctx);       // Unifying / Bolt / Lightspeed / Bluetooth HID++
    PollRazer(ctx);
    PollSteelSeries(ctx);
    PollRoccat(ctx);         // ROCCAT Syn Max Air headset receiver
    PollCorsair(ctx);
    PollHyperX(ctx);
    PollPlayStation(ctx);    // DualShock 4 / DualSense over USB or Bluetooth HID
    PollCoolerMaster(ctx);
    PollFinalmouse(ctx);     // UltralightX / Starlight X dongles
    PollLamzu(ctx);          // LAMZU wireless mice
    PollAula(ctx);           // AULA / MCHOSE wireless keyboards
    PollNinjutso(ctx);       // Sora V2 / Ten on their 1K receivers
    PollRapoo(ctx);          // Rapoo VT gaming mice (passive status reports)
    PollMiscMice(ctx);       // Ajazz AJ179 family (also Leobog GM2 Pro on 249A), Motospeed, Xenta, Incott...
    PollSoundcore(ctx);      // Anker Soundcore over Bluetooth RFCOMM (src/macos/soundcore_macos.mm)
    return DedupeByKey(std::move(ctx.out));
}

std::wstring DumpHidCollections() {
    std::wstring out = L"VID:PID    IF  UsagePg:Usage  In  Out Feat  Product\n";
    for (const auto& c : EnumHid()) {
        wchar_t line[256];
        swprintf(line, 256, L"%04X:%04X  %2d  %04X:%04X    %3u %3u %3u   ", c.vid, c.pid, c.iface,
                 c.page(), c.usage(), c.inLen(), c.outLen(), c.featLen());
        out += line + HidProduct(c) + L"\n";
    }
    return out;
}

void ShutdownDevices() {}

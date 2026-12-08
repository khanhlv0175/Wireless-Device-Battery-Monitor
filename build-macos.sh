#!/bin/sh
# Build the macOS (Apple Silicon / Intel) port of BatteryHub.
#
# Needs only the Xcode Command Line Tools (clang++). No CMake, no third-party libraries: the HID
# access goes through IOKit and the menu-bar UI through AppKit. Produces:
#   build/macos/batteryhub            a plain binary (use --list / --dump from a terminal)
#   build/macos/BatteryHub.app        a menu-bar .app bundle (double-click or `open` it)
#
# Usage: ./build-macos.sh
set -e

ROOT=$(cd "$(dirname "$0")" && pwd)
SRC="$ROOT/src"
OUT="$ROOT/build/macos"
OBJ="$OUT/obj"
mkdir -p "$OBJ"

CXX=${CXX:-clang++}
CXXFLAGS="-std=c++17 -O2 -Wall -Wno-missing-field-initializers -I$SRC"
FRAMEWORKS="-framework IOKit -framework CoreFoundation -framework AppKit -framework Foundation \
            -framework IOBluetooth"

# Portable vendor drivers shared with the Linux port (see src/drivers/CMakeLists.txt).
DRIVERS="glorious kysona logitech razer steelseries roccat corsair hyperx playstation \
         coolermaster finalmouse zebronics keychron ninjutso rapoo lamzu aula misc_mice xenta_protocol"

OBJECTS=""

compile() {  # compile <source> <object> [extra flags]
    src="$1"; obj="$2"; shift 2
    echo "  CXX ${src#$ROOT/}"
    "$CXX" $CXXFLAGS "$@" -c "$src" -o "$obj"
    OBJECTS="$OBJECTS $obj"
}

echo "Building BatteryHub for macOS..."

for d in $DRIVERS; do
    compile "$SRC/drivers/$d.cpp" "$OBJ/drv_$d.o"
done

compile "$SRC/macos/hid_macos.cpp"     "$OBJ/hid_macos.o"
compile "$SRC/macos/devices_macos.cpp" "$OBJ/devices_macos.o"
compile "$SRC/macos/soundcore_macos.mm" "$OBJ/soundcore_macos.o" -fobjc-arc
compile "$SRC/macos/main_macos.mm"     "$OBJ/main_macos.o" -fobjc-arc

echo "  LD  batteryhub"
"$CXX" $OBJECTS $FRAMEWORKS -o "$OUT/batteryhub"

# Assemble a minimal menu-bar .app bundle (LSUIElement = agent app, no Dock icon).
APP="$OUT/BatteryHub.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS"
cp "$OUT/batteryhub" "$APP/Contents/MacOS/BatteryHub"
cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key>            <string>BatteryHub</string>
    <key>CFBundleDisplayName</key>     <string>BatteryHub</string>
    <key>CFBundleIdentifier</key>      <string>com.batteryhub.macos</string>
    <key>CFBundleVersion</key>         <string>1.0.0</string>
    <key>CFBundleShortVersionString</key> <string>1.0.0</string>
    <key>CFBundlePackageType</key>     <string>APPL</string>
    <key>CFBundleExecutable</key>      <string>BatteryHub</string>
    <key>LSUIElement</key>             <true/>
    <key>LSMinimumSystemVersion</key>  <string>11.0</string>
    <key>NSHumanReadableCopyright</key> <string>BatteryHub</string>
    <key>NSBluetoothAlwaysUsageDescription</key>
    <string>BatteryHub reads the battery level of your Bluetooth headphones.</string>
</dict>
</plist>
PLIST

echo ""
echo "Done."
echo "  CLI:  $OUT/batteryhub --list"
echo "  GUI:  open $APP"

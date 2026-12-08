#!/bin/sh
# Cross-build the plugin as a 64-bit Windows DLL from Linux/macOS with zig.
#   ./build.sh            -> MouseMonitor.dll (x86_64)
#   ./build.sh i686       -> 32-bit build for the x86 TrafficMonitor
set -e
cd "$(dirname "$0")"
ARCH="${1:-x86_64}"
[ "$ARCH" = "i686" ] && ARCH=x86
[ -d .venv ] || { python3 -m venv .venv && .venv/bin/pip install -q ziglang; }
. .venv/bin/activate
python3 -m ziglang c++ -target "$ARCH-windows-gnu" -shared -O2 -std=c++17 \
  -o MouseMonitor.dll src/MouseMonitor.cpp -Iinclude \
  -lwinhttp -lsetupapi -lhid -lgdi32 -luser32 -lgdiplus -ldwrite -lole32
echo "built MouseMonitor.dll ($ARCH)  sha=$(sha256sum MouseMonitor.dll | cut -c1-12)"

#!/bin/bash
# Build gta8ppm.sys (Windows ARM64 WDM CPPC helper / DVFS diagnostic driver)
# with clang + lld-link.  Requires WDK headers/libs (override WDK=...).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WDK="${WDK:-/mnt/c/Users/vayutwein/AppData/Local/Temp/opencode/wdk}"
INC="$WDK/arm64/c/Include/10.0.26100.0"
LIB="$WDK/arm64/c/Lib/10.0.26100.0/km/arm64"
SDK="$WDK/sdk-cpp/c/Include/10.0.26100.0"
OUT="${OUT:-$HERE/build}"

rm -rf "$OUT"
mkdir -p "$OUT"

CC="clang-15"
CXXFLAGS=(--driver-mode=cl --target=aarch64-pc-windows-msvc /nologo /c /w /GS- /Gy /Gw /O1 /Zl
  -Wno-invalid-token-paste -Wno-nonportable-include-path -D__ptr32= -fno-strict-aliasing
  /I"$HERE" /I"$OUT" /I"$INC/km/crt" /I"$INC/km" /I"$INC/shared" /I"$INC/um"
  /I"$SDK/shared" /I"$SDK/um" /I"$SDK/ucrt"
  /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE=1 /DNDEBUG /D_NO_CRT_STDIO_INLINE=1
  /DNTDDI_VERSION=0x0A00000C /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /DWINNT=1)

compile() {
  local src="$1" obj="$2"
  "$CC" "${CXXFLAGS[@]}" /Fo"$obj" "$src" > "$OUT/compile-$(basename "${obj%.obj}").log" 2>&1 || {
    rc=$?
    echo "compile $src failed ($rc)"
    cat "$OUT/compile-$(basename "${obj%.obj}").log"
    exit $rc
  }
  echo "compile $src -> ok"
}

compile "$HERE/gta8ppm.c" "$OUT/gta8ppm.obj"

lld-link-15 /nologo /machine:arm64 /driver /subsystem:native,10.0 /entry:DriverEntry \
  /nodefaultlib /dll /opt:ref /opt:icf \
  "$OUT/gta8ppm.obj" \
  /libpath:"$LIB" \
  ntoskrnl.lib hal.lib BufferOverflowFastFailK.lib ntstrsafe.lib libcntpr.lib \
  /out:"$OUT/gta8ppm.sys" > "$OUT/link.log" 2>&1 || {
    cat "$OUT/link.log"
    exit 1
}
echo "link -> ok"
ls -l "$OUT/gta8ppm.sys"

#!/bin/bash
# Build gta8himax.sys (Windows ARM64 KMDF/VHF driver) with clang + lld-link.
# Requires WDK headers/libs (override WDK=...) and WSL/Linux clang-15/lld-link-15.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FW="$HERE/../../Firmware/hx83102e_xy_inx_firmware.bin"
WDK="${WDK:-/mnt/c/Users/vayutwein/AppData/Local/Temp/opencode/wdk}"
INC="$WDK/arm64/c/Include/10.0.26100.0"
LIB="$WDK/arm64/c/Lib/10.0.26100.0/km/arm64"
WDFINC="$WDK/arm64/c/Include/wdf/kmdf/1.15"
WDFLIB="$WDK/arm64/c/Lib/wdf/kmdf/ARM64/1.15"
SDK="$WDK/sdk-cpp/c/Include/10.0.26100.0"
OUT="${OUT:-$HERE/build}"

rm -rf "$OUT"
mkdir -p "$OUT"

python3 "$HERE/gen_fw.py" "$FW" "$OUT/himax_fw.c"

CC="clang-15"
CXXFLAGS=(--driver-mode=cl --target=aarch64-pc-windows-msvc /nologo /c /w /GS- /Gy /Gw /O1 /Zl
  -Wno-invalid-token-paste -Wno-nonportable-include-path -D__ptr32= -fno-strict-aliasing
  /I"$HERE" /I"$OUT" /I"$INC/km/crt" /I"$INC/km" /I"$INC/shared" /I"$INC/um"
  /I"$WDFINC" /I"$SDK/shared" /I"$SDK/um" /I"$SDK/ucrt"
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

compile "$HERE/gta8himax.c" "$OUT/gta8himax.obj"
compile "$OUT/himax_fw.c" "$OUT/himax_fw.obj"

# /entry:FxDriverEntry is required: WdfDriverEntry.lib supplies the WDF
# entry stub that calls WdfVersionBind/WdfVersionUnbind.
lld-link-15 /nologo /machine:arm64 /driver /subsystem:native,10.0 /entry:FxDriverEntry \
  /nodefaultlib /dll /opt:ref /opt:icf \
  "$OUT/gta8himax.obj" "$OUT/himax_fw.obj" \
  /libpath:"$LIB" /libpath:"$WDFLIB" \
  ntoskrnl.lib hal.lib BufferOverflowFastFailK.lib ntstrsafe.lib vhfkm.lib libcntpr.lib \
  WdfDriverEntry.lib WdfLdr.lib \
  /out:"$OUT/gta8himax.sys" > "$OUT/link.log" 2>&1 || {
    cat "$OUT/link.log"
    exit 1
}
echo "link -> ok"
ls -l "$OUT/gta8himax.sys"

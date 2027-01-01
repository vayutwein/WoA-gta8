#!/bin/bash
# Build gta8wcn.sys (KMDF function driver) and gta8wcnflt.sys (WDM lower filter).
# Requires WDK headers/libs (override WDK=...) and WSL/Linux clang-15/lld-link-15.
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WDK="${WDK:-/mnt/c/Users/vayutwein/AppData/Local/Temp/opencode/wdk}"
INC="$WDK/arm64/c/Include/10.0.26100.0"
LIB="$WDK/arm64/c/Lib/10.0.26100.0/km/arm64"
WDFINC="$WDK/arm64/c/Include/wdf/kmdf/1.15"
WDFLIB="$WDK/arm64/c/Lib/wdf/kmdf/ARM64/1.15"
SDK="$WDK/sdk-cpp/c/Include/10.0.26100.0"
OUT="${OUT:-$HERE/build}"

rm -rf "$OUT"
mkdir -p "$OUT"

CFLAGS=(--driver-mode=cl --target=aarch64-pc-windows-msvc /nologo /c /w /GS- /Gy /Gw /O1 /Zl
  -Wno-invalid-token-paste -Wno-nonportable-include-path -D__ptr32= -fno-strict-aliasing
  /I"$HERE" /I"$INC/km/crt" /I"$INC/km" /I"$INC/shared" /I"$INC/um"
  /I"$WDFINC" /I"$SDK/shared" /I"$SDK/um" /I"$SDK/ucrt"
  /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE=1 /DNDEBUG /D_NO_CRT_STDIO_INLINE=1
  /DNTDDI_VERSION=0x0A00000C /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /DWINNT=1)

compile() {
  local src="$1" name="${1%.c}" rc
  clang-15 "${CFLAGS[@]}" /Fo"$OUT/$name.obj" "$HERE/$src" > "$OUT/compile-$name.log" 2>&1
  rc=$?
  echo "compile $src -> exit $rc"
  if [ $rc -ne 0 ]; then cat "$OUT/compile-$name.log"; exit 1; fi
}

compile gta8wcn.c
compile wpa.c
compile sdbus.c
compile files.c
compile sha256.c
compile gta8wcnflt.c

# /entry:FxDriverEntry is required for the KMDF function driver
# (WdfDriverEntry.lib supplies the WdfVersionBind stub).
lld-link-15 /nologo /machine:arm64 /driver /subsystem:native,10.0 /entry:FxDriverEntry \
  /nodefaultlib /dll /opt:ref /opt:icf \
  "$OUT/gta8wcn.obj" "$OUT/wpa.obj" "$OUT/sdbus.obj" "$OUT/files.obj" "$OUT/sha256.obj" \
  /libpath:"$LIB" /libpath:"$WDFLIB" \
  ntoskrnl.lib hal.lib BufferOverflowFastFailK.lib ntstrsafe.lib libcntpr.lib sdbus.lib \
  WdfDriverEntry.lib WdfLdr.lib \
  /out:"$OUT/gta8wcn.sys" > "$OUT/link-fdo.log" 2>&1
rc=$?
echo "link fdo -> exit $rc"
cat "$OUT/link-fdo.log"
if [ $rc -ne 0 ]; then exit $rc; fi

# The filter is plain WDM (must not be KMDF) and uses the normal DriverEntry.
lld-link-15 /nologo /machine:arm64 /driver /subsystem:native,10.0 /entry:DriverEntry \
  /nodefaultlib /dll /opt:ref /opt:icf \
  "$OUT/gta8wcnflt.obj" \
  /libpath:"$LIB" \
  ntoskrnl.lib hal.lib BufferOverflowFastFailK.lib wdmguid.lib \
  /out:"$OUT/gta8wcnflt.sys" > "$OUT/link-flt.log" 2>&1
rc=$?
echo "link flt -> exit $rc"
cat "$OUT/link-flt.log"
if [ $rc -ne 0 ]; then exit $rc; fi

ls -l "$OUT/gta8wcn.sys" "$OUT/gta8wcnflt.sys"

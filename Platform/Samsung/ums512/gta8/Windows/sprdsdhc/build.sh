#!/bin/bash
# Build sprdsdhc.sys (Windows ARM64 SDHCI-R11 eMMC Storport miniport, ACPI\SPRD7140).
# Requires WDK headers/libs (override WDK=...) and WSL/Linux clang-15/lld-link-15.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WDK="${WDK:-/mnt/c/Users/vayutwein/AppData/Local/Temp/opencode/wdk}"
INC="$WDK/arm64/c/Include/10.0.26100.0"
LIB="$WDK/arm64/c/Lib/10.0.26100.0/km/arm64"
SDK="$WDK/sdk-cpp/c/Include/10.0.26100.0"
OUT="${OUT:-$HERE/build}"

rm -rf "$OUT"
mkdir -p "$OUT"

SOURCES="${SOURCES:-sprdsdhc.c}"
OBJS=()
for src in $SOURCES; do
  name="${src%.c}"
  clang-15 --driver-mode=cl --target=aarch64-pc-windows-msvc /nologo /c /w /GS- /Gy /Gw /O1 /Zl \
    -Wno-invalid-token-paste -Wno-nonportable-include-path -D__ptr32= -fno-strict-aliasing \
    /I"$HERE" /I"$INC/km/crt" /I"$INC/km" /I"$INC/shared" /I"$INC/um" /I"$SDK/shared" /I"$SDK/um" /I"$SDK/ucrt" \
    /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE=1 /DNDEBUG /D_NO_CRT_STDIO_INLINE=1 \
    /DNTDDI_VERSION=0x0A00000C /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /DWINNT=1 \
    /Fo"$OUT/$name.obj" "$HERE/$src" > "$OUT/compile-$name.log" 2>&1 || {
    rc=$?
    echo "compile $src failed ($rc)"
    cat "$OUT/compile-$name.log"
    exit $rc
  }
  echo "compile $src -> ok"
  OBJS+=("$OUT/$name.obj")
done

lld-link-15 /nologo /machine:arm64 /driver /subsystem:native,10.0 /entry:DriverEntry \
  /nodefaultlib /dll /opt:ref /opt:icf \
  "${OBJS[@]}" \
  /libpath:"$LIB" storport.lib ntoskrnl.lib hal.lib BufferOverflowFastFailK.lib \
  /out:"$OUT/sprdsdhc.sys" > "$OUT/link.log" 2>&1 || {
    cat "$OUT/link.log"
    exit 1
  }
echo "link -> ok"
ls -l "$OUT/sprdsdhc.sys"

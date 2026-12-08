#!/usr/bin/env bash
# Compile shared Mu modules with the existing stone dependency graph only.
# Optional control-fd mode builds the donor RELEASE FD for host inspection.
# No Android packaging or phone commands are performed in either mode.
set -eo pipefail
mode="${1:-control-fd}"
case "$mode" in modules|control-fd) ;; *) echo "Usage: $0 [modules|control-fd]"; exit 2 ;; esac
task_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
# SMBIOS Type 0 must describe the binary that is actually running: refresh the
# release date and the build stamp (BIOS version string) before every build.
python3 "$task_root/tools/gen_build_info.py"
cd "$task_root/mu"
# Platforms/Xiaomi/degasPkg is a copy of ../degasPkg (README install step 2) and
# is gitignored. Refresh it so a stale copy can never be the thing that gets
# flashed; cp -a keeps mtimes, so unchanged files stay incremental.
rm -rf Platforms/Xiaomi/degasPkg
cp -a "$task_root/degasPkg" Platforms/Xiaomi/degasPkg
if [ -f /tmp/venv-mu/bin/activate ]; then
    source /tmp/venv-mu/bin/activate
elif [ -f "$task_root/../../venv-mu/bin/activate" ]; then
    source "$task_root/../../venv-mu/bin/activate"
else
    echo "Mu Python venv not found (expected /tmp/venv-mu or work/venv-mu)" >&2
    exit 1
fi
export WORKSPACE="$PWD"
export EDK_TOOLS_PATH="$PWD/Mu_Basecore/BaseTools"
export PACKAGES_PATH="$PWD/Platforms/Xiaomi:$PWD/Common/Mu:$PWD/Common/Mu_OEM_Sample:$PWD/Mu_Basecore:$PWD/Silicon/MediaTek:$PWD/Silicon/Silicium:$PWD/Silicium-ACPI:$PWD/Silicium-ACPI/Platforms/Xiaomi:$PWD/Silicium-ACPI/Silicon/MediaTek"
export PYTHON_COMMAND=python3
export CLANG_BIN=/usr/bin/
export CLANG_HOST_BIN=/usr/bin/
export CLANGPDB_AARCH64_PREFIX=aarch64-linux-gnu-
export RECONFIG=FALSE
mkdir -p "$WORKSPACE/Conf"
source "$EDK_TOOLS_PATH/BuildEnv"
mkdir -p "$task_root/evidence/build"
common_args=(-p Platforms/Xiaomi/degasPkg/degas.dsc -a AARCH64 -t CLANGPDB -n 8
    -D DEGAS_WIFI_INIT_TEST="${DEGAS_WIFI_INIT_TEST:-0}"
    -D DEGAS_ANDROID_EFI_BOOT="${DEGAS_ANDROID_EFI_BOOT:-0}"
    -D DEGAS_CPU_PARKING_EXPERIMENT="${DEGAS_CPU_PARKING_EXPERIMENT:-0}"
    -D DEGAS_DIAGNOSTIC_EBS_WATCHDOG="${DEGAS_DIAGNOSTIC_EBS_WATCHDOG:-0}"
    -D DEGAS_BOOT_CORE="${DEGAS_BOOT_CORE:-0}"
    -D DEGAS_CPU_TEST_LIMIT="${DEGAS_CPU_TEST_LIMIT:-8}"
    -D DEGAS_WINDOWS_IDENTITY_OBSERVER="${DEGAS_WINDOWS_IDENTITY_OBSERVER:-0}"
    -D DEGAS_WINDOWS_BUGCHECK_MONITOR="${DEGAS_WINDOWS_BUGCHECK_MONITOR:-0}"
    -D DEGAS_NATIVE_CONTEXT_BRIDGE="${DEGAS_NATIVE_CONTEXT_BRIDGE:-0}"
    -D DEGAS_CPU_TOPOLOGY="${DEGAS_CPU_TOPOLOGY:-0}"
    # EDK2 does not track BuildOptions changes: touch DegasVcp.c (or remove its
    # build directory) after toggling this flag.
    -D DEGAS_VCP_PROBE="${DEGAS_VCP_PROBE:-0}"
    -D DEGAS_VCP_PROBE_RESV="${DEGAS_VCP_PROBE_RESV:-0}"
    --pcd gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth=2800
    --pcd gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight=2000
    --pcd gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth=32
    --pcd gSiliciumPkgTokenSpaceGuid.PcdFrameBufferPixelsPerScanLine=2816
    -D FD_BASE=0x40200000 -D FD_SIZE=0x200000 -D FD_BLOCKS=0x200
    -D ENABLE_SECUREBOOT=0 -D DEVICE_MODEL=0 -D MEMORY_PROTECTION=TRUE -D SHIP_MODE=FALSE)
if [ "$mode" = control-fd ]; then
    log="$task_root/evidence/build/degas-first-dxe.log"
    echo "Building degas DEBUG minimal SEC/DXE checkpoint firmware"
    if build "${common_args[@]}" -b DEBUG > "$log" 2>&1; then
        tail -n 12 "$log"
    else
        tail -n 65 "$log"
        exit 1
    fi
    # Prove the artefact: EDK2 exits 0 for a no-op build too, so a missing or
    # truncated FD used to look like success and the previous FD got flashed.
    fd="$WORKSPACE/Build/degasPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd"
    [ -s "$fd" ] || { echo "no FD produced at $fd" >&2; exit 1; }
    size=$(stat -c%s "$fd")
    [ "$size" -eq 2097152 ] || { echo "FD $fd is $size bytes, expected 2097152" >&2; exit 1; }
    grep -q "OnePlus Pad (OPD2407) UEFI $(sed -n 's/^#define DEGAS_BUILD_STAMP "\(.*\)".*/\1/p' "$task_root/degasPkg/Include/DegasBuildInfo.h")" <(strings -a "$fd" "$WORKSPACE/Build/degasPkg/DEBUG_CLANGPDB/AARCH64/degasPkg/Drivers/DegasSmbiosDxe/DegasSmbiosDxe/OUTPUT/DegasSmbiosDxe.efi") \
        || { echo "FD does not carry the current build stamp; degasPkg was not rebuilt" >&2; exit 1; }
    echo "FD sha256 $(sha256sum "$fd" | cut -d" " -f1)"
    exit 0
fi
common_args+=(-b DEBUG
    --pcd gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth=1220
    --pcd gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight=2712
    --pcd gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth=32
    --pcd gSiliciumPkgTokenSpaceGuid.PcdFrameBufferPixelsPerScanLine=1248)
for module in Silicon/Silicium/SiliciumPkg/Sec/Sec.inf Silicon/Silicium/SiliciumPkg/Drivers/SimpleFbDxe/SimpleFbDxe.inf; do
    name="$(basename -- "$module" .inf)"
    log="$task_root/evidence/build/mu-$name.log"
    echo "Compiling $name (donor graph, degas display PCDs, module-only)"
    if build "${common_args[@]}" -m "$module" > "$log" 2>&1; then
        tail -n 8 "$log"
    else
        tail -n 65 "$log"
        exit 1
    fi
done

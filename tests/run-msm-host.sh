#!/bin/bash
# Run from a configured Android checkout after building the minigbm modules.
# The test uses the host libcutils and generated graphics headers, never a GPU.
set -euo pipefail
cd "$(dirname "$0")/.."
top=${ANDROID_BUILD_TOP:?Set ANDROID_BUILD_TOP to the Android source root}
runs=${MSM_HOST_RUNS:-1}
[[ $runs =~ ^[1-9][0-9]{0,3}$ ]] || { echo "MSM_HOST_RUNS must be 1..9999" >&2; exit 2; }
host=${ANDROID_HOST_OUT:-$top/out/host/linux-x86}
gen=${OUT_DIR:-$top/out}/soong/.intermediates/hardware/interfaces/graphics/common/aidl
[[ $gen = /* ]] || gen="$top/$gen"
aidl=$(find "$gen" -path '*/gen/include/aidl/android/hardware/graphics/common/Smpte2086.h' |
       sort -V | tail -1)
test -n "$aidl"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags=(-g -O1 -fno-omit-frame-pointer -fno-sanitize-recover=all -fsanitize=address,undefined
       -D_FILE_OFFSET_BITS=64 -D_GNU_SOURCE -DDRV_MSM -DSC_7280 -DQCOM_DISABLE_COMPRESSED_NV12
       -DANDROID_API_LEVEL=36 '-D__INTRODUCED_IN(x)=' -I. -I"$top/external/libdrm" -I"$top/external/libdrm/include/drm"
       -Wall -Werror -Wno-unused-parameter)
for file in drv.c drv_helpers.c drv_array_helpers.c msm.c gbm.c gbm_helpers.c; do
    "${CC_HOST:-clang}" "${flags[@]}" -I"$top/system/core/libsync/include" -c "$file" \
        -o "$tmp/${file##*/}.o"
done
# Exercise ChromiumOS's UBWC chroma fix without changing nabu's linear NV12 configuration.
"${CC_HOST:-clang}" "${flags[@]}" -UQCOM_DISABLE_COMPRESSED_NV12 \
    -Dbackend_msm=backend_msm_ubwc -c msm.c -o "$tmp/msm_ubwc.o"
# Run the actual cached allocation and CPU access paths on a host without ARM64.
"${CC_HOST:-clang}" "${flags[@]}" -DMSM_MOCK_CACHE \
    -Dbackend_msm=backend_msm_cached -c msm.c -o "$tmp/msm_cached.o"
includes=(-isystem "${aidl%/aidl/android/hardware/graphics/common/Smpte2086.h}")
for dir in system/core/{libcutils,libsystem,libsync} system/logging/liblog \
           frameworks/native/libs/{arect,nativebase,nativewindow}; do
    includes+=(-isystem "$top/$dir/include")
done
for dir in hardware/libhardware/include_all frameworks/native/libs/binder/ndk/include_{cpp,ndk,platform} \
           hardware/interfaces/graphics/mapper/stable-c/{include,implutils/include}; do
    includes+=(-isystem "$top/$dir")
done
wrap=()
for symbol in drv_create drmIoctl drmPrimeHandleToFD drmHashInsert drv_array_append \
              open64 ftruncate64 mmap64 munmap sysconf; do
    wrap+=("-Wl,--wrap=$symbol")
done
lld=$(ls -d "$top"/prebuilts/clang/host/linux-x86/clang-r*/bin/ld.lld | sort -V | tail -1)
# Clang 14's ASan runtime can crash during startup with randomized PIE placement
# on Linux. Use a fixed link address only for this temporary host executable.
"${CXX_HOST:-clang++}" "${flags[@]}" --ld-path="$lld" -no-pie -std=c++20 -fno-operator-names "${includes[@]}" \
    cros_gralloc/cros_gralloc_{driver,buffer,helpers}.cc tests/msm_host.cc "$tmp"/*.o \
    "${wrap[@]}" -pthread -ldl -l:libdrm.so.2 -L"$host/lib64" -lcutils -llog \
    -Wl,-rpath,"$host/lib64" -o "$tmp/msm_host"
for ((i = 1; i <= runs; i++)); do
    echo "MSM host run $i/$runs"
    ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 "$tmp/msm_host"
done

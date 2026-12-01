#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
capture_sdk="${HARMONYCAST_SDK:-/Applications/DevEco-Studio6.app/Contents/sdk/default/openharmony/native}"
for capture_arch in arm64 armv7; do
    capture_flags=(-march=armv8-a)
    if [ "$capture_arch" = arm64 ]; then capture_target=aarch64-linux-ohos; else capture_target=arm-linux-ohos; fi
    if [ "$capture_arch" = armv7 ]; then capture_flags=(-march=armv7-a -mfloat-abi=softfp); fi
    "$capture_sdk/llvm/bin/clang" --target="$capture_target" --sysroot="$capture_sdk/sysroot" \
        "${capture_flags[@]}" -std=c11 -O2 -Wall -Wextra -Werror -fPIE -pie \
        -DMINIZ_NO_STDIO -DMINIZ_NO_TIME -DMINIZ_NO_ZLIB_APIS -DMINIZ_NO_INFLATE_APIS \
        -Ithird_party/miniz native/capture_server_drm.c third_party/miniz/miniz.c third_party/miniz/miniz_tdef.c \
        -o "resources/capture/harmonycast_capture_drm_$capture_arch"
done
python3 - <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, "scripts")
from check_capture_api10 import validate
for arch, bits, machine in (("arm64", 64, 183), ("armv7", 32, 40)):
    path = Path("resources/capture/harmonycast_capture_drm_" + arch)
    validate(path, bits, machine, {"libc.so"}, set())
    print(f"{path.name}: {bits}-bit ELF, libc only, no multimedia or audio imports")
PY

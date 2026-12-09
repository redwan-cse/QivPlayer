#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Idempotently wires AOSP EmulatedCamera HAL (EmulatedSensor) to /dev/qiv_camera
# so live host webcam and screen-region frames feed Camera2 while preserving full
# fallback to AOSP's built-in EmulatedScene whenever USE_VIRTUAL_SCENE is set.
set -euo pipefail

AOSP_SRC="${1:-}"
if [[ -z "${AOSP_SRC}" ]]; then
    echo "Usage: $0 <aosp-src-root>" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"
HWL_DIR="${AOSP_SRC}/hardware/google/camera/devices/EmulatedCamera/hwl"
HDR_FILE="${HWL_DIR}/EmulatedSensor.h"
CPP_FILE="${HWL_DIR}/EmulatedSensor.cpp"

if [[ ! -f "${HDR_FILE}" ]] || [[ ! -f "${CPP_FILE}" ]]; then
    echo "[QivPlayer camera patch] ERROR: ${HWL_DIR} EmulatedSensor sources not found." >&2
    exit 1
fi

mkdir -p "${HWL_DIR}/qiv/abi"
cp -f "${REPO_ROOT}/common/include/qiv/abi/qiv_bus_abi.h" "${HWL_DIR}/qiv/abi/qiv_bus_abi.h"
cp -f "${REPO_ROOT}/common/include/qiv/abi/qiv_camera_abi.h" "${HWL_DIR}/qiv/abi/qiv_camera_abi.h"
cp -f "${SCRIPT_DIR}/qiv_camera_client.hpp" "${HWL_DIR}/QivCameraClient.h"
sed -i 's/\r$//' \
    "${HWL_DIR}/qiv/abi/qiv_bus_abi.h" \
    "${HWL_DIR}/qiv/abi/qiv_camera_abi.h" \
    "${HWL_DIR}/QivCameraClient.h"

python3 - "${HDR_FILE}" "${CPP_FILE}" <<'PYEOF'
import pathlib, sys

hdr_path = pathlib.Path(sys.argv[1])
cpp_path = pathlib.Path(sys.argv[2])

hdr = hdr_path.read_text(encoding="utf-8")
if "QIV_CAMERA_HAL_PATCH_V1" not in hdr:
    inc_anchor = '#include "EmulatedScene.h"'
    if inc_anchor not in hdr:
        raise SystemExit(f"Missing anchor '{inc_anchor}' in {hdr_path}")
    hdr = hdr.replace(
        inc_anchor,
        "// QIV_CAMERA_HAL_PATCH_V1\n"
        '#include "EmulatedScene.h"\n'
        '#include "QivCameraClient.h"',
        1,
    )

    mem_anchor = "  std::unique_ptr<JpegCompressor> jpeg_compressor_;"
    if mem_anchor not in hdr:
        raise SystemExit(f"Missing anchor '{mem_anchor}' in {hdr_path}")
    hdr = hdr.replace(
        mem_anchor,
        mem_anchor + "\n  qiv::camera::QivCameraClient qiv_camera_client_;",
        1,
    )
    hdr_path.write_text(hdr, encoding="utf-8")
    print(f"[QivPlayer camera patch] Patched {hdr_path}")
else:
    print(f"[QivPlayer camera patch] {hdr_path} already patched.")

cpp = cpp_path.read_text(encoding="utf-8")
if "QIV_CAMERA_HAL_PATCH_V2" not in cpp:
    if "QIV_CAMERA_HAL_PATCH_V1" in cpp:
        old_yuv = "  if (qiv_camera_client_.try_fill_yuv420("
        new_yuv = "  // QIV_CAMERA_HAL_PATCH_V2\n  if (yuv_layout.bytesPerPixel == 1 && qiv_camera_client_.try_fill_yuv420("
        if old_yuv not in cpp:
            raise SystemExit(f"Missing V1 upgrade anchor in {cpp_path}")
        cpp = cpp.replace(old_yuv, new_yuv, 1)
    else:
        replacements = [
            (
                "  jpeg_compressor_ = std::make_unique<JpegCompressor>();\n\n"
                "  auto res = run(LOG_TAG, ANDROID_PRIORITY_URGENT_DISPLAY);",
                "  jpeg_compressor_ = std::make_unique<JpegCompressor>();\n"
                "  // QIV_CAMERA_HAL_PATCH_V2\n"
                "  qiv_camera_client_.start(logical_camera_id, 1280u, 720u, 30u);\n\n"
                "  auto res = run(LOG_TAG, ANDROID_PRIORITY_URGENT_DISPLAY);",
            ),
            (
                "status_t EmulatedSensor::ShutDown() {\n"
                "  int res;\n"
                "  res = requestExitAndWait();",
                "status_t EmulatedSensor::ShutDown() {\n"
                "  int res;\n"
                "  res = requestExitAndWait();\n"
                "  qiv_camera_client_.stop();",
            ),
            (
                "void EmulatedSensor::CaptureRGB(uint8_t* img, uint32_t width, uint32_t height,\n"
                "                                uint32_t stride, RGBLayout layout,\n"
                "                                uint32_t gain, int32_t color_space,\n"
                "                                const SensorCharacteristics& chars) {\n"
                "  ATRACE_CALL();",
                "void EmulatedSensor::CaptureRGB(uint8_t* img, uint32_t width, uint32_t height,\n"
                "                                uint32_t stride, RGBLayout layout,\n"
                "                                uint32_t gain, int32_t color_space,\n"
                "                                const SensorCharacteristics& chars) {\n"
                "  ATRACE_CALL();\n"
                "  qiv::camera::RgbPixelLayout qiv_layout = qiv::camera::RgbPixelLayout::RGBA;\n"
                "  if (layout == RGB) {\n"
                "    qiv_layout = qiv::camera::RgbPixelLayout::RGB;\n"
                "  } else if (layout == ARGB) {\n"
                "    qiv_layout = qiv::camera::RgbPixelLayout::ARGB;\n"
                "  }\n"
                "  if (qiv_camera_client_.try_fill_rgb(\n"
                "          img, width, height, stride, qiv_layout, chars.is_front_facing)) {\n"
                "    return;\n"
                "  }",
            ),
            (
                "void EmulatedSensor::CaptureYUV420(YCbCrPlanes yuv_layout, uint32_t width,\n"
                "                                   uint32_t height, uint32_t gain,\n"
                "                                   float zoom_ratio, bool rotate,\n"
                "                                   int32_t color_space,\n"
                "                                   const SensorCharacteristics& chars) {\n"
                "  ATRACE_CALL();",
                "void EmulatedSensor::CaptureYUV420(YCbCrPlanes yuv_layout, uint32_t width,\n"
                "                                   uint32_t height, uint32_t gain,\n"
                "                                   float zoom_ratio, bool rotate,\n"
                "                                   int32_t color_space,\n"
                "                                   const SensorCharacteristics& chars) {\n"
                "  ATRACE_CALL();\n"
                "  if (yuv_layout.bytesPerPixel == 1 && qiv_camera_client_.try_fill_yuv420(\n"
                "          yuv_layout.img_y, yuv_layout.img_cb, yuv_layout.img_cr,\n"
                "          yuv_layout.y_stride, yuv_layout.cbcr_stride, yuv_layout.cbcr_step,\n"
                "          width, height, rotate, chars.is_front_facing)) {\n"
                "    return;\n"
                "  }",
            ),
        ]
        for old, new in replacements:
            if old not in cpp:
                raise SystemExit(f"Missing anchor in {cpp_path}:\n{old}")
            cpp = cpp.replace(old, new, 1)
    cpp_path.write_text(cpp, encoding="utf-8")
    print(f"[QivPlayer camera patch] Patched {cpp_path}")
else:
    print(f"[QivPlayer camera patch] {cpp_path} already patched.")
PYEOF

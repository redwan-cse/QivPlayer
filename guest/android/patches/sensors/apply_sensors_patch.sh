#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Idempotently upgrades AOSP AIDL Sensors HAL (com.android.hardware.sensors) with bounded
# on-demand MEMS micro-noise and QivPlayer vendor identity while preserving 0% idle CPU.
set -euo pipefail

AOSP_SRC="${1:-}"
if [[ -z "${AOSP_SRC}" ]]; then
    echo "Usage: $0 <aosp-src-root>" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"
SENSORS_DIR="${AOSP_SRC}/hardware/interfaces/sensors/aidl/default"
SENSOR_CPP="${SENSORS_DIR}/Sensor.cpp"
MODEL_SRC="${REPO_ROOT}/common/include/qiv/sensor_model.hpp"
MODEL_DST="${SENSORS_DIR}/include/sensors-impl/qiv_sensor_model.hpp"

if [[ ! -f "${SENSOR_CPP}" ]] || [[ ! -f "${MODEL_SRC}" ]]; then
    echo "[QivPlayer sensors patch] ERROR: Sensor.cpp or sensor_model.hpp not found." >&2
    exit 1
fi

cp -f "${MODEL_SRC}" "${MODEL_DST}"
sed -i 's/\r$//' "${MODEL_DST}"

python3 - "${SENSOR_CPP}" <<'PYEOF'
import pathlib, sys

cpp_path = pathlib.Path(sys.argv[1])
src = cpp_path.read_text(encoding="utf-8")

if "QIV_SENSORS_HAL_PATCH_V1" in src:
    print("[QivPlayer sensors patch] Already patched (QIV_SENSORS_HAL_PATCH_V1).")
    raise SystemExit(0)

inc_anchor = '#include "sensors-impl/Sensor.h"'
if inc_anchor not in src:
    raise SystemExit(f"Missing anchor '{inc_anchor}' in {cpp_path}")

src = src.replace(
    inc_anchor,
    "// QIV_SENSORS_HAL_PATCH_V1\n"
    + inc_anchor
    + '\n#include "sensors-impl/qiv_sensor_model.hpp"\n'
    + "#include <mutex>\n"
    + "#include <sys/random.h>\n"
    + "#include <time.h>\n"
    + "\n"
    + "namespace {\n"
    + "qiv::sensors::MemsSensorModel& qiv_mems_model() {\n"
    + "    static qiv::sensors::MemsSensorModel model([]() -> uint64_t {\n"
    + "        uint64_t seed = 0ULL;\n"
    + "        if (getrandom(&seed, sizeof(seed), GRND_NONBLOCK) == static_cast<ssize_t>(sizeof(seed)) && seed != 0ULL) {\n"
    + "            return seed;\n"
    + "        }\n"
    + "        struct timespec ts {};\n"
    + "        (void)clock_gettime(CLOCK_BOOTTIME, &ts);\n"
    + "        return (static_cast<uint64_t>(ts.tv_sec) << 32) ^ static_cast<uint64_t>(ts.tv_nsec) ^ 0xD1B54A32D192ED03ULL;\n"
    + "    }());\n"
    + "    return model;\n"
    + "}\n"
    + "std::mutex& qiv_mems_mutex() {\n"
    + "    static std::mutex mu;\n"
    + "    return mu;\n"
    + "}\n"
    + "}  // namespace",
    1,
)

src = src.replace('mSensorInfo.vendor = "Vendor String";', 'mSensorInfo.vendor = "QivPlayer";')

replacements = [
    (
        "void AccelSensor::readEventPayload(EventPayload& payload) {\n"
        "    EventPayload::Vec3 vec3 = {\n"
        "            .x = 0,\n"
        "            .y = 0,\n"
        "            .z = 9.8,\n"
        "            .status = SensorStatus::ACCURACY_HIGH,\n"
        "    };\n"
        "    payload.set<EventPayload::Tag::vec3>(vec3);\n"
        "}",
        "void AccelSensor::readEventPayload(EventPayload& payload) {\n"
        "    std::lock_guard<std::mutex> lk(qiv_mems_mutex());\n"
        "    const auto a = qiv_mems_model().sample_accel(0);\n"
        "    EventPayload::Vec3 vec3 = {\n"
        "            .x = a.x,\n"
        "            .y = a.y,\n"
        "            .z = a.z,\n"
        "            .status = SensorStatus::ACCURACY_HIGH,\n"
        "    };\n"
        "    payload.set<EventPayload::Tag::vec3>(vec3);\n"
        "}",
    ),
    (
        "void PressureSensor::readEventPayload(EventPayload& payload) {\n"
        "    payload.set<EventPayload::Tag::scalar>(1013.25f);\n"
        "}",
        "void PressureSensor::readEventPayload(EventPayload& payload) {\n"
        "    std::lock_guard<std::mutex> lk(qiv_mems_mutex());\n"
        "    payload.set<EventPayload::Tag::scalar>(qiv_mems_model().sample_pressure_hpa());\n"
        "}",
    ),
    (
        "void MagnetometerSensor::readEventPayload(EventPayload& payload) {\n"
        "    EventPayload::Vec3 vec3 = {\n"
        "            .x = 100.0,\n"
        "            .y = 0,\n"
        "            .z = 50.0,\n"
        "            .status = SensorStatus::ACCURACY_HIGH,\n"
        "    };\n"
        "    payload.set<EventPayload::Tag::vec3>(vec3);\n"
        "}",
        "void MagnetometerSensor::readEventPayload(EventPayload& payload) {\n"
        "    std::lock_guard<std::mutex> lk(qiv_mems_mutex());\n"
        "    const auto m = qiv_mems_model().sample_magnetometer();\n"
        "    EventPayload::Vec3 vec3 = {\n"
        "            .x = m.x,\n"
        "            .y = m.y,\n"
        "            .z = m.z,\n"
        "            .status = SensorStatus::ACCURACY_HIGH,\n"
        "    };\n"
        "    payload.set<EventPayload::Tag::vec3>(vec3);\n"
        "}",
    ),
    (
        "void LightSensor::readEventPayload(EventPayload& payload) {\n"
        "    payload.set<EventPayload::Tag::scalar>(80.0f);\n"
        "}",
        "void LightSensor::readEventPayload(EventPayload& payload) {\n"
        "    std::lock_guard<std::mutex> lk(qiv_mems_mutex());\n"
        "    payload.set<EventPayload::Tag::scalar>(qiv_mems_model().sample_light_lux());\n"
        "}",
    ),
    (
        "void ProximitySensor::readEventPayload(EventPayload& payload) {\n"
        "    payload.set<EventPayload::Tag::scalar>(2.5f);\n"
        "}",
        "void ProximitySensor::readEventPayload(EventPayload& payload) {\n"
        "    payload.set<EventPayload::Tag::scalar>(qiv::sensors::MemsSensorModel::kProximityFarCm);\n"
        "}",
    ),
    (
        "void GyroSensor::readEventPayload(EventPayload& payload) {\n"
        "    EventPayload::Vec3 vec3 = {\n"
        "            .x = 0,\n"
        "            .y = 0,\n"
        "            .z = 0,\n"
        "            .status = SensorStatus::ACCURACY_HIGH,\n"
        "    };\n"
        "    payload.set<EventPayload::Tag::vec3>(vec3);\n"
        "}",
        "void GyroSensor::readEventPayload(EventPayload& payload) {\n"
        "    std::lock_guard<std::mutex> lk(qiv_mems_mutex());\n"
        "    const auto g = qiv_mems_model().sample_gyro();\n"
        "    EventPayload::Vec3 vec3 = {\n"
        "            .x = g.x,\n"
        "            .y = g.y,\n"
        "            .z = g.z,\n"
        "            .status = SensorStatus::ACCURACY_HIGH,\n"
        "    };\n"
        "    payload.set<EventPayload::Tag::vec3>(vec3);\n"
        "}",
    ),
    (
        "void AmbientTempSensor::readEventPayload(EventPayload& payload) {\n"
        "    payload.set<EventPayload::Tag::scalar>(40.0f);\n"
        "}",
        "void AmbientTempSensor::readEventPayload(EventPayload& payload) {\n"
        "    std::lock_guard<std::mutex> lk(qiv_mems_mutex());\n"
        "    payload.set<EventPayload::Tag::scalar>(qiv_mems_model().sample_ambient_temp_c());\n"
        "}",
    ),
    (
        "void RelativeHumiditySensor::readEventPayload(EventPayload& payload) {\n"
        "    payload.set<EventPayload::Tag::scalar>(50.0f);\n"
        "}",
        "void RelativeHumiditySensor::readEventPayload(EventPayload& payload) {\n"
        "    std::lock_guard<std::mutex> lk(qiv_mems_mutex());\n"
        "    payload.set<EventPayload::Tag::scalar>(qiv_mems_model().sample_humidity_pct());\n"
        "}",
    ),
]

for old, new in replacements:
    if old not in src:
        raise SystemExit(f"Missing sensor anchor in {cpp_path}:\n{old}")
    src = src.replace(old, new, 1)

cpp_path.write_text(src, encoding="utf-8")
print("[QivPlayer sensors patch] Patched Sensor.cpp with on-demand MEMS micro-noise.")
PYEOF

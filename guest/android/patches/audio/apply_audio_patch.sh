#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Idempotently wires AOSP AIDL primary audio HAL (com.android.hardware.audio) to bidirectional
# /dev/qiv_audio (playback + capture) and enables AUDIO_OUTPUT_FLAG_FAST (10 ms nominal latency).
set -euo pipefail

AOSP_SRC="${1:-}"
if [[ -z "${AOSP_SRC}" ]]; then
    echo "Usage: $0 <aosp-src-root>" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
AUDIO_DIR="${AOSP_SRC}/hardware/interfaces/audio/aidl/default"
HEADER_FILE="${AUDIO_DIR}/include/core-impl/StreamPrimary.h"
CPP_FILE="${AUDIO_DIR}/primary/StreamPrimary.cpp"
CFG_FILE="${AUDIO_DIR}/Configuration.cpp"
MOD_FILE="${AUDIO_DIR}/ModulePrimary.cpp"

for f in "${HEADER_FILE}" "${CPP_FILE}" "${CFG_FILE}" "${MOD_FILE}"; do
    if [[ ! -f "${f}" ]]; then
        echo "[QivPlayer audio patch] ERROR: ${f} not found." >&2
        exit 1
    fi
done

cp -f "${SCRIPT_DIR}/qiv_audio_driver.hpp" "${AUDIO_DIR}/include/core-impl/QivAudioDriver.h"
sed -i 's/\r$//' "${AUDIO_DIR}/include/core-impl/QivAudioDriver.h"

python3 - "${HEADER_FILE}" "${CPP_FILE}" "${CFG_FILE}" "${MOD_FILE}" <<'PYEOF'
import pathlib, sys

hdr_path = pathlib.Path(sys.argv[1])
cpp_path = pathlib.Path(sys.argv[2])
cfg_path = pathlib.Path(sys.argv[3])
mod_path = pathlib.Path(sys.argv[4])

# 1. StreamPrimary.h
hdr = hdr_path.read_text(encoding="utf-8")
if "QIV_AUDIO_HAL_PATCH_V2" not in hdr:
    if "QIV_AUDIO_HAL_PATCH_V1" in hdr:
        hdr = hdr.replace("QIV_AUDIO_HAL_PATCH_V1", "QIV_AUDIO_HAL_PATCH_V2", 1)
        hdr = hdr.replace("QivAudioOutputDriver mQivAudioDriver;", "QivAudioDriver mQivAudioDriver;", 1)
    else:
        inc_anchor = '#include "DriverStubImpl.h"'
        if inc_anchor not in hdr:
            raise SystemExit(f"Missing anchor '{inc_anchor}' in {hdr_path}")
        hdr = hdr.replace(
            inc_anchor,
            "// QIV_AUDIO_HAL_PATCH_V2\n"
            "#include <atomic>\n"
            '#include "DriverStubImpl.h"\n'
            '#include "QivAudioDriver.h"',
            1,
        )
        gain_anchor = "ndk::ScopedAStatus setConnectedDevices(const ConnectedDevices& devices) override;"
        if gain_anchor not in hdr:
            raise SystemExit(f"Missing anchor '{gain_anchor}' in {hdr_path}")
        hdr = hdr.replace(
            gain_anchor,
            gain_anchor + "\n    ndk::ScopedAStatus setGain(float gain) override;",
            1,
        )
        stub_anchor = "bool isStubStream();"
        if stub_anchor not in hdr:
            raise SystemExit(f"Missing anchor '{stub_anchor}' in {hdr_path}")
        hdr = hdr.replace(
            stub_anchor,
            stub_anchor + "\n    bool isQivAudioStream();",
            1,
        )
        member_anchor = "AlsaDeviceId mCurrAlsaDeviceId = kStubDeviceId;"
        if member_anchor not in hdr:
            raise SystemExit(f"Missing anchor '{member_anchor}' in {hdr_path}")
        hdr = hdr.replace(
            member_anchor,
            member_anchor
            + "\n    bool mUseQivAudio GUARDED_BY(mLock) = false;"
            + "\n    bool mCurrUseQivAudio = false;"
            + "\n    std::atomic<float> mQivGain{1.0f};"
            + "\n    QivAudioDriver mQivAudioDriver;",
            1,
        )
    hdr_path.write_text(hdr, encoding="utf-8")

# 2. StreamPrimary.cpp (handles both clean upstream and V1 upgrade cleanly)
cpp = cpp_path.read_text(encoding="utf-8")
if "QIV_AUDIO_HAL_PATCH_V2" not in cpp:
    if "QIV_AUDIO_HAL_PATCH_V1" in cpp:
        cpp = cpp.replace("QIV_AUDIO_HAL_PATCH_V1", "QIV_AUDIO_HAL_PATCH_V2", 1)
        upgrades = [
            (
                "    if (mConfig.has_value()) {\n"
                "        mQivAudioDriver.configure(mSampleRate, mConfig->channels, mConfig->format);\n"
                "    }",
                "    if (mConfig.has_value()) {\n"
                "        const auto ioFlags = getContext().getFlags();\n"
                "        const bool isFast =\n"
                "                !mIsInput &&\n"
                "                ioFlags.getTag() == ::aidl::android::media::audio::common::AudioIoFlags::output &&\n"
                "                ::aidl::android::hardware::audio::common::isBitPositionFlagSet(\n"
                "                        ioFlags.get<::aidl::android::media::audio::common::AudioIoFlags::output>(),\n"
                "                        ::aidl::android::media::audio::common::AudioOutputFlags::FAST);\n"
                "        mQivAudioDriver.configure(mIsInput, isFast, mSampleRate, mConfig->channels, mConfig->format);\n"
                "    }",
            ),
            (
                "    if (mCurrUseQivAudio) {\n"
                "        return ::android::OK;\n"
                "    }",
                "    if (mCurrUseQivAudio) {\n"
                "        return mIsInput ? standby() : ::android::OK;\n"
                "    }",
            ),
            (
                "        const bool useQiv =\n"
                "                !mIsInput && !useStubDriver && QivAudioOutputDriver::isAvailable();",
                "        const bool useQiv =\n"
                "                !useStubDriver && QivAudioDriver::isAvailable(mIsInput);",
            ),
            (
                "    if (isInput) {\n"
                "        if (QivAudioOutputDriver::isAvailable()) {\n"
                "            return true;\n"
                "        }",
                "    if (isInput) {",
            ),
            (
                "ndk::ScopedAStatus StreamInPrimary::getHwGain(std::vector<float>* _aidl_return) {\n"
                "    if (isStubStream()) {",
                "ndk::ScopedAStatus StreamInPrimary::getHwGain(std::vector<float>* _aidl_return) {\n"
                "    if (isStubStream() || isQivAudioStream()) {",
            ),
            (
                "ndk::ScopedAStatus StreamInPrimary::setHwGain(const std::vector<float>& in_channelGains) {\n"
                "    if (isStubStream()) {",
                "ndk::ScopedAStatus StreamInPrimary::setHwGain(const std::vector<float>& in_channelGains) {\n"
                "    if (isStubStream() || isQivAudioStream()) {",
            ),
        ]
        for old, new in upgrades:
            if old not in cpp:
                raise SystemExit(f"Missing V1 upgrade anchor in {cpp_path}:\n{old}")
            cpp = cpp.replace(old, new, 1)
    else:
        top_anchor = '#include "core-impl/StreamPrimary.h"'
        if top_anchor not in cpp:
            raise SystemExit(f"Missing anchor '{top_anchor}' in {cpp_path}")
        cpp = cpp.replace(top_anchor, "// QIV_AUDIO_HAL_PATCH_V2\n" + top_anchor, 1)
        replacements = [
            (
                "StreamPrimary::StreamPrimary(StreamContext* context, const Metadata& metadata)\n"
                "    : StreamAlsa(context, metadata, 3 /*readWriteRetries*/),\n"
                "      mIsAsynchronous(!!getContext().getAsyncCallback()),\n"
                "      mStubDriver(getContext()) {\n"
                "    context->startStreamDataProcessor();\n"
                "}",
                "StreamPrimary::StreamPrimary(StreamContext* context, const Metadata& metadata)\n"
                "    : StreamAlsa(context, metadata, 3 /*readWriteRetries*/),\n"
                "      mIsAsynchronous(!!getContext().getAsyncCallback()),\n"
                "      mStubDriver(getContext()) {\n"
                "    if (mConfig.has_value()) {\n"
                "        const auto ioFlags = getContext().getFlags();\n"
                "        const bool isFast =\n"
                "                !mIsInput &&\n"
                "                ioFlags.getTag() == ::aidl::android::media::audio::common::AudioIoFlags::output &&\n"
                "                ::aidl::android::hardware::audio::common::isBitPositionFlagSet(\n"
                "                        ioFlags.get<::aidl::android::media::audio::common::AudioIoFlags::output>(),\n"
                "                        ::aidl::android::media::audio::common::AudioOutputFlags::FAST);\n"
                "        mQivAudioDriver.configure(mIsInput, isFast, mSampleRate, mConfig->channels, mConfig->format);\n"
                "    }\n"
                "    context->startStreamDataProcessor();\n"
                "}\n\n"
                "ndk::ScopedAStatus StreamPrimary::setGain(float gain) {\n"
                "    mQivGain.store(gain, std::memory_order_relaxed);\n"
                "    return StreamAlsa::setGain(gain);\n"
                "}",
            ),
            (
                "::android::status_t StreamPrimary::drain(StreamDescriptor::DrainMode mode) {\n"
                "    return isStubStreamOnWorker() ? mStubDriver.drain(mode) : StreamAlsa::drain(mode);\n"
                "}",
                "::android::status_t StreamPrimary::drain(StreamDescriptor::DrainMode mode) {\n"
                "    if (mCurrUseQivAudio) {\n"
                "        mQivAudioDriver.drain();\n"
                "        return ::android::OK;\n"
                "    }\n"
                "    return isStubStreamOnWorker() ? mStubDriver.drain(mode) : StreamAlsa::drain(mode);\n"
                "}",
            ),
            (
                "::android::status_t StreamPrimary::flush() {\n"
                "    RETURN_STATUS_IF_ERROR(isStubStreamOnWorker() ? mStubDriver.flush() : StreamAlsa::flush());\n"
                "    // TODO(b/372951987): consider if this needs to be done from 'StreamInWorkerLogic::cycle'.\n"
                "    return mIsInput ? standby() : ::android::OK;\n"
                "}",
                "::android::status_t StreamPrimary::flush() {\n"
                "    if (mCurrUseQivAudio) {\n"
                "        return mIsInput ? standby() : ::android::OK;\n"
                "    }\n"
                "    RETURN_STATUS_IF_ERROR(isStubStreamOnWorker() ? mStubDriver.flush() : StreamAlsa::flush());\n"
                "    // TODO(b/372951987): consider if this needs to be done from 'StreamInWorkerLogic::cycle'.\n"
                "    return mIsInput ? standby() : ::android::OK;\n"
                "}",
            ),
            (
                "::android::status_t StreamPrimary::pause() {\n"
                "    return isStubStreamOnWorker() ? mStubDriver.pause() : StreamAlsa::pause();\n"
                "}",
                "::android::status_t StreamPrimary::pause() {\n"
                "    if (mCurrUseQivAudio) {\n"
                "        mQivAudioDriver.stopAndClose();\n"
                "        return ::android::OK;\n"
                "    }\n"
                "    return isStubStreamOnWorker() ? mStubDriver.pause() : StreamAlsa::pause();\n"
                "}",
            ),
            (
                "::android::status_t StreamPrimary::standby() {\n"
                "    return isStubStreamOnWorker() ? mStubDriver.standby() : StreamAlsa::standby();\n"
                "}",
                "::android::status_t StreamPrimary::standby() {\n"
                "    if (mCurrUseQivAudio) {\n"
                "        mQivAudioDriver.stopAndClose();\n"
                "        return ::android::OK;\n"
                "    }\n"
                "    return isStubStreamOnWorker() ? mStubDriver.standby() : StreamAlsa::standby();\n"
                "}",
            ),
            (
                "::android::status_t StreamPrimary::start() {\n"
                "    bool isStub = true, shutdownAlsaStream = false;\n"
                "    {\n"
                "        std::lock_guard l(mLock);\n"
                "        isStub = mAlsaDeviceId == kStubDeviceId;\n"
                "        shutdownAlsaStream =\n"
                "                mCurrAlsaDeviceId != mAlsaDeviceId && mCurrAlsaDeviceId != kStubDeviceId;\n"
                "        mCurrAlsaDeviceId = mAlsaDeviceId;\n"
                "    }\n"
                "    if (shutdownAlsaStream) {\n"
                "        StreamAlsa::shutdown();  // Close currently opened ALSA devices.\n"
                "    }\n"
                "    if (isStub) {\n"
                "        return mStubDriver.start();\n"
                "    }",
                "::android::status_t StreamPrimary::start() {\n"
                "    bool isStub = true, useQiv = false, shutdownAlsaStream = false;\n"
                "    {\n"
                "        std::lock_guard l(mLock);\n"
                "        useQiv = mUseQivAudio;\n"
                "        isStub = !useQiv && (mAlsaDeviceId == kStubDeviceId);\n"
                "        shutdownAlsaStream =\n"
                "                mCurrAlsaDeviceId != mAlsaDeviceId && mCurrAlsaDeviceId != kStubDeviceId;\n"
                "        mCurrAlsaDeviceId = mAlsaDeviceId;\n"
                "        mCurrUseQivAudio = useQiv;\n"
                "    }\n"
                "    if (shutdownAlsaStream) {\n"
                "        StreamAlsa::shutdown();  // Close currently opened ALSA devices.\n"
                "    }\n"
                "    if (useQiv) {\n"
                "        if (mQivAudioDriver.start()) {\n"
                "            return ::android::OK;\n"
                "        }\n"
                "        LOG(WARNING) << __func__ << \": /dev/qiv_audio open failed; falling back to stub\";\n"
                "        mCurrUseQivAudio = false;\n"
                "        return mStubDriver.start();\n"
                "    }\n"
                "    mQivAudioDriver.stopAndClose();\n"
                "    if (isStub) {\n"
                "        return mStubDriver.start();\n"
                "    }",
            ),
            (
                "::android::status_t StreamPrimary::transfer(void* buffer, size_t frameCount,\n"
                "                                            size_t* actualFrameCount, int32_t* latencyMs) {\n"
                "    if (isStubStreamOnWorker()) {\n"
                "        return mStubDriver.transfer(buffer, frameCount, actualFrameCount, latencyMs);\n"
                "    }",
                "::android::status_t StreamPrimary::transfer(void* buffer, size_t frameCount,\n"
                "                                            size_t* actualFrameCount, int32_t* latencyMs) {\n"
                "    if (mCurrUseQivAudio) {\n"
                "        if (mQivAudioDriver.transfer(buffer, frameCount,\n"
                "                                     mQivGain.load(std::memory_order_relaxed),\n"
                "                                     actualFrameCount, latencyMs)) {\n"
                "            return ::android::OK;\n"
                "        }\n"
                "        return mStubDriver.transfer(buffer, frameCount, actualFrameCount, latencyMs);\n"
                "    }\n"
                "    if (isStubStreamOnWorker()) {\n"
                "        return mStubDriver.transfer(buffer, frameCount, actualFrameCount, latencyMs);\n"
                "    }",
            ),
            (
                "void StreamPrimary::shutdown() {\n"
                "    StreamAlsa::shutdown();\n"
                "    mStubDriver.shutdown();\n"
                "}",
                "void StreamPrimary::shutdown() {\n"
                "    mQivAudioDriver.stopAndClose();\n"
                "    StreamAlsa::shutdown();\n"
                "    mStubDriver.shutdown();\n"
                "}",
            ),
            (
                "    {\n"
                "        const bool useStubDriver = devices.empty() || useStubStream(mIsInput, devices[0]);\n"
                "        std::lock_guard l(mLock);\n"
                "        mAlsaDeviceId = useStubDriver ? kStubDeviceId : getCardAndDeviceId(devices);\n"
                "    }",
                "    {\n"
                "        const bool useStubDriver = devices.empty() || useStubStream(mIsInput, devices[0]);\n"
                "        const bool useQiv =\n"
                "                !useStubDriver && QivAudioDriver::isAvailable(mIsInput);\n"
                "        std::lock_guard l(mLock);\n"
                "        mUseQivAudio = useQiv;\n"
                "        mAlsaDeviceId = (useStubDriver || useQiv) ? kStubDeviceId : getCardAndDeviceId(devices);\n"
                "    }",
            ),
            (
                "bool StreamPrimary::isStubStream() {\n"
                "    std::lock_guard l(mLock);\n"
                "    return mAlsaDeviceId == kStubDeviceId;\n"
                "}",
                "bool StreamPrimary::isStubStream() {\n"
                "    std::lock_guard l(mLock);\n"
                "    return !mUseQivAudio && mAlsaDeviceId == kStubDeviceId;\n"
                "}\n\n"
                "bool StreamPrimary::isQivAudioStream() {\n"
                "    std::lock_guard l(mLock);\n"
                "    return mUseQivAudio;\n"
                "}",
            ),
            (
                "ndk::ScopedAStatus StreamInPrimary::getHwGain(std::vector<float>* _aidl_return) {\n"
                "    if (isStubStream()) {",
                "ndk::ScopedAStatus StreamInPrimary::getHwGain(std::vector<float>* _aidl_return) {\n"
                "    if (isStubStream() || isQivAudioStream()) {",
            ),
            (
                "ndk::ScopedAStatus StreamInPrimary::setHwGain(const std::vector<float>& in_channelGains) {\n"
                "    if (isStubStream()) {",
                "ndk::ScopedAStatus StreamInPrimary::setHwGain(const std::vector<float>& in_channelGains) {\n"
                "    if (isStubStream() || isQivAudioStream()) {",
            ),
            (
                "ndk::ScopedAStatus StreamOutPrimary::getHwVolume(std::vector<float>* _aidl_return) {\n"
                "    if (isStubStream()) {",
                "ndk::ScopedAStatus StreamOutPrimary::getHwVolume(std::vector<float>* _aidl_return) {\n"
                "    if (isStubStream() || isQivAudioStream()) {",
            ),
            (
                "ndk::ScopedAStatus StreamOutPrimary::setHwVolume(const std::vector<float>& in_channelVolumes) {\n"
                "    if (isStubStream()) {",
                "ndk::ScopedAStatus StreamOutPrimary::setHwVolume(const std::vector<float>& in_channelVolumes) {\n"
                "    if (isStubStream() || isQivAudioStream()) {",
            ),
        ]
        for old, new in replacements:
            if old not in cpp:
                raise SystemExit(f"Missing anchor in {cpp_path}:\n{old}")
            cpp = cpp.replace(old, new, 1)
    cpp_path.write_text(cpp, encoding="utf-8")

# 3. Configuration.cpp: attach AudioOutputFlags::PRIMARY | AudioOutputFlags::FAST to single primary output mixPort.
cfg = cfg_path.read_text(encoding="utf-8")
if "QIV_AUDIO_HAL_PATCH_V2" not in cfg:
    old_port = (
        '        AudioPort primaryOutMix = createPort(c.nextPortId++, "primary output",\n'
        '                                             makeBitPositionFlagMask(AudioOutputFlags::PRIMARY),\n'
        '                                             false, createPortMixExt(0, 0));'
    )
    if old_port not in cfg:
        raise SystemExit(f"Missing primaryOutMix anchor in {cfg_path}")
    new_port = (
        "        // QIV_AUDIO_HAL_PATCH_V2: single primary output with PRIMARY|FAST avoids dual writers on /dev/qiv_audio.\n"
        '        AudioPort primaryOutMix = createPort(c.nextPortId++, "primary output",\n'
        '                                             makeBitPositionFlagMask({AudioOutputFlags::PRIMARY,\n'
        '                                                                      AudioOutputFlags::FAST}),\n'
        '                                             false, createPortMixExt(0, 0));'
    )
    cfg = cfg.replace(old_port, new_port, 1)
    cfg_path.write_text(cfg, encoding="utf-8")

# 4. ModulePrimary.cpp: report kLowLatencyMs (10 ms) for FAST output mixPorts as well as MMAP.
mod = mod_path.read_text(encoding="utf-8")
if "QIV_AUDIO_HAL_PATCH_V2" not in mod:
    old_lat = "    return hasMmapFlag(portConfig.flags.value()) ? kLowLatencyMs : kStandardLatencyMs;"
    if old_lat not in mod:
        raise SystemExit(f"Missing getNominalLatencyMs anchor in {mod_path}")
    new_lat = (
        "    // QIV_AUDIO_HAL_PATCH_V2\n"
        "    const auto& fl = portConfig.flags.value();\n"
        "    const bool isFastOut =\n"
        "            fl.getTag() == ::aidl::android::media::audio::common::AudioIoFlags::output &&\n"
        "            ::aidl::android::hardware::audio::common::isBitPositionFlagSet(\n"
        "                    fl.get<::aidl::android::media::audio::common::AudioIoFlags::output>(),\n"
        "                    ::aidl::android::media::audio::common::AudioOutputFlags::FAST);\n"
        "    return (hasMmapFlag(fl) || isFastOut) ? kLowLatencyMs : kStandardLatencyMs;"
    )
    mod = mod.replace(old_lat, new_lat, 1)
    mod_path.write_text(mod, encoding="utf-8")

print("[QivPlayer audio patch] Wired bidirectional /dev/qiv_audio + PRIMARY|FAST (10 ms) into com.android.hardware.audio.")
PYEOF

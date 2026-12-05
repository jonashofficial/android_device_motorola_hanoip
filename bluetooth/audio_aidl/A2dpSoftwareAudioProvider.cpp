/*
 * Copyright (C) 2022 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "BTAudioProviderA2dpSW"

#include "A2dpSoftwareAudioProvider.h"

#include <BluetoothAudioCodecs.h>
#include <BluetoothAudioSessionReport.h>
#include <android-base/logging.h>
#include <android-base/properties.h>

#include <algorithm>

namespace aidl {
namespace android {
namespace hardware {
namespace bluetooth {
namespace audio {

// Fallback default buffer size (based on SBC double-buffer)
static constexpr uint32_t kPcmFrameSize = 4;  // 16 bits per sample / stereo
static constexpr uint32_t kPcmFrameCount = 96;
static constexpr uint32_t kRtpFrameSize = kPcmFrameSize * kPcmFrameCount;
static constexpr uint32_t kRtpFrameCount = 10;
static constexpr uint32_t kBufferSize = kRtpFrameSize * kRtpFrameCount;
static constexpr uint32_t kBufferCount = 2;
static constexpr uint32_t kDataMqSize = kBufferSize * kBufferCount;

static uint32_t computeDynamicDataMqSize(const PcmConfiguration& pcm_config) {
    if (::android::base::GetBoolProperty("persist.vendor.audio.bt_a2dp_legacy_mq", false)) {
        return kDataMqSize;
    }
    const uint32_t bytes_per_sample = static_cast<uint32_t>(pcm_config.bitsPerSample) / 8u;
    const uint32_t channels = (pcm_config.channelMode == ChannelMode::MONO) ? 1u : 2u;
    const uint32_t frame_bytes = bytes_per_sample * channels;
    if (frame_bytes == 0 || pcm_config.sampleRateHz <= 0) {
        return kDataMqSize;
    }

    const uint64_t interval_us = (pcm_config.dataIntervalUs > 0)
                                         ? static_cast<uint64_t>(pcm_config.dataIntervalUs)
                                         : 20000ULL;
    uint64_t tick_bytes =
            ((static_cast<uint64_t>(pcm_config.sampleRateHz) * interval_us + 999999ULL) /
             1000000ULL) *
            frame_bytes;
    // AAC encoder reads 1024 stereo 16-bit frames (4096 B) per tick despite reporting 23ms interval.
    if (interval_us >= 23000ULL && pcm_config.sampleRateHz == 44100 && frame_bytes == 4u) {
        tick_bytes = std::max<uint64_t>(tick_bytes, 4096ULL);
    }

    const int headroom_ms = std::clamp(
            ::android::base::GetIntProperty("persist.vendor.audio.bt_a2dp_mq_headroom_ms", 6), 2,
            25);
    const uint64_t headroom_bytes =
            ((static_cast<uint64_t>(pcm_config.sampleRateHz) * static_cast<uint64_t>(headroom_ms) +
              999ULL) /
             1000ULL) *
            frame_bytes;

    uint32_t mq_size = static_cast<uint32_t>(tick_bytes + headroom_bytes);
    mq_size = ((mq_size + 63u) / 64u) * 64u;
    return std::max(mq_size, 2048u);
}

A2dpSoftwareEncodingAudioProvider::A2dpSoftwareEncodingAudioProvider()
    : A2dpSoftwareAudioProvider() {
    session_type_ = SessionType::A2DP_SOFTWARE_ENCODING_DATAPATH;
}

A2dpSoftwareDecodingAudioProvider::A2dpSoftwareDecodingAudioProvider()
    : A2dpSoftwareAudioProvider() {
    session_type_ = SessionType::A2DP_SOFTWARE_DECODING_DATAPATH;
}

A2dpSoftwareAudioProvider::A2dpSoftwareAudioProvider()
    : BluetoothAudioProvider(), data_mq_(nullptr) {}

bool A2dpSoftwareAudioProvider::isValid(const SessionType& sessionType) {
    return (sessionType == session_type_);
}

ndk::ScopedAStatus A2dpSoftwareAudioProvider::startSession(
        const std::shared_ptr<IBluetoothAudioPort>& host_if, const AudioConfiguration& audio_config,
        const std::vector<LatencyMode>& latency_modes, DataMQDesc* _aidl_return) {
    if (audio_config.getTag() != AudioConfiguration::pcmConfig) {
        LOG(WARNING) << __func__ << " - Invalid Audio Configuration=" << audio_config.toString();
        *_aidl_return = DataMQDesc();
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    const PcmConfiguration& pcm_config = audio_config.get<AudioConfiguration::pcmConfig>();
    if (!BluetoothAudioCodecs::IsSoftwarePcmConfigurationValid(pcm_config)) {
        LOG(WARNING) << __func__ << " - Unsupported PCM Configuration=" << pcm_config.toString();
        *_aidl_return = DataMQDesc();
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    const uint32_t mq_size = (session_type_ == SessionType::A2DP_SOFTWARE_ENCODING_DATAPATH)
                                     ? computeDynamicDataMqSize(pcm_config)
                                     : kDataMqSize;
    std::unique_ptr<DataMQ> data_mq(new DataMQ(mq_size, /* EventFlag */ true));
    if (data_mq && data_mq->isValid()) {
        LOG(INFO) << __func__ << " - size of audio buffer " << mq_size << " byte(s) for rate="
                  << pcm_config.sampleRateHz << " intervalUs=" << pcm_config.dataIntervalUs;
        data_mq_ = std::move(data_mq);
    } else {
        LOG(ERROR) << __func__ << " - failed to allocate data MQ (" << mq_size << " bytes)";
        data_mq_.reset();
        *_aidl_return = DataMQDesc();
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    return BluetoothAudioProvider::startSession(host_if, audio_config, latency_modes, _aidl_return);
}

ndk::ScopedAStatus A2dpSoftwareAudioProvider::onSessionReady(DataMQDesc* _aidl_return) {
    if (data_mq_ == nullptr || !data_mq_->isValid()) {
        *_aidl_return = DataMQDesc();
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    *_aidl_return = data_mq_->dupeDesc();
    auto desc = data_mq_->dupeDesc();
    BluetoothAudioSessionReport::OnSessionStarted(session_type_, stack_iface_, &desc,
                                                  *audio_config_, latency_modes_);
    return ndk::ScopedAStatus::ok();
}

}  // namespace audio
}  // namespace bluetooth
}  // namespace hardware
}  // namespace android
}  // namespace aidl

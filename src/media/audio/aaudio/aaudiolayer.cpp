/*
 *  Copyright (C) 2004-2026 Savoir-faire Linux Inc.
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "aaudiolayer.h"
#include "logger.h"

#include <aaudio/AAudio.h>
#include <dlfcn.h>

#include <string>

namespace jami {

// Signature for functions not available on older Android versions
using SetUsageFunc = void (*)(AAudioStreamBuilder*, aaudio_usage_t);
using SetContentTypeFunc = void (*)(AAudioStreamBuilder*, aaudio_content_type_t);
using SetInputPresetFunc = void (*)(AAudioStreamBuilder*, aaudio_input_preset_t);

// Set once from JNI_OnLoad; used to create the Java AudioTrack fallback on API < 28.
static JavaVM* sJavaVM {nullptr};

AAudioLayer::AAudioLayer(const AudioPreference& pref)
    : AudioLayer(pref)
{
    setHasNativeAEC(true);
    setHasNativeNS(true);
}

void
AAudioLayer::setJavaVM(JavaVM* vm)
{
    sJavaVM = vm;
}

AAudioLayer::~AAudioLayer()
{
    {
        std::lock_guard lk(mutex_);
        isRunning_ = false;
        loopCv_.notify_all();
    }
    if (loopThread_.joinable())
        loopThread_.join();
    stopStream(AudioDeviceType::ALL);
}

static void
stopAndWait(AAudioStream* stream)
{
    if (!stream)
        return;
    aaudio_stream_state_t state = AAudioStream_getState(stream);
    if (state == AAUDIO_STREAM_STATE_STOPPED || state == AAUDIO_STREAM_STATE_CLOSED
        || state == AAUDIO_STREAM_STATE_CLOSING || state == AAUDIO_STREAM_STATE_DISCONNECTED) {
        return;
    }
    if (state != AAUDIO_STREAM_STATE_STOPPING) {
        AAudioStream_requestStop(stream);
        state = AAudioStream_getState(stream);
    }
    auto inputState = state;
    auto nextState = state;
    constexpr int64_t kStopTimeoutNs = 200'000'000;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(kStopTimeoutNs);
    while (nextState != AAUDIO_STREAM_STATE_STOPPED && nextState != AAUDIO_STREAM_STATE_CLOSED
           && nextState != AAUDIO_STREAM_STATE_DISCONNECTED) {
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   deadline - std::chrono::steady_clock::now())
                                   .count();
        if (remaining <= 0)
            break;
        if (AAudioStream_waitForStateChange(stream, inputState, &nextState, remaining) != AAUDIO_OK)
            break;
        inputState = nextState;
    }
}

void
AAudioLayer::scheduleRestartLocked(AudioDeviceType stream)
{
    constexpr int kMaxRestartAttempts = 5;
    int& attempts = restartAttempts_[stream];
    if (attempts >= kMaxRestartAttempts) {
        JAMI_ERROR("AAudio: giving up restarting stream type {} after {} attempts", (unsigned) stream, attempts);
        return;
    }
    const auto backoff = std::chrono::milliseconds(100 * (1 << std::min(attempts, 4)));
    ++attempts;
    streamsToRestart_.insert(stream);
    restartDue_[stream] = std::chrono::steady_clock::now() + backoff;
    loopCv_.notify_one();
}

void
AAudioLayer::loop()
{
    std::unique_lock lk(mutex_);
    auto resizeOnUnderrun = [&](AAudioStream* stream, std::atomic<int32_t>& prevCount, const char* label) {
        auto bufferSize = AAudioStream_getBufferSizeInFrames(stream);
        auto bufferCapacity = AAudioStream_getBufferCapacityInFrames(stream);
        auto burst = AAudioStream_getFramesPerBurst(stream);
        if (burst > 0 && bufferSize + burst <= bufferCapacity) {
            auto newSize = bufferSize + burst;
            auto res = AAudioStream_setBufferSizeInFrames(stream, newSize);
            JAMI_WARNING("{} underrun detected (count: {}), increasing buffer size to {} frames (result: {})",
                         label,
                         prevCount.load(std::memory_order_relaxed),
                         newSize,
                         res);
        }
    };
    auto nextDue = [&]() -> std::optional<std::chrono::steady_clock::time_point> {
        if (restartDue_.empty())
            return std::nullopt;
        auto earliest = restartDue_.begin()->second;
        for (const auto& [_, due] : restartDue_)
            if (due < earliest)
                earliest = due;
        return earliest;
    };
    auto hasImmediateWork = [this] {
        return not isRunning_ or playUnderrunResizePending_.load(std::memory_order_acquire)
               or ringUnderrunResizePending_.load(std::memory_order_acquire);
    };
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        bool hasDueRestart = false;
        for (const auto& [_, due] : restartDue_) {
            if (due <= now) {
                hasDueRestart = true;
                break;
            }
        }
        if (!hasImmediateWork() && !hasDueRestart) {
            auto due = nextDue();
            auto wakeAt = due;
            if (playStream_ || ringStream_) {
                const auto pollAt = now + std::chrono::milliseconds(250);
                wakeAt = (!wakeAt || pollAt < *wakeAt) ? pollAt : *wakeAt;
            }
            auto predicate = [this, &hasImmediateWork] {
                if (hasImmediateWork())
                    return true;
                const auto t = std::chrono::steady_clock::now();
                for (const auto& [_, d] : restartDue_)
                    if (d <= t)
                        return true;
                return false;
            };
            if (wakeAt)
                loopCv_.wait_until(lk, *wakeAt, predicate);
            else
                loopCv_.wait(lk, predicate);
        }
        if (!isRunning_)
            break;
        if (playUnderrunResizePending_.exchange(false, std::memory_order_acq_rel) && playStream_)
            resizeOnUnderrun(playStream_.get(), previousPlayUnderrunCount_, "Playback");
        if (ringUnderrunResizePending_.exchange(false, std::memory_order_acq_rel) && ringStream_)
            resizeOnUnderrun(ringStream_.get(), previousRingUnderrunCount_, "Ringtone");
        const auto curTime = std::chrono::steady_clock::now();
        std::vector<AudioDeviceType> dueStreams;
        for (auto it = restartDue_.begin(); it != restartDue_.end();) {
            if (it->second <= curTime) {
                dueStreams.push_back(it->first);
                streamsToRestart_.erase(it->first);
                it = restartDue_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto stream : dueStreams) {
            JAMI_WARNING("Restarting stream type {} after disconnection", (unsigned) stream);
            stopStreamLocked(stream);
            startStreamLocked(stream);
        }
    }
}

AudioFormat
getStreamFormat(AAudioStream* stream)
{
    auto sampleRate = AAudioStream_getSampleRate(stream);
    auto channelCount = AAudioStream_getChannelCount(stream);
    auto aaFormat = AAudioStream_getFormat(stream);
    return AudioFormat(sampleRate,
                       channelCount,
                       (aaFormat == AAUDIO_FORMAT_PCM_FLOAT) ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_S16);
}

AAudioLayer::AAudioStreamPtr
AAudioLayer::buildStream(AudioDeviceType type)
{
    AAudioStreamBuilder* builder;
    AAudio_createStreamBuilder(&builder);
    AAudioStreamBuilder_setDirection(builder,
                                     (type == AudioDeviceType::CAPTURE) ? AAUDIO_DIRECTION_INPUT
                                                                        : AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    //      type == AudioDeviceType::RINGTONE ? AAUDIO_SHARING_MODE_SHARED
    //                                        : AAUDIO_SHARING_MODE_EXCLUSIVE);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setPerformanceMode(builder,
                                           type == AudioDeviceType::RINGTONE ? AAUDIO_PERFORMANCE_MODE_POWER_SAVING
                                                                             : AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);

    static auto setUsage = reinterpret_cast<SetUsageFunc>(dlsym(RTLD_DEFAULT, "AAudioStreamBuilder_setUsage"));
    static auto setContentType = reinterpret_cast<SetContentTypeFunc>(
        dlsym(RTLD_DEFAULT, "AAudioStreamBuilder_setContentType"));
    static auto setInputPreset = reinterpret_cast<SetInputPresetFunc>(
        dlsym(RTLD_DEFAULT, "AAudioStreamBuilder_setInputPreset"));
    if (setUsage) {
        setUsage(builder,
                 type == AudioDeviceType::RINGTONE ? AAUDIO_USAGE_NOTIFICATION_RINGTONE
                                                   : AAUDIO_USAGE_VOICE_COMMUNICATION);
    } else {
        JAMI_WARNING("AAudioStreamBuilder_setUsage not available, stream usage will be unknown");
    }
    if (setContentType) {
        setContentType(builder,
                       type == AudioDeviceType::RINGTONE ? AAUDIO_CONTENT_TYPE_MUSIC : AAUDIO_CONTENT_TYPE_SPEECH);
    } else {
        JAMI_WARNING("AAudioStreamBuilder_setContentType not available, stream content type will be unknown");
    }
    if (type == AudioDeviceType::CAPTURE) {
        if (setInputPreset) {
            setInputPreset(builder, AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);
        } else {
            JAMI_WARNING("AAudioStreamBuilder_setInputPreset not available, input preset will be unknown");
        }
    }

    AAudioStreamBuilder_setDataCallback(builder, dataCallback, this);
    AAudioStreamBuilder_setErrorCallback(builder, errorCallback, this);

    AAudioStream* streamptr = nullptr;
    aaudio_result_t result = AAudioStreamBuilder_openStream(builder, &streamptr);
    if (result != AAUDIO_OK && type != AudioDeviceType::RINGTONE) {
        JAMI_ERROR("Error opening {} stream: {}. Retrying with shared.",
                   (type == AudioDeviceType::CAPTURE) ? "capture" : "playback",
                   AAudio_convertResultToText(result));
        AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
        result = AAudioStreamBuilder_openStream(builder, &streamptr);
    }
    AAudioStreamBuilder_delete(builder);
    if (result != AAUDIO_OK) {
        JAMI_ERROR("Error opening {} stream (shared): {}",
                   (type == AudioDeviceType::CAPTURE) ? "capture" : "playback",
                   AAudio_convertResultToText(result));
        return nullptr;
    }
    return AAudioStreamPtr(streamptr);
}

void
AAudioLayer::startStream(AudioDeviceType stream)
{
    std::lock_guard lock(mutex_);
    startStreamLocked(stream);
}

void
AAudioLayer::startStreamLocked(AudioDeviceType stream)
{
    JAMI_WARNING("Starting AAudio layer for stream type {}", (unsigned) stream);
    status_ = Status::Starting;

    // Playback
    if (stream == AudioDeviceType::PLAYBACK) {
        if (playStream_)
            return;
        playStream_ = buildStream(AudioDeviceType::PLAYBACK);
        if (!playStream_) {
            JAMI_ERROR("Failed to create playback stream");
            return;
        }
        previousPlayUnderrunCount_.store(0, std::memory_order_relaxed);
        playUnderrunResizePending_.store(false, std::memory_order_relaxed);
        playStreamPtr_.store(playStream_.get(), std::memory_order_release);
        AudioFormat format = getStreamFormat(playStream_.get());

        // Start with minimal buffer size (low latency) and let loop() increase it if underruns occur.
        AAudioStream_setBufferSizeInFrames(playStream_.get(), AAudioStream_getFramesPerBurst(playStream_.get()) * 2);
        // AAudioStream_setBufferSizeInFrames(playStream_.get(), 20 * format.sample_rate / 1000);
        auto bufferSize = AAudioStream_getBufferCapacityInFrames(playStream_.get());
        hardwareFormatAvailable(format, bufferSize);

        // Request start
        auto result = AAudioStream_requestStart(playStream_.get());
        if (result == AAUDIO_OK) {
            JAMI_WARNING("Playback stream started with format: {}, buffer size: {} frames",
                         format.toString(),
                         bufferSize);
            restartAttempts_.erase(AudioDeviceType::PLAYBACK);
            status_ = Status::Started;
            playbackChanged(true);
            loopCv_.notify_one();
        } else {
            JAMI_ERROR("Error starting playback stream: {}", AAudio_convertResultToText(result));
            playStreamPtr_.store(nullptr, std::memory_order_release);
            playStream_.reset();
            if (result == AAUDIO_ERROR_DISCONNECTED) {
                scheduleRestartLocked(AudioDeviceType::PLAYBACK);
            } else {
                return;
            }
        }
    } else if (stream == AudioDeviceType::RINGTONE) {
        if (ringStream_ || javaRingTrack_)
            return;

        // On API < 28, AAudioStreamBuilder_setUsage is unavailable so the stream
        // would default to AUDIO_STREAM_MUSIC.  Build a Java AudioTrack with
        // STREAM_RING directly so that DND / silent / vibrate rules are respected
        // and the hardware volume keys control ring volume, not media volume.
        static auto setUsageCheck = reinterpret_cast<SetUsageFunc>(dlsym(RTLD_DEFAULT, "AAudioStreamBuilder_setUsage"));
        if (!setUsageCheck) {
            if (!startJavaRingStream()) {
                JAMI_ERROR("Failed to start Java ringtone stream fallback");
            }
            return;
        }

        ringStream_ = buildStream(AudioDeviceType::RINGTONE);
        if (!ringStream_) {
            JAMI_ERROR("Error opening ringtone stream");
            return;
        }
        previousRingUnderrunCount_.store(0, std::memory_order_relaxed);
        ringUnderrunResizePending_.store(false, std::memory_order_relaxed);
        ringStreamPtr_.store(ringStream_.get(), std::memory_order_release);
        AudioFormat format = getStreamFormat(ringStream_.get());
        AAudioStream_setBufferSizeInFrames(ringStream_.get(), 20 * format.sample_rate / 1000);
        auto bufferSize = AAudioStream_getBufferCapacityInFrames(ringStream_.get());
        hardwareFormatAvailable(format, bufferSize);

        auto result = AAudioStream_requestStart(ringStream_.get());
        if (result == AAUDIO_OK) {
            JAMI_WARNING("Ringtone stream started with format: {}, buffer size: {} frames",
                         format.toString(),
                         bufferSize);
            restartAttempts_.erase(AudioDeviceType::RINGTONE);
            status_ = Status::Started;
            playbackChanged(true);
            loopCv_.notify_one();
        } else {
            JAMI_ERROR("Error starting ringtone stream: {}", AAudio_convertResultToText(result));
            ringStreamPtr_.store(nullptr, std::memory_order_release);
            ringStream_.reset();
            if (result == AAUDIO_ERROR_DISCONNECTED) {
                scheduleRestartLocked(AudioDeviceType::RINGTONE);
            } else {
                return;
            }
        }
    } else if (stream == AudioDeviceType::CAPTURE) {
        if (recStream_)
            return;
        recStream_ = buildStream(AudioDeviceType::CAPTURE);
        if (!recStream_) {
            JAMI_ERROR("Error opening capture stream");
            return;
        }
        recStreamPtr_.store(recStream_.get(), std::memory_order_release);
        auto result = AAudioStream_requestStart(recStream_.get());
        if (result == AAUDIO_OK) {
            AudioFormat format = getStreamFormat(recStream_.get());
            hardwareInputFormatAvailable(format);
            JAMI_WARNING("Capture stream started with format: {}", format.toString());
            restartAttempts_.erase(AudioDeviceType::CAPTURE);
            recordChanged(true);
        } else {
            JAMI_ERROR("Error starting capture stream: {}", AAudio_convertResultToText(result));
            recStreamPtr_.store(nullptr, std::memory_order_release);
            recStream_.reset();
            if (result == AAUDIO_ERROR_DISCONNECTED) {
                scheduleRestartLocked(AudioDeviceType::CAPTURE);
            } else {
                return;
            }
        }
    }

    if (!isRunning_) {
        isRunning_ = true;
        loopThread_ = std::thread([this] { loop(); });
    }
}

void
AAudioLayer::stopStream(AudioDeviceType stream)
{
    std::lock_guard lock(mutex_);
    if (stream == AudioDeviceType::ALL) {
        streamsToRestart_.clear();
        restartDue_.clear();
        restartAttempts_.clear();
    } else {
        streamsToRestart_.erase(stream);
        restartDue_.erase(stream);
        restartAttempts_.erase(stream);
    }
    stopStreamLocked(stream);
}

void
AAudioLayer::stopStreamLocked(AudioDeviceType stream)
{
    JAMI_WARNING("Stopping AAudio layer for stream type {}", (unsigned) stream);

    if (stream == AudioDeviceType::PLAYBACK || stream == AudioDeviceType::ALL) {
        if (playStream_) {
            playUnderrunResizePending_.store(false, std::memory_order_release);
            stopAndWait(playStream_.get());
            playStreamPtr_.store(nullptr, std::memory_order_release);
            playStream_.reset();
            playbackChanged(false);
        }
    }

    if (stream == AudioDeviceType::RINGTONE || stream == AudioDeviceType::ALL) {
        if (javaRingTrack_) {
            stopJavaRingStream();
        } else if (ringStream_) {
            ringUnderrunResizePending_.store(false, std::memory_order_release);
            stopAndWait(ringStream_.get());
            ringStreamPtr_.store(nullptr, std::memory_order_release);
            ringStream_.reset();
        }
    }

    if (stream == AudioDeviceType::CAPTURE || stream == AudioDeviceType::ALL) {
        if (recStream_) {
            stopAndWait(recStream_.get());
            recStreamPtr_.store(nullptr, std::memory_order_release);
            recStream_.reset();
            recordChanged(false);
        }
    }
    status_ = Status::Idle;
}

aaudio_data_callback_result_t
AAudioLayer::dataCallback(AAudioStream* stream, void* userData, void* audioData, int32_t numFrames)
{
    AAudioLayer* layer = static_cast<AAudioLayer*>(userData);
    if (!layer)
        return AAUDIO_CALLBACK_RESULT_STOP;

    auto direction = AAudioStream_getDirection(stream);
    auto format = getStreamFormat(stream);
    int32_t numSamples = numFrames * format.nb_channels;

    // AAudioStreamBuilder_setFormat() is a request: the granted format is whatever
    // AAudioStream_getFormat() reports, which is why getStreamFormat() above already handles
    // AAUDIO_FORMAT_PCM_I16. The copies below must use the same format, or they read and write four
    // bytes per sample from and to buffers holding two.
    const bool isFloat = format.sampleFormat == AV_SAMPLE_FMT_FLT;

    if (direction == AAUDIO_DIRECTION_OUTPUT) {
        const bool isRingStream = stream == layer->ringStreamPtr_.load(std::memory_order_acquire);

        // Defer buffer resizing and logging out of the real-time callback thread.
        // The worker polls these flags on a bounded timer to avoid notify_one() here.
        auto& prevCount = isRingStream ? layer->previousRingUnderrunCount_ : layer->previousPlayUnderrunCount_;
        auto& resizePending = isRingStream ? layer->ringUnderrunResizePending_ : layer->playUnderrunResizePending_;
        int32_t underrunCount = AAudioStream_getXRunCount(stream);
        int32_t prev = prevCount.load(std::memory_order_relaxed);
        if (underrunCount > prev && prevCount.compare_exchange_strong(prev, underrunCount, std::memory_order_acq_rel))
            resizePending.store(true, std::memory_order_release);

        auto frame = isRingStream ? layer->getToRing(format, numFrames) : layer->getToPlay(format, numFrames);
        auto emitSilence = [&] {
            if (isFloat)
                std::fill_n(static_cast<float*>(audioData), numSamples, 0.0f);
            else
                std::fill_n(static_cast<int16_t*>(audioData), numSamples, int16_t(0));
        };

        if (!isRingStream && layer->isPlaybackMuted()) {
            // Explicit call-audio mute (see AudioLayer::mutePlayback()): still drain the
            // playback queue via getToPlay() above so it doesn't build up an ever-growing
            // backlog while muted, but discard the samples and emit silence instead.
            emitSilence();
        } else if (frame && frame->pointer() && frame->pointer()->data[0]) {
            const auto* data = frame->pointer()->data[0];
            if (isFloat) {
                const auto* src = reinterpret_cast<const float*>(data);
                std::copy(src, src + numSamples, static_cast<float*>(audioData));
            } else {
                const auto* src = reinterpret_cast<const int16_t*>(data);
                std::copy(src, src + numSamples, static_cast<int16_t*>(audioData));
            }
        } else {
            //JAMI_WARNING("Playback underflow: no data available, filling with silence");
            emitSilence();
        }
    } else if (direction == AAUDIO_DIRECTION_INPUT) { // Capture
        auto out = std::make_shared<AudioFrame>(format, numFrames);
        if (out->pointer() && out->pointer()->data[0]) {
            auto* dst = out->pointer()->data[0];
            if (isFloat) {
                const auto* src = static_cast<const float*>(audioData);
                std::copy(src, src + numSamples, reinterpret_cast<float*>(dst));
            } else {
                const auto* src = static_cast<const int16_t*>(audioData);
                std::copy(src, src + numSamples, reinterpret_cast<int16_t*>(dst));
            }
            layer->putRecorded(std::move(out));
        }
    }

    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void
AAudioLayer::errorCallback(AAudioStream* stream, void* userData, aaudio_result_t error)
{
    AAudioLayer* layer = static_cast<AAudioLayer*>(userData);
    if (!layer)
        return;
    AudioDeviceType streamType;
    if (stream == layer->playStreamPtr_.load(std::memory_order_acquire))
        streamType = AudioDeviceType::PLAYBACK;
    else if (stream == layer->recStreamPtr_.load(std::memory_order_acquire))
        streamType = AudioDeviceType::CAPTURE;
    else if (stream == layer->ringStreamPtr_.load(std::memory_order_acquire))
        streamType = AudioDeviceType::RINGTONE;
    else
        return;
    JAMI_ERROR("AAudio error: {} for type {}", AAudio_convertResultToText(error), (unsigned) streamType);

    if (error == AAUDIO_ERROR_DISCONNECTED) {
        std::lock_guard lk(layer->mutex_);
        const bool stillActive = (streamType == AudioDeviceType::PLAYBACK && stream == layer->playStream_.get())
                                 || (streamType == AudioDeviceType::CAPTURE && stream == layer->recStream_.get())
                                 || (streamType == AudioDeviceType::RINGTONE && stream == layer->ringStream_.get());
        if (stillActive)
            layer->scheduleRestartLocked(streamType);
    }
}

std::vector<std::string>
AAudioLayer::getCaptureDeviceList() const
{
    return {"Default"}; // Helper to properly list devices using Android Java API or Oboe later
}

// ---------------------------------------------------------------------------
// Java AudioTrack fallback for ringtone on Android API < 28
// ---------------------------------------------------------------------------

static constexpr int JAVA_STREAM_RING = 2;         // AudioManager.STREAM_RING
static constexpr int JAVA_CHANNEL_OUT_STEREO = 12; // AudioFormat.CHANNEL_OUT_STEREO
static constexpr int JAVA_ENCODING_PCM_FLOAT = 4;  // AudioFormat.ENCODING_PCM_FLOAT (API 21+)
static constexpr int JAVA_MODE_STREAM = 1;         // AudioTrack.MODE_STREAM
static constexpr int JAVA_STATE_INITIALIZED = 1;   // AudioTrack.STATE_INITIALIZED
static constexpr int JAVA_WRITE_BLOCKING = 0;      // AudioTrack.WRITE_BLOCKING
static constexpr int JAVA_RING_SAMPLE_RATE = 48000;
static constexpr int JAVA_RING_CHANNELS = 2;
// 10 ms of stereo float at 48 kHz
static constexpr int JAVA_RING_FRAMES = 480;
static constexpr int JAVA_RING_FLOATS = JAVA_RING_FRAMES * JAVA_RING_CHANNELS;

bool
AAudioLayer::startJavaRingStream()
{
    if (!sJavaVM) {
        JAMI_ERROR("AAudioLayer: no JavaVM — cannot create Java ringtone AudioTrack");
        return false;
    }

    JNIEnv* env = nullptr;
    bool attached = false;
    jint envStatus = sJavaVM->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envStatus == JNI_EDETACHED) {
        if (sJavaVM->AttachCurrentThread(&env, nullptr) == JNI_OK)
            attached = true;
        else {
            JAMI_ERROR("AAudioLayer: failed to attach thread for ringtone stream creation");
            return false;
        }
    } else if (envStatus != JNI_OK) {
        JAMI_ERROR("AAudioLayer: cannot obtain JNIEnv for ringtone stream creation");
        return false;
    }

    jclass atClass = env->FindClass("android/media/AudioTrack");
    if (!atClass) {
        JAMI_ERROR("AAudioLayer: AudioTrack class not found");
        if (attached)
            sJavaVM->DetachCurrentThread();
        return false;
    }

    // int AudioTrack.getMinBufferSize(int sampleRateInHz, int channelConfig, int audioFormat)
    jmethodID minBufMethod = env->GetStaticMethodID(atClass, "getMinBufferSize", "(III)I");
    jint minBytes = env->CallStaticIntMethod(atClass,
                                             minBufMethod,
                                             JAVA_RING_SAMPLE_RATE,
                                             JAVA_CHANNEL_OUT_STEREO,
                                             JAVA_ENCODING_PCM_FLOAT);
    if (minBytes <= 0)
        minBytes = JAVA_RING_FLOATS * static_cast<int>(sizeof(float)) * 2;
    // Use 2× minimum so there is always headroom without introducing latency.
    jint bufBytes = minBytes * 2;

    // AudioTrack(int streamType, int sampleRate, int channelConfig,
    //            int audioFormat, int bufferSizeInBytes, int mode)
    jmethodID ctor = env->GetMethodID(atClass, "<init>", "(IIIIII)V");
    jobject track = env->NewObject(atClass,
                                   ctor,
                                   JAVA_STREAM_RING,
                                   JAVA_RING_SAMPLE_RATE,
                                   JAVA_CHANNEL_OUT_STEREO,
                                   JAVA_ENCODING_PCM_FLOAT,
                                   bufBytes,
                                   JAVA_MODE_STREAM);
    if (!track || env->ExceptionCheck()) {
        env->ExceptionClear();
        JAMI_ERROR("AAudioLayer: failed to construct Java AudioTrack for ringtone");
        env->DeleteLocalRef(atClass);
        if (attached)
            sJavaVM->DetachCurrentThread();
        return false;
    }

    // Verify the track initialised correctly.
    jmethodID getState = env->GetMethodID(atClass, "getState", "()I");
    if (env->CallIntMethod(track, getState) != JAVA_STATE_INITIALIZED) {
        JAMI_ERROR("AAudioLayer: Java AudioTrack not initialised (wrong state)");
        env->DeleteLocalRef(track);
        env->DeleteLocalRef(atClass);
        if (attached)
            sJavaVM->DetachCurrentThread();
        return false;
    }

    jmethodID playMethod = env->GetMethodID(atClass, "play", "()V");
    env->CallVoidMethod(track, playMethod);

    env->DeleteLocalRef(atClass);

    // Promote to global refs so the write thread can access them safely.
    javaRingTrack_ = env->NewGlobalRef(track);
    jfloatArray buf = env->NewFloatArray(JAVA_RING_FLOATS);
    javaRingBuffer_ = reinterpret_cast<jfloatArray>(env->NewGlobalRef(buf));
    env->DeleteLocalRef(track);
    env->DeleteLocalRef(buf);

    if (attached)
        sJavaVM->DetachCurrentThread();

    // Tell the daemon what format to expect from getToRing().
    AudioFormat format(JAVA_RING_SAMPLE_RATE, JAVA_RING_CHANNELS, AV_SAMPLE_FMT_FLT);
    hardwareFormatAvailable(format, bufBytes / static_cast<int>(sizeof(float)));

    javaRingRunning_ = true;
    javaRingThread_ = std::thread([this] { javaRingLoop(); });

    JAMI_WARNING("AAudioLayer: Java STREAM_RING AudioTrack started (API < 28 fallback)");
    status_ = Status::Started;
    playbackChanged(true);
    return true;
}

void
AAudioLayer::javaRingLoop()
{
    if (!sJavaVM)
        return;

    JNIEnv* env = nullptr;
    bool attached = false;
    jint envStatus = sJavaVM->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envStatus == JNI_EDETACHED) {
        if (sJavaVM->AttachCurrentThread(&env, nullptr) == JNI_OK)
            attached = true;
        else {
            JAMI_ERROR("AAudioLayer: ring thread failed to attach to JVM");
            return;
        }
    }

    jclass atClass = env->GetObjectClass(javaRingTrack_);
    // write(float[] audioData, int offsetInFloats, int sizeInFloats, int writeMode) → int
    jmethodID writeMethod = env->GetMethodID(atClass, "write", "([FIII)I");
    env->DeleteLocalRef(atClass);

    const AudioFormat format(JAVA_RING_SAMPLE_RATE, JAVA_RING_CHANNELS, AV_SAMPLE_FMT_FLT);

    while (javaRingRunning_) {
        auto frame = getToRing(format, JAVA_RING_FRAMES);
        if (frame && frame->pointer() && frame->pointer()->data[0]) {
            const auto* src = reinterpret_cast<const float*>(frame->pointer()->data[0]);
            env->SetFloatArrayRegion(javaRingBuffer_, 0, JAVA_RING_FLOATS, src);
            env->CallIntMethod(javaRingTrack_, writeMethod, javaRingBuffer_, 0, JAVA_RING_FLOATS, JAVA_WRITE_BLOCKING);
        } else {
            // No audio ready yet — yield briefly to avoid busy-spinning.
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    if (attached)
        sJavaVM->DetachCurrentThread();
}

void
AAudioLayer::stopJavaRingStream()
{
    javaRingRunning_ = false;
    if (javaRingThread_.joinable())
        javaRingThread_.join();

    if (!sJavaVM || !javaRingTrack_)
        return;

    JNIEnv* env = nullptr;
    bool attached = false;
    if (sJavaVM->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
        if (sJavaVM->AttachCurrentThread(&env, nullptr) == JNI_OK)
            attached = true;
    }

    if (env) {
        jclass atClass = env->GetObjectClass(javaRingTrack_);
        jmethodID stopMethod = env->GetMethodID(atClass, "stop", "()V");
        jmethodID releaseMethod = env->GetMethodID(atClass, "release", "()V");
        env->CallVoidMethod(javaRingTrack_, stopMethod);
        env->CallVoidMethod(javaRingTrack_, releaseMethod);
        env->DeleteLocalRef(atClass);

        env->DeleteGlobalRef(javaRingTrack_);
        env->DeleteGlobalRef(reinterpret_cast<jobject>(javaRingBuffer_));
    }

    javaRingTrack_ = nullptr;
    javaRingBuffer_ = nullptr;

    if (attached)
        sJavaVM->DetachCurrentThread();

    playbackChanged(false);
    JAMI_WARNING("AAudioLayer: Java STREAM_RING AudioTrack stopped");
}

std::vector<std::string>
AAudioLayer::getPlaybackDeviceList() const
{
    return {"Default"};
}

int
AAudioLayer::getAudioDeviceIndex(const std::string&, AudioDeviceType) const
{
    return 0;
}

std::string
AAudioLayer::getAudioDeviceName(int, AudioDeviceType) const
{
    return "Default";
}

void
AAudioLayer::updatePreference(AudioPreference&, int, AudioDeviceType)
{}

} // namespace jami

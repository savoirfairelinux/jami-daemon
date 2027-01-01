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
#pragma once

#include "audio/audiolayer.h"

#include <aaudio/AAudio.h>
#include <jni.h>

#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <vector>

namespace jami {

class AAudioLayer : public AudioLayer
{
public:
    AAudioLayer(const AudioPreference& pref);
    ~AAudioLayer();

    // Must be called from JNI_OnLoad to enable the Java AudioTrack fallback
    // for the ringtone stream on Android API < 28.
    static void setJavaVM(JavaVM* vm);

    void startStream(AudioDeviceType stream) override;
    void stopStream(AudioDeviceType stream = AudioDeviceType::ALL) override;

    std::vector<std::string> getCaptureDeviceList() const override;
    std::vector<std::string> getPlaybackDeviceList() const override;

    int getAudioDeviceIndex(const std::string& name, AudioDeviceType type) const override;
    std::string getAudioDeviceName(int index, AudioDeviceType type) const override;

    int getIndexCapture() const override { return 0; }
    int getIndexPlayback() const override { return 0; }
    int getIndexRingtone() const override { return 0; }

    void updatePreference(AudioPreference& pref, int index, AudioDeviceType type) override;

private:
    struct AAudioStreamDeleter
    {
        void operator()(AAudioStream* stream) const
        {
            if (stream) {
                AAudioStream_close(stream);
            }
        }
    };
    using AAudioStreamPtr = std::unique_ptr<AAudioStream, AAudioStreamDeleter>;

    AAudioStreamPtr buildStream(AudioDeviceType type);

    // AAudio specific members
    AAudioStreamPtr playStream_ {nullptr};
    AAudioStreamPtr ringStream_ {nullptr};
    AAudioStreamPtr recStream_ {nullptr};
    std::atomic<AAudioStream*> playStreamPtr_ {nullptr};
    std::atomic<AAudioStream*> ringStreamPtr_ {nullptr};
    std::atomic<AAudioStream*> recStreamPtr_ {nullptr};
    std::atomic<int32_t> previousPlayUnderrunCount_ {0};
    std::atomic<int32_t> previousRingUnderrunCount_ {0};
    std::atomic_bool playUnderrunResizePending_ {false};
    std::atomic_bool ringUnderrunResizePending_ {false};

    static aaudio_data_callback_result_t dataCallback(AAudioStream* stream,
                                                      void* userData,
                                                      void* audioData,
                                                      int32_t numFrames);

    static void errorCallback(AAudioStream* stream, void* userData, aaudio_result_t error);

    void stopPlayback();
    void stopCapture();

    void loop();
    void scheduleRestartLocked(AudioDeviceType stream);
    void startStreamLocked(AudioDeviceType stream);
    void stopStreamLocked(AudioDeviceType stream);

    std::thread loopThread_;
    std::condition_variable loopCv_;
    std::set<AudioDeviceType> streamsToRestart_;
    std::map<AudioDeviceType, int> restartAttempts_;
    std::map<AudioDeviceType, std::chrono::steady_clock::time_point> restartDue_;
    bool isRunning_ {false};

    bool startJavaRingStream();
    void stopJavaRingStream();
    void javaRingLoop();

    jobject javaRingTrack_ {nullptr};      // GlobalRef to android.media.AudioTrack
    jfloatArray javaRingBuffer_ {nullptr}; // GlobalRef, reused each write
    std::atomic<bool> javaRingRunning_ {false};
    std::thread javaRingThread_;
};

} // namespace jami

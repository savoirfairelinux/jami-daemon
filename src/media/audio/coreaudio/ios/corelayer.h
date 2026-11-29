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

#ifndef CORE_LAYER_H_
#define CORE_LAYER_H_

#include "audio/audiolayer.h"
#include <AudioToolbox/AudioToolbox.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>

#define checkErr(err) \
    if (err) { \
        JAMI_ERROR("CoreAudio Error: {}", static_cast<long>(err)); \
    }

/**
 * @file  CoreLayer.h
 * @brief Main iOS sound class. Manages the data transfers between the application and the hardware.
 */

namespace jami {

class RingBuffer;

class CoreLayer : public AudioLayer
{
public:
    CoreLayer(const AudioPreference& pref);
    ~CoreLayer();

    /**
     * Scan the sound card available on the system
     * @return std::vector<std::string> The vector containing the string description of the card
     */
    virtual std::vector<std::string> getCaptureDeviceList() const;
    virtual std::vector<std::string> getPlaybackDeviceList() const;

    virtual int getAudioDeviceIndex(const std::string& name, AudioDeviceType type) const;
    virtual std::string getAudioDeviceName(int index, AudioDeviceType type) const;

    /**
     * Get the index of the audio card for capture
     * @return int The index of the card used for capture
     */
    virtual int getIndexCapture() const { return indexIn_; }

    /**
     * Get the index of the audio card for playback
     * @return int The index of the card used for playback
     */
    virtual int getIndexPlayback() const;

    /**
     * Get the index of the audio card for ringtone (could be differnet from playback)
     * @return int The index of the card used for ringtone
     */
    virtual int getIndexRingtone() const { return indexRing_; }

    /**
     * Configure the AudioUnit
     */
    bool initAudioLayerIO(AudioDeviceType stream);
    void setupOutputBus();
    void setupInputBus();
    void bindCallbacks();

    int initAudioStreams(AudioUnit* audioUnit);

    /**
     * Start the capture stream and prepare the playback stream.
     * The playback starts accordingly to its threshold
     * CoreAudio Library API
     */

    virtual void startStream(AudioDeviceType stream);

    void destroyAudioLayer();
    void disposeAudioUnit();
    void handleRouteChange();
    void startStreamOnQueue(AudioDeviceType stream);

    /**
     * Stop the playback and capture streams.
     * Drops the pending frames and put the capture and playback handles to PREPARED state
     * CoreAudio Library API
     */
    virtual void stopStream(AudioDeviceType stream = AudioDeviceType::ALL);

private:
    NON_COPYABLE(CoreLayer);

    void initAudioFormat();

    static OSStatus outputCallback(void* inRefCon,
                                   AudioUnitRenderActionFlags* ioActionFlags,
                                   const AudioTimeStamp* inTimeStamp,
                                   UInt32 inBusNumber,
                                   UInt32 inNumberFrames,
                                   AudioBufferList* ioData);

    void write(AudioUnitRenderActionFlags* ioActionFlags,
               const AudioTimeStamp* inTimeStamp,
               UInt32 inBusNumber,
               UInt32 inNumberFrames,
               AudioBufferList* ioData);

    static OSStatus inputCallback(void* inRefCon,
                                  AudioUnitRenderActionFlags* ioActionFlags,
                                  const AudioTimeStamp* inTimeStamp,
                                  UInt32 inBusNumber,
                                  UInt32 inNumberFrames,
                                  AudioBufferList* ioData);

    void read(AudioUnitRenderActionFlags* ioActionFlags,
              const AudioTimeStamp* inTimeStamp,
              UInt32 inBusNumber,
              UInt32 inNumberFrames,
              AudioBufferList* ioData);

    virtual void updatePreference(AudioPreference& pref, int index, AudioDeviceType type);
    virtual void setCallAudioRoute(const std::string& output);
    virtual void setCallAudioSessionManaged(bool managed);
    virtual void setCallAudioSessionActive(bool active);

    std::vector<std::string> outputs() const;
    std::string selection() const;
    void clearSelection();
    bool bluetoothAllowed(const std::string& output);
    void applySelection();

    /**
     * Number of audio cards on which capture stream has been opened
     */
    int indexIn_;

    /**
     * Number of audio cards on which ringtone stream has been opened
     */
    int indexRing_;

    // The output the client chose for call audio, and the Bluetooth headsets
    // hidden from iOS to reach the earpiece; they stay listed to switch back.
    mutable std::mutex selectionMutex_;
    std::string selectedOutput_;
    std::vector<std::string> hiddenBluetooth_;

    // Confined to the audio queue: whether the system activates the session for
    // calls, whether it is active, and the stream waiting for it.
    bool sessionManaged_ {false};
    bool sessionActive_ {false};
    std::optional<AudioDeviceType> pendingStream_;

    AudioUnit ioUnit_ {nullptr};
    std::atomic_bool inputEnabled_ {false};
    const void* routeChangeObserver_ {nullptr};
    // Cleared on the audio queue when the layer is destroyed, so a route
    // change delivered late does not reach it.
    std::shared_ptr<bool> alive_ {std::make_shared<bool>(true)};

    Float64 inSampleRate_;
    UInt32 inChannelsPerFrame_;
    Float64 outSampleRate_;
    UInt32 outChannelsPerFrame_;

    std::condition_variable readyCv_ {};
    dispatch_queue_t audioConfigurationQueue;
};

} // namespace jami

#endif // CORE_LAYER_H_

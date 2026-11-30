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

#include "corelayer.h"
#include "client/jami_signal.h"
#include "jami/configurationmanager_interface.h"
#include "manager.h"
#include <AVFoundation/AVAudioSession.h>

#include <opendht/thread_pool.h>

#include <algorithm>
#include <string_view>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

namespace jami {
dispatch_queue_t audioConfigurationQueueIOS() {
    static dispatch_once_t queueCreationGuard;
    static dispatch_queue_t queue;
    dispatch_once(&queueCreationGuard, ^{
        queue = dispatch_queue_create("audioConfigurationQueueIOS", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

namespace {

// Output names. A Bluetooth headset is chosen through its input, so it is
// named by that input's UID; its output reports a different one.
constexpr std::string_view RECEIVER = "receiver";
constexpr std::string_view SPEAKER = "speaker";
constexpr std::string_view HEADPHONES = "headphones";
constexpr std::string_view BLUETOOTH_PREFIX = "bluetooth:";

enum class PortKind { Receiver, Speaker, Wired, Bluetooth, Other };

PortKind
kindOf(AVAudioSessionPort type)
{
    if ([type isEqualToString:AVAudioSessionPortBuiltInReceiver])
        return PortKind::Receiver;
    if ([type isEqualToString:AVAudioSessionPortBuiltInSpeaker])
        return PortKind::Speaker;
    if ([type isEqualToString:AVAudioSessionPortHeadphones] || [type isEqualToString:AVAudioSessionPortHeadsetMic]
        || [type isEqualToString:AVAudioSessionPortUSBAudio])
        return PortKind::Wired;
    if ([type isEqualToString:AVAudioSessionPortBluetoothHFP] || [type isEqualToString:AVAudioSessionPortBluetoothA2DP]
        || [type isEqualToString:AVAudioSessionPortBluetoothLE] || [type isEqualToString:AVAudioSessionPortCarAudio])
        return PortKind::Bluetooth;
    return PortKind::Other;
}

std::string
outputName(AVAudioSessionPortDescription* port)
{
    switch (kindOf(port.portType)) {
    case PortKind::Receiver:
        return std::string(RECEIVER);
    case PortKind::Speaker:
        return std::string(SPEAKER);
    case PortKind::Wired:
        return std::string(HEADPHONES);
    case PortKind::Bluetooth:
        return std::string(BLUETOOTH_PREFIX) + (port.UID.UTF8String ?: "");
    case PortKind::Other:
        return {};
    }
    return {};
}

// The output in use, a Bluetooth headset named by its input.
std::string
currentOutputName()
{
    AVAudioSessionRouteDescription* route = [AVAudioSession sharedInstance].currentRoute;
    AVAudioSessionPortDescription* output = route.outputs.firstObject;
    if (!output)
        return {};
    if (kindOf(output.portType) != PortKind::Bluetooth)
        return outputName(output);
    for (AVAudioSessionPortDescription* input in route.inputs)
        if (kindOf(input.portType) == PortKind::Bluetooth)
            return outputName(input);
    return {};
}

// Outputs in display order: earpiece, speaker, then headsets. The earpiece is
// left out while a wired or Bluetooth headset can take the call, as iOS then
// keeps call audio on the headset, unless the system put the call on it.
// Devices without an earpiece list it too; clients hide it there.
std::vector<std::string>
availableOutputs()
{
    AVAudioSession* session = [AVAudioSession sharedInstance];
    std::vector<std::string> headsets;
    bool wired = false;
    bool bluetooth = false;
    auto add = [&](AVAudioSessionPortDescription* port) {
        auto kind = kindOf(port.portType);
        wired = wired || kind == PortKind::Wired;
        bluetooth = bluetooth || kind == PortKind::Bluetooth;
        auto name = outputName(port);
        if (!name.empty() && std::find(headsets.begin(), headsets.end(), name) == headsets.end())
            headsets.emplace_back(std::move(name));
    };
    // A headset is chosen through its input, so Bluetooth outputs without one
    // (A2DP only) are left out. Wired headphones without a microphone take
    // the route by themselves.
    for (AVAudioSessionPortDescription* port in session.currentRoute.outputs)
        if (kindOf(port.portType) == PortKind::Wired)
            add(port);
    for (AVAudioSessionPortDescription* port in session.availableInputs) {
        auto kind = kindOf(port.portType);
        if (kind == PortKind::Wired || kind == PortKind::Bluetooth)
            add(port);
    }

    std::vector<std::string> outputs;
    AVAudioSessionPortDescription* current = session.currentRoute.outputs.firstObject;
    bool onReceiver = current && kindOf(current.portType) == PortKind::Receiver;
    if ((!wired && !bluetooth) || onReceiver)
        outputs.emplace_back(RECEIVER);
    outputs.emplace_back(SPEAKER);
    outputs.insert(outputs.end(), headsets.begin(), headsets.end());
    return outputs;
}

int
indexOf(const std::vector<std::string>& list, const std::string& name)
{
    auto it = std::find(list.begin(), list.end(), name);
    return it == list.end() ? -1 : static_cast<int>(std::distance(list.begin(), it));
}

// Routes call audio to an output of availableOutputs(). The earpiece and
// headsets are reached through the preferred input, which iOS pairs with
// the matching output.
void
applyOutput(const std::string& output)
{
    AVAudioSession* session = [AVAudioSession sharedInstance];
    NSError* error = nil;
    if (output == SPEAKER) {
        [session overrideOutputAudioPort:AVAudioSessionPortOverrideSpeaker error:&error];
        if (error)
            JAMI_ERROR("iOS CoreLayer - unable to route audio to the speaker: {}", error.localizedDescription.UTF8String);
        return;
    }
    AVAudioSessionPortDescription* input = nil;
    for (AVAudioSessionPortDescription* port in session.availableInputs) {
        auto kind = kindOf(port.portType);
        if ((output == RECEIVER && [port.portType isEqualToString:AVAudioSessionPortBuiltInMic])
            || (output == HEADPHONES && kind == PortKind::Wired)
            || (kind == PortKind::Bluetooth && output == outputName(port))) {
            input = port;
            break;
        }
    }
    [session overrideOutputAudioPort:AVAudioSessionPortOverrideNone error:&error];
    if (error)
        JAMI_ERROR("iOS CoreLayer - unable to remove the speaker override: {}", error.localizedDescription.UTF8String);
    error = nil;
    [session setPreferredInput:input error:&error];
    if (error)
        JAMI_ERROR("iOS CoreLayer - unable to route audio to {}: {}", output, error.localizedDescription.UTF8String);
}

bool
configureSession(bool callAudio)
{
    AVAudioSession* session = [AVAudioSession sharedInstance];
    auto category = callAudio ? AVAudioSessionCategoryPlayAndRecord : AVAudioSessionCategoryPlayback;
    auto mode = callAudio ? AVAudioSessionModeVoiceChat : AVAudioSessionModeMoviePlayback;
    auto options = callAudio ? AVAudioSessionCategoryOptionAllowBluetooth : AVAudioSessionCategoryOptionMixWithOthers;
    // Setting an unchanged category would drop the user's speaker override.
    auto ownOptions = AVAudioSessionCategoryOptionAllowBluetooth | AVAudioSessionCategoryOptionMixWithOthers;
    if ([session.category isEqualToString:category] && [session.mode isEqualToString:mode]
        && (session.categoryOptions & ownOptions) == options)
        return true;

    NSError* error = nil;
    if ([session setCategory:category mode:mode options:options error:&error])
        return true;
    JAMI_ERROR("iOS CoreLayer - session configuration failed: {}", error.localizedDescription.UTF8String);
    return false;
}

bool
audioSucceeded(OSStatus status, const char* operation)
{
    if (status == noErr)
        return true;
    JAMI_ERROR("iOS CoreLayer - {} failed: {}", operation, status);
    return false;
}

} // namespace

enum AVSampleFormat
getFormatFromStreamDescription(const AudioStreamBasicDescription& descr) {
    if(descr.mFormatID == kAudioFormatLinearPCM) {
        BOOL isPlanar = descr.mFormatFlags & kAudioFormatFlagIsNonInterleaved;
        if(descr.mBitsPerChannel == 16) {
            if(descr.mFormatFlags & kAudioFormatFlagIsSignedInteger) {
                return isPlanar ? AV_SAMPLE_FMT_S16P : AV_SAMPLE_FMT_S16;
            }
        }
        else if(descr.mBitsPerChannel == 32) {
            if(descr.mFormatFlags & kAudioFormatFlagIsFloat) {
                return isPlanar ? AV_SAMPLE_FMT_FLTP : AV_SAMPLE_FMT_FLT;
            }
            else if(descr.mFormatFlags & kAudioFormatFlagIsSignedInteger) {
                return isPlanar ? AV_SAMPLE_FMT_S32P : AV_SAMPLE_FMT_S32;
            }
        }
    }
    NSLog(@"Unsupported core audio format");
    return AV_SAMPLE_FMT_NONE;
}

AudioFormat
audioFormatFromDescription(const AudioStreamBasicDescription& descr) {
    return AudioFormat {static_cast<unsigned int>(descr.mSampleRate),
                        static_cast<unsigned int>(descr.mChannelsPerFrame),
                        getFormatFromStreamDescription(descr)};
}

// AudioLayer implementation.
CoreLayer::CoreLayer(const AudioPreference &pref)
    : AudioLayer(pref)
    , indexIn_(pref.getAlsaCardin())
    , indexRing_(pref.getAlsaCardRingtone())
{
     audioConfigurationQueue = dispatch_queue_create("com.savoirfairelinux.audioConfigurationQueueIOS", DISPATCH_QUEUE_SERIAL);
    std::weak_ptr<bool> alive = alive_;
    id observer = [[NSNotificationCenter defaultCenter]
        addObserverForName:AVAudioSessionRouteChangeNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification* note) {
                    auto reason = [note.userInfo[AVAudioSessionRouteChangeReasonKey] unsignedIntegerValue];
                    dispatch_async(audioConfigurationQueueIOS(), ^{
                        if (!alive.lock())
                            return;
                        // iOS routes call audio for the new set of devices; the
                        // client's choice is not applied again.
                        if (reason == AVAudioSessionRouteChangeReasonNewDeviceAvailable
                            || reason == AVAudioSessionRouteChangeReasonOldDeviceUnavailable)
                            selectedOutput_.clear();
                        // Off the audio queue, which the layer's destructor waits
                        // on while the client may be calling back into the daemon.
                        dht::ThreadPool::io().run([] { emitSignal<libjami::AudioSignal::DeviceEvent>(); });
                    });
                }];
    routeChangeObserver_ = CFBridgingRetain(observer);
}

CoreLayer::~CoreLayer()
{
    if (routeChangeObserver_) {
        [[NSNotificationCenter defaultCenter] removeObserver:(__bridge id) routeChangeObserver_];
        CFRelease(routeChangeObserver_);
    }
    dispatch_sync(audioConfigurationQueueIOS(), ^{
        alive_.reset();
        if (status_ != Status::Started)
            return;
        destroyAudioLayer();
        flushUrgent();
        flushMain();
    });
}

std::vector<std::string>
CoreLayer::getCaptureDeviceList() const
{
    std::vector<std::string> ret;
    return ret;
}

// Outputs describe input/output pairs, so there is no separate input list.
std::vector<std::string>
CoreLayer::getPlaybackDeviceList() const
{
    return availableOutputs();
}

int
CoreLayer::getAudioDeviceIndex(const std::string& name, AudioDeviceType type) const
{
    if (type != AudioDeviceType::PLAYBACK)
        return -1;
    return indexOf(availableOutputs(), name);
}

std::string
CoreLayer::getAudioDeviceName(int index, AudioDeviceType type) const
{
    auto outputs = availableOutputs();
    if (type != AudioDeviceType::PLAYBACK || index < 0 || index >= static_cast<int>(outputs.size()))
        return {};
    return outputs[index];
}

int
CoreLayer::getIndexPlayback() const
{
    auto current = currentOutputName();
    return current.empty() ? -1 : indexOf(availableOutputs(), current);
}

bool
CoreLayer::initAudioLayerIO(AudioDeviceType stream)
{
    JAMI_DEBUG("iOS CoreLayer - initializing audio session");

    AudioComponentDescription outputUnitDescription;
    outputUnitDescription.componentType             = kAudioUnitType_Output;
    outputUnitDescription.componentSubType          = kAudioUnitSubType_VoiceProcessingIO;
    outputUnitDescription.componentManufacturer     = kAudioUnitManufacturer_Apple;
    outputUnitDescription.componentFlags            = 0;
    outputUnitDescription.componentFlagsMask        = 0;

    auto comp = AudioComponentFindNext(nullptr, &outputUnitDescription);
    if (comp == nullptr) {
        JAMI_ERROR("Unable to find default output audio component.");
        return false;
    }

    if (!audioSucceeded(AudioComponentInstanceNew(comp, &ioUnit_), "AudioComponentInstanceNew"))
        return false;

    const bool setUpInput = stream == AudioDeviceType::ALL || stream == AudioDeviceType::CAPTURE;
    const bool callAudio = setUpInput || callSession_.managed();
    if (!configureSession(callAudio))
        return false;
    AVAudioSession* session = [AVAudioSession sharedInstance];
    if (!callSession_.managed()) {
        NSError* error = nil;
        if (![session setActive:true error:&error]) {
            JAMI_ERROR("iOS CoreLayer - session activation failed: {}", error.localizedDescription.UTF8String);
            return false;
        }
    }
    if (callAudio && !selectedOutput_.empty())
        applyOutput(selectedOutput_);
    if (setUpInput && !session.inputAvailable) {
        JAMI_WARNING("iOS CoreLayer - no input available for capture");
        return false;
    }
    inputEnabled_ = setUpInput;
    return setupOutputBus() && (!setUpInput || setupInputBus()) && bindCallbacks();
}

bool
CoreLayer::setupOutputBus() {
    JAMI_DEBUG("iOS CoreLayer - initializing output bus");

    AudioUnitScope outputBus = 0;
    AudioStreamBasicDescription outputASBD {};
    UInt32 size = sizeof(outputASBD);
    if (!audioSucceeded(AudioUnitGetProperty(ioUnit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                             outputBus, &outputASBD, &size), "get output format"))
        return false;

    outputASBD.mSampleRate = [AVAudioSession sharedInstance].sampleRate;
    if (outputASBD.mSampleRate <= 0 || !outputASBD.mChannelsPerFrame) {
        JAMI_WARNING("iOS CoreLayer - output format not available");
        return false;
    }
    outputASBD.mFormatID = kAudioFormatLinearPCM;
    outputASBD.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;

    outSampleRate_ = outputASBD.mSampleRate;
    outChannelsPerFrame_ = outputASBD.mChannelsPerFrame;

    if (!audioSucceeded(AudioUnitSetProperty(ioUnit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input,
                                             outputBus, &outputASBD, size), "set output format"))
        return false;

    hardwareFormatAvailable({static_cast<unsigned int>(outputASBD.mSampleRate),
                             static_cast<unsigned int>(outputASBD.mChannelsPerFrame),
                             getFormatFromStreamDescription(outputASBD)});
    return true;
}

bool
CoreLayer::setupInputBus() {
    JAMI_DEBUG("Initializing input bus");

    AudioUnitScope inputBus = 1;
    UInt32 flag = 1;
    if (!audioSucceeded(AudioUnitSetProperty(ioUnit_, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input,
                                             inputBus, &flag, sizeof(flag)), "enable input"))
        return false;

    AudioStreamBasicDescription inputASBD {};
    UInt32 size = sizeof(inputASBD);
    if (!audioSucceeded(AudioUnitGetProperty(ioUnit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output,
                                             inputBus, &inputASBD, &size), "get input format"))
        return false;
    inputASBD.mSampleRate = [AVAudioSession sharedInstance].sampleRate;
    if (inputASBD.mSampleRate <= 0 || !inputASBD.mChannelsPerFrame) {
        JAMI_WARNING("iOS CoreLayer - input format not available");
        return false;
    }
    if (!audioSucceeded(AudioUnitSetProperty(ioUnit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output,
                                             inputBus, &inputASBD, size), "set input format"))
        return false;
    audioInputFormat_ = {static_cast<unsigned int>(inputASBD.mSampleRate),
                         static_cast<unsigned int>(inputASBD.mChannelsPerFrame),
                         getFormatFromStreamDescription(inputASBD)};
    hardwareInputFormatAvailable(audioInputFormat_);

    // Keep some values to not ask them every time the read callback is fired up
    inSampleRate_ = inputASBD.mSampleRate;
    inChannelsPerFrame_ = inputASBD.mChannelsPerFrame;

    flag = 0;
    return audioSucceeded(AudioUnitSetProperty(ioUnit_, kAudioUnitProperty_ShouldAllocateBuffer, kAudioUnitScope_Output,
                                               inputBus, &flag, sizeof(flag)), "configure input buffer");
}

bool
CoreLayer::bindCallbacks() {
    AURenderCallbackStruct callback;
    AudioUnitScope outputBus = 0;
    AudioUnitScope inputBus = 1;

    // Output callback setup
    callback.inputProc = outputCallback;
    callback.inputProcRefCon = this;

    if (!audioSucceeded(AudioUnitSetProperty(ioUnit_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Global,
                                             outputBus, &callback, sizeof(callback)), "bind output callback"))
        return false;
    if (!inputEnabled_)
        return true;

    // Input callback setup
    AURenderCallbackStruct inputCall;
    inputCall.inputProc = inputCallback;
    inputCall.inputProcRefCon = this;

    return audioSucceeded(AudioUnitSetProperty(ioUnit_, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global,
                                               inputBus, &inputCall, sizeof(inputCall)), "bind input callback");
}

void
CoreLayer::startStream(AudioDeviceType stream)
{
    dispatch_async(audioConfigurationQueueIOS(), ^{
        auto action = callSession_.request(stream, true);
        if (callSession_.managed()) {
            applyCallAction(action);
            return;
        }
        bool needsInput = stream == AudioDeviceType::CAPTURE || stream == AudioDeviceType::ALL;
        if (status_ != Status::Started || (needsInput && !inputEnabled_))
            startAudioUnit(stream);
    });
}

void
CoreLayer::setCallAudioSessionManaged(bool managed)
{
    // The CallKit delegate fulfills its action as soon as preparation returns.
    dispatch_sync(audioConfigurationQueueIOS(), ^{
        if (callSession_.managed() == managed)
            return;
        if (status_ == Status::Started)
            destroyAudioLayer();
        callSession_.setManaged(managed);
        if (managed)
            configureSession(true);
        else
            selectedOutput_.clear();
    });
}

void
CoreLayer::setCallAudioSessionActive(bool active)
{
    dispatch_async(audioConfigurationQueueIOS(), ^{
        if (!callSession_.managed() || callSession_.active() == active)
            return;
        if (active) {
            flushUrgent();
            flushMain();
        }
        applyCallAction(callSession_.setActive(active));
    });
}

void
CoreLayer::applyCallAction(CallAudioSession::Action action)
{
    using Action = CallAudioSession::Action;
    switch (action) {
    case Action::None:
        return;
    case Action::Stop:
        if (status_ == Status::Started)
            destroyAudioLayer();
        return;
    case Action::Playback:
    case Action::Duplex:
        startAudioUnit(action == Action::Duplex ? AudioDeviceType::ALL : AudioDeviceType::PLAYBACK);
        return;
    }
}

void
CoreLayer::startAudioUnit(AudioDeviceType stream)
{
    if (status_ == Status::Started)
        destroyAudioLayer();
    status_ = Status::Starting;
    if (initAudioLayerIO(stream)
        && audioSucceeded(AudioUnitInitialize(ioUnit_), "AudioUnitInitialize")
        && audioSucceeded(AudioOutputUnitStart(ioUnit_), "AudioOutputUnitStart")) {
        status_ = Status::Started;
        startedCv_.notify_all();
        return;
    }

    destroyAudioLayer();
    if (!callSession_.active())
        return;
    auto retry = callSession_.startFailed();
    if (!retry) {
        JAMI_ERROR("iOS CoreLayer - call audio start attempts exhausted");
        dht::ThreadPool::io().run([] {
            using Error = libjami::ConfigurationSignal::Error;
            emitSignal<Error>(Error::CALL_AUDIO_START_FAILED);
        });
        return;
    }

    JAMI_WARNING("iOS CoreLayer - retrying call audio in {} ms", retry->delayMs);
    std::weak_ptr<bool> alive = alive_;
    auto token = retry->token;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, retry->delayMs * NSEC_PER_MSEC), audioConfigurationQueueIOS(), ^{
        if (alive.lock())
            applyCallAction(callSession_.retry(token));
    });
}

void
CoreLayer::destroyAudioLayer()
{
    JAMI_DEBUG("iOS CoreLayer - destroy Audio layer");
    if (ioUnit_) {
        AudioOutputUnitStop(ioUnit_);
        AudioUnitUninitialize(ioUnit_);
        AudioComponentInstanceDispose(ioUnit_);
        ioUnit_ = nullptr;
    }
    status_ = Status::Idle;
    inputEnabled_ = false;
    if (!callSession_.managed()) {
        NSError* error = nil;
        if (![[AVAudioSession sharedInstance] setActive:false
                                           withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                                                 error:&error])
            JAMI_ERROR("iOS CoreLayer - session deactivation failed: {}", error.localizedDescription.UTF8String);
    }
}

void
CoreLayer::stopStream(AudioDeviceType stream)
{
    dispatch_async(audioConfigurationQueueIOS(), ^{
        auto action = callSession_.request(stream, false);
        if (callSession_.managed()) {
            applyCallAction(action);
            return;
        }
        bool keepCurrentStream = inputEnabled_ && (stream == AudioDeviceType::PLAYBACK);
        if (status_ != Status::Started || keepCurrentStream)
            return;
        destroyAudioLayer();
    });
    /* Flush the ring buffers */
    flushUrgent();
    flushMain();
}

OSStatus
CoreLayer::outputCallback(void* inRefCon,
    AudioUnitRenderActionFlags* ioActionFlags,
    const AudioTimeStamp* inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList* ioData)
{
    static_cast<CoreLayer*>(inRefCon)->write(ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, ioData);
    return kAudioServicesNoError;
}

void
CoreLayer::write(AudioUnitRenderActionFlags* ioActionFlags,
    const AudioTimeStamp* inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList* ioData)
{
    (void) ioActionFlags;
    (void) inTimeStamp;
    (void) inBusNumber;

    AudioFormat currentOutFormat {  static_cast<unsigned>(outSampleRate_),
                                    static_cast<unsigned>(outChannelsPerFrame_),
                                    AV_SAMPLE_FMT_FLTP};

    if (auto toPlay = getPlayback(currentOutFormat, inNumberFrames)) {
        const auto& frame = *toPlay->pointer();
        for (unsigned i = 0; i < frame.ch_layout.nb_channels; ++i) {
            std::copy_n((Float32*)frame.extended_data[i], inNumberFrames, (Float32*)ioData->mBuffers[i].mData);
        }
    } else {
        for (int i = 0; i < currentOutFormat.nb_channels; ++i)
            std::fill_n(reinterpret_cast<Float32*>(ioData->mBuffers[i].mData), inNumberFrames, 0);
    }
}

OSStatus
CoreLayer::inputCallback(void* inRefCon,
    AudioUnitRenderActionFlags* ioActionFlags,
    const AudioTimeStamp* inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList* ioData)
{
    static_cast<CoreLayer*>(inRefCon)->read(ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, ioData);
    return kAudioServicesNoError;
}

void
CoreLayer::read(AudioUnitRenderActionFlags* ioActionFlags,
    const AudioTimeStamp* inTimeStamp,
    UInt32 inBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList* ioData)
{
    (void) ioData;

    if (inNumberFrames <= 0) {
        JAMI_WARNING("No frames for input.");
        return;
    }

    auto format = audioInputFormat_;
    format.sampleFormat = AV_SAMPLE_FMT_FLTP;
    auto inBuff = std::make_shared<AudioFrame>(format, inNumberFrames);
    AudioBufferList buffer;
    UInt32 bufferSize = inNumberFrames * sizeof(Float32);
    buffer.mNumberBuffers = inChannelsPerFrame_;
    for (UInt32 i = 0; i < buffer.mNumberBuffers; ++i) {
        buffer.mBuffers[i].mNumberChannels = 1;
        buffer.mBuffers[i].mDataByteSize = bufferSize;
        buffer.mBuffers[i].mData = inBuff->pointer()->extended_data[i];
    }

    // Write the mic samples in our buffer
    if (!audioSucceeded(AudioUnitRender(ioUnit_, ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, &buffer),
                        "AudioUnitRender"))
        return;

    if (isCaptureMuted_) {
        libav_utils::fillWithSilence(inBuff->pointer());
    }
    putRecorded(std::move(inBuff));
}

// Call audio is routed with setCallAudioRoute(), so device preferences are
// not used.
void CoreLayer::updatePreference(AudioPreference&, int, AudioDeviceType) {}

// The layer keeps the route and applies it whenever call audio starts, as call
// media renegotiation restarts the streams. Stopping call audio leaves the route
// in place; clients clear it when their calls end.
void
CoreLayer::setCallAudioRoute(const std::string& output)
{
    std::string route = output;
    dispatch_async(audioConfigurationQueueIOS(), ^{
        selectedOutput_ = route;
        AVAudioSession* session = [AVAudioSession sharedInstance];
        if ((status_ == Status::Started && (inputEnabled_ || callSession_.managed()))
            || (route.empty() && [session.category isEqualToString:AVAudioSessionCategoryPlayAndRecord]))
            applyOutput(selectedOutput_);
    });
}

} // namespace jami

#pragma GCC diagnostic pop

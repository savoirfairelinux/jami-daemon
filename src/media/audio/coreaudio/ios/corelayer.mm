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
#include "manager.h"
#include <AVFoundation/AVAudioSession.h>

#include <sys/sysctl.h>

#include <algorithm>
#include <cstdlib>
#include <mutex>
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

// iPads and iPods have no earpiece. UIDevice is avoided because it belongs to
// the main thread.
bool
deviceHasReceiver()
{
    static const bool hasReceiver = [] {
        if (const char* model = std::getenv("SIMULATOR_MODEL_IDENTIFIER"))
            return std::string_view(model).starts_with("iPhone");
        char machine[64] {};
        size_t size = sizeof(machine) - 1;
        if (sysctlbyname("hw.machine", machine, &size, nullptr, 0) != 0)
            return true;
        return std::string_view(machine).starts_with("iPhone");
    }();
    return hasReceiver;
}

bool
currentOutputIsWired()
{
    for (AVAudioSessionPortDescription* port in [AVAudioSession sharedInstance].currentRoute.outputs)
        if (kindOf(port.portType) == PortKind::Wired)
            return true;
    return false;
}

// Outputs in display order: earpiece, speaker, then headsets. The earpiece is
// left out while a wired or Bluetooth headset can take the call, as iOS then
// keeps call audio on the headset, unless the system put the call on it.
std::vector<std::string>
availableOutputs(bool wiredHeadphones)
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
    if (wiredHeadphones && std::find(headsets.begin(), headsets.end(), HEADPHONES) == headsets.end()) {
        wired = true;
        headsets.emplace(headsets.begin(), HEADPHONES);
    }

    std::vector<std::string> outputs;
    AVAudioSessionPortDescription* current = session.currentRoute.outputs.firstObject;
    bool onReceiver = current && kindOf(current.portType) == PortKind::Receiver;
    if (deviceHasReceiver() && ((!wired && !bluetooth) || onReceiver))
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
    updateWiredHeadphones(false);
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
                        updateWiredHeadphones(reason == AVAudioSessionRouteChangeReasonOldDeviceUnavailable);
                        if (reason == AVAudioSessionRouteChangeReasonNewDeviceAvailable
                            || reason == AVAudioSessionRouteChangeReasonOldDeviceUnavailable) {
                            // The system's route follows the new device.
                            clearSelection();
                            if (status_ == Status::Started && inputEnabled_)
                                applySelection();
                        }
                        devicesChanged();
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

// Wired headphones without a microphone show only as the current output, which
// the speaker override hides, so they are remembered while the speaker plays,
// until a device is removed. Any other route shows them as they are.
void
CoreLayer::updateWiredHeadphones(bool deviceRemoved)
{
    AVAudioSessionPortDescription* current = [AVAudioSession sharedInstance].currentRoute.outputs.firstObject;
    bool speaker = current && kindOf(current.portType) == PortKind::Speaker;
    bool wired = currentOutputIsWired();
    std::lock_guard lock(selectionMutex_);
    if (!speaker)
        wiredHeadphones_ = wired;
    else if (deviceRemoved)
        wiredHeadphones_ = false;
}

std::vector<std::string>
CoreLayer::outputs() const
{
    std::lock_guard lock(selectionMutex_);
    return availableOutputs(wiredHeadphones_);
}

std::string
CoreLayer::selection() const
{
    std::lock_guard lock(selectionMutex_);
    return selectedOutput_;
}

void
CoreLayer::clearSelection()
{
    std::lock_guard lock(selectionMutex_);
    selectedOutput_.clear();
}

// Outputs describe input/output pairs, so there is no separate input list.
std::vector<std::string>
CoreLayer::getPlaybackDeviceList() const
{
    return outputs();
}

int
CoreLayer::getAudioDeviceIndex(const std::string& name, AudioDeviceType type) const
{
    if (type != AudioDeviceType::PLAYBACK)
        return -1;
    return indexOf(outputs(), name);
}

std::string
CoreLayer::getAudioDeviceName(int index, AudioDeviceType type) const
{
    auto outputs = this->outputs();
    if (type != AudioDeviceType::PLAYBACK || index < 0 || index >= static_cast<int>(outputs.size()))
        return {};
    return outputs[index];
}

int
CoreLayer::getIndexPlayback() const
{
    auto current = currentOutputName();
    return current.empty() ? -1 : indexOf(outputs(), current);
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

    checkErr(AudioComponentInstanceNew(comp, &ioUnit_));

    bool setUpInput = stream == AudioDeviceType::ALL || stream == AudioDeviceType::CAPTURE;
    AVAudioSession* session = [AVAudioSession sharedInstance];
    NSError* error = nil;
    auto output = setUpInput ? selection() : std::string {};
    AVAudioSessionCategory audioCategory = setUpInput ? AVAudioSessionCategoryPlayAndRecord : AVAudioSessionCategoryPlayback;
    AVAudioSessionMode mode = setUpInput ? AVAudioSessionModeVoiceChat : AVAudioSessionModeMoviePlayback;
    AVAudioSessionCategoryOptions options = setUpInput ? AVAudioSessionCategoryOptionAllowBluetooth : AVAudioSessionCategoryOptionMixWithOthers;
    // Setting the category, even unchanged, drops the speaker override.
    if (![session.category isEqualToString:audioCategory] || ![session.mode isEqualToString:mode]
        || session.categoryOptions != options) {
        [session setCategory:audioCategory mode: mode options:options error:&error];
        if (error) {
            NSLog(@"Initializing audio session failed, %@",[error localizedDescription]);
            return false;
        }
    }
    [session setActive: true withOptions: AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error: &error];
    if (error) {
        NSLog(@"Set active audio session failed, %@",[error localizedDescription]);
        return false;
    }
    updateWiredHeadphones(false);
    if (!output.empty())
        applyOutput(output);
    setupOutputBus();
    inputEnabled_ = setUpInput;
    if (setUpInput) {
        setupInputBus();
    }
    bindCallbacks();
    return true;
}

void
CoreLayer::setupOutputBus() {
    JAMI_DEBUG("iOS CoreLayer - initializing output bus");

    AudioUnitScope outputBus = 0;
    UInt32 size;

    AudioStreamBasicDescription outputASBD;
    size = sizeof(outputASBD);

    Float64 outSampleRate;
    size = sizeof(outSampleRate);
    AudioSessionGetProperty(kAudioSessionProperty_CurrentHardwareSampleRate,
                            &size,
                            &outSampleRate);
    outputASBD.mSampleRate = outSampleRate;
    outSampleRate_ = outputASBD.mSampleRate;

    size = sizeof(outputASBD);
    checkErr(AudioUnitGetProperty(ioUnit_,
                                  kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Input,
                                  outputBus,
                                  &outputASBD,
                                  &size));

    // Only change sample rate.
    outputASBD.mSampleRate = outSampleRate_;
    outputASBD.mFormatID = kAudioFormatLinearPCM;
    outputASBD.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;

    outSampleRate_ = outputASBD.mSampleRate;
    outChannelsPerFrame_ = outputASBD.mChannelsPerFrame;

    // Set output steam format
    checkErr(AudioUnitSetProperty(ioUnit_,
                                  kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Input,
                                  outputBus,
                                  &outputASBD,
                                  size));

    hardwareFormatAvailable({static_cast<unsigned int>(outputASBD.mSampleRate),
                             static_cast<unsigned int>(outputASBD.mChannelsPerFrame),
                             getFormatFromStreamDescription(outputASBD)});
}

void
CoreLayer::setupInputBus() {
    JAMI_DEBUG("Initializing input bus");

    AudioUnitScope inputBus = 1;
    UInt32 size;

    AudioStreamBasicDescription inputASBD;
    size = sizeof(inputASBD);

    // Enable input
    UInt32 flag = 1;
    checkErr(AudioUnitSetProperty (ioUnit_,
                                   kAudioOutputUnitProperty_EnableIO,
                                   kAudioUnitScope_Input,
                                   inputBus,
                                   &flag,
                                   sizeof(flag)));

    // Setup audio formats
    checkErr(AudioUnitGetProperty(ioUnit_,
                                  kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Input,
                                  inputBus,
                                  &inputASBD,
                                  &size));

    AVAudioSession *session = [AVAudioSession sharedInstance];
    // Replace AudioSessionGetProperty with AVAudioSession
    Float64 inSampleRate = session.sampleRate;
    Float32 bufferDuration = session.IOBufferDuration;

    inputASBD.mSampleRate = inSampleRate;
    inputASBD.mFormatID = kAudioFormatLinearPCM;
    inputASBD.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;


    // Set format on output *SCOPE* in input *BUS*.
    checkErr(AudioUnitGetProperty(ioUnit_,
                                  kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Output,
                                  inputBus,
                                  &inputASBD,
                                  &size));
    inputASBD.mSampleRate = inSampleRate;
    audioInputFormat_ = {static_cast<unsigned int>(inputASBD.mSampleRate),
                         static_cast<unsigned int>(inputASBD.mChannelsPerFrame),
                         getFormatFromStreamDescription(inputASBD)};
    hardwareInputFormatAvailable(audioInputFormat_);

    // Keep some values to not ask them every time the read callback is fired up
    inSampleRate_ = inputASBD.mSampleRate;
    inChannelsPerFrame_ = inputASBD.mChannelsPerFrame;

    size = sizeof(inputASBD);
    checkErr(AudioUnitSetProperty(ioUnit_,
                                  kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Output,
                                  inputBus,
                                  &inputASBD,
                                  size));

    // Input buffer setup. Note that ioData is empty and we have to store data
    // in another buffer.
    flag = 0;
    AudioUnitSetProperty(ioUnit_,
                         kAudioUnitProperty_ShouldAllocateBuffer,
                         kAudioUnitScope_Output,
                         inputBus,
                         &flag,
                         sizeof(flag));
}

void
CoreLayer::bindCallbacks() {
    AURenderCallbackStruct callback;
    AudioUnitScope outputBus = 0;
    AudioUnitScope inputBus = 1;

    // Output callback setup
    callback.inputProc = outputCallback;
    callback.inputProcRefCon = this;

    checkErr(AudioUnitSetProperty(ioUnit_,
                                  kAudioUnitProperty_SetRenderCallback,
                                  kAudioUnitScope_Global,
                                  outputBus,
                                  &callback,
                                  sizeof(AURenderCallbackStruct)));

    // Input callback setup
    AURenderCallbackStruct inputCall;
    inputCall.inputProc = inputCallback;
    inputCall.inputProcRefCon = this;

    checkErr(AudioUnitSetProperty(ioUnit_,
                                  kAudioOutputUnitProperty_SetInputCallback,
                                  kAudioUnitScope_Global,
                                  inputBus,
                                  &inputCall,
                                  sizeof(AURenderCallbackStruct)));

}

void
CoreLayer::startStream(AudioDeviceType stream)
{
    dispatch_async(audioConfigurationQueueIOS(), ^{
        JAMI_DEBUG("iOS CoreLayer - Start Stream");
        bool updateStream = !inputEnabled_ && (stream == AudioDeviceType::CAPTURE || stream == AudioDeviceType::ALL);
        if (status_ == Status::Started) {
            if (updateStream)
                destroyAudioLayer();
            else
                return;
        }
        status_ = Status::Started;

        if (!initAudioLayerIO(stream) || AudioUnitInitialize(ioUnit_) || AudioOutputUnitStart(ioUnit_)) {
            destroyAudioLayer();
            status_ = Status::Idle;
        }
    });
}

void
CoreLayer::disposeAudioUnit()
{
    if (!ioUnit_)
        return;
    AudioOutputUnitStop(ioUnit_);
    AudioUnitUninitialize(ioUnit_);
    AudioComponentInstanceDispose(ioUnit_);
    ioUnit_ = nullptr;
}

void
CoreLayer::destroyAudioLayer()
{
    JAMI_DEBUG("iOS CoreLayer - destroy Audio layer");
    disposeAudioUnit();
    AVAudioSession* session = [AVAudioSession sharedInstance];
    if (inputEnabled_) {
        [session overrideOutputAudioPort:AVAudioSessionPortOverrideNone error:nil];
        [session setPreferredInput:nil error:nil];
    }
    inputEnabled_ = false;
    [session setActive: false withOptions: AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error: nil];
}

void
CoreLayer::stopStream(AudioDeviceType stream)
{
    dispatch_async(audioConfigurationQueueIOS(), ^{
        JAMI_DEBUG("iOS CoreLayer - Stop Stream");
        bool keepCurrentStream = inputEnabled_ && (stream == AudioDeviceType::PLAYBACK);
        if (status_ != Status::Started || keepCurrentStream)
            return;
        status_ = Status::Idle;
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
    checkErr(AudioUnitRender(ioUnit_,
            ioActionFlags,
            inTimeStamp,
            inBusNumber,
            inNumberFrames,
            &buffer));

    if (isCaptureMuted_) {
        libav_utils::fillWithSilence(inBuff->pointer());
    }
    putRecorded(std::move(inBuff));
}

// Call audio is routed with setCallAudioRoute(), so device preferences are
// not used.
void CoreLayer::updatePreference(AudioPreference&, int, AudioDeviceType) {}

// The layer keeps the route and applies it whenever call audio starts, as call
// media renegotiation restarts the streams.
void
CoreLayer::setCallAudioRoute(const std::string& output)
{
    if (output.empty()) {
        clearSelection();
    } else {
        std::lock_guard lock(selectionMutex_);
        selectedOutput_ = output;
    }
    std::weak_ptr<bool> alive = alive_;
    dispatch_async(audioConfigurationQueueIOS(), ^{
        if (alive.lock() && status_ == Status::Started && inputEnabled_)
            applySelection();
    });
}

// Routes running call audio to the selection.
void
CoreLayer::applySelection()
{
    applyOutput(selection());
}

} // namespace jami

#pragma GCC diagnostic pop

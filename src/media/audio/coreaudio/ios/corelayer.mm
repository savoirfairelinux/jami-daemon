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

// Output names. Headsets other than wired ones are listed by port name,
// because a Bluetooth device can report different port UIDs for its output
// and its input.
constexpr std::string_view RECEIVER = "receiver";
constexpr std::string_view SPEAKER = "speaker";
constexpr std::string_view HEADPHONES = "headphones";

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
        return port.portName.UTF8String ?: "";
    case PortKind::Other:
        return {};
    }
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

std::vector<std::string>
connectedBluetooth()
{
    AVAudioSession* session = [AVAudioSession sharedInstance];
    NSMutableArray<AVAudioSessionPortDescription*>* ports = [session.currentRoute.outputs mutableCopy];
    [ports addObjectsFromArray:session.availableInputs ?: @[]];
    std::vector<std::string> names;
    for (AVAudioSessionPortDescription* port in ports) {
        auto name = outputName(port);
        if (kindOf(port.portType) == PortKind::Bluetooth && !name.empty()
            && std::find(names.begin(), names.end(), name) == names.end())
            names.emplace_back(std::move(name));
    }
    return names;
}

// Outputs in display order: earpiece, speaker, then headsets, including the
// hidden ones. iOS can't play through the earpiece while wired headphones are
// plugged in.
std::vector<std::string>
availableOutputs(const std::vector<std::string>& hiddenBluetooth)
{
    AVAudioSession* session = [AVAudioSession sharedInstance];
    NSMutableArray<AVAudioSessionPortDescription*>* ports = [session.currentRoute.outputs mutableCopy];
    [ports addObjectsFromArray:session.availableInputs ?: @[]];

    std::vector<std::string> headsets;
    bool wired = false;
    for (AVAudioSessionPortDescription* port in ports) {
        auto kind = kindOf(port.portType);
        if (kind != PortKind::Wired && kind != PortKind::Bluetooth)
            continue;
        wired = wired || kind == PortKind::Wired;
        auto name = outputName(port);
        if (!name.empty() && std::find(headsets.begin(), headsets.end(), name) == headsets.end())
            headsets.emplace_back(std::move(name));
    }

    std::vector<std::string> outputs;
    if (deviceHasReceiver() && !wired)
        outputs.emplace_back(RECEIVER);
    outputs.emplace_back(SPEAKER);
    outputs.insert(outputs.end(), headsets.begin(), headsets.end());
    for (const auto& name : hiddenBluetooth)
        if (std::find(outputs.begin(), outputs.end(), name) == outputs.end())
            outputs.emplace_back(name);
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
                        if (reason == AVAudioSessionRouteChangeReasonNewDeviceAvailable
                            || reason == AVAudioSessionRouteChangeReasonOldDeviceUnavailable)
                            clearSelection();
                        devicesChanged();
                        handleRouteChange();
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

std::vector<std::string>
CoreLayer::outputs() const
{
    std::lock_guard lock(selectionMutex_);
    return availableOutputs(hiddenBluetooth_);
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
    hiddenBluetooth_.clear();
}

// iOS routes call audio to a connected Bluetooth headset whenever the session
// allows Bluetooth, even with the built-in microphone preferred, so the
// earpiece is reached by disallowing Bluetooth while it is selected.
bool
CoreLayer::bluetoothAllowed(const std::string& output)
{
    auto bluetooth = output == RECEIVER ? connectedBluetooth() : std::vector<std::string> {};
    std::lock_guard lock(selectionMutex_);
    if (!bluetooth.empty())
        hiddenBluetooth_ = std::move(bluetooth);
    else if (output != RECEIVER)
        hiddenBluetooth_.clear();
    return hiddenBluetooth_.empty();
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
    AVAudioSessionPortDescription* current = [AVAudioSession sharedInstance].currentRoute.outputs.firstObject;
    return current ? indexOf(outputs(), outputName(current)) : -1;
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
    // During a managed call, playback alone (the ringback) goes where the call
    // audio will.
    bool callAudio = setUpInput || sessionManaged_;
    auto output = callAudio ? selection() : std::string {};
    AVAudioSessionCategory audioCategory = callAudio ? AVAudioSessionCategoryPlayAndRecord : AVAudioSessionCategoryPlayback;
    AVAudioSessionMode mode = callAudio ? AVAudioSessionModeVoiceChat : AVAudioSessionModeMoviePlayback;
    AVAudioSessionCategoryOptions options = AVAudioSessionCategoryOptionMixWithOthers;
    if (callAudio)
        options = bluetoothAllowed(output) ? AVAudioSessionCategoryOptionAllowBluetooth : 0;
    // Setting the category, even unchanged, drops the speaker override.
    if (![session.category isEqualToString:audioCategory] || ![session.mode isEqualToString:mode]
        || session.categoryOptions != options) {
        [session setCategory:audioCategory mode: mode options:options error:&error];
        if (error) {
            NSLog(@"Initializing audio session failed, %@",[error localizedDescription]);
            return false;
        }
    }
    if (!sessionManaged_) {
        [session setActive: true withOptions: AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error: &error];
        if (error) {
            NSLog(@"Set active audio session failed, %@",[error localizedDescription]);
            return false;
        }
    }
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
        startStreamOnQueue(stream);
    });
}

void
CoreLayer::startStreamOnQueue(AudioDeviceType stream)
{
    bool withInput = stream == AudioDeviceType::CAPTURE || stream == AudioDeviceType::ALL;
    // The system activates the session for calls; start once it has.
    if (sessionManaged_ && !sessionActive_) {
        bool pendingInput = pendingStream_ && *pendingStream_ == AudioDeviceType::ALL;
        pendingStream_ = withInput || pendingInput ? AudioDeviceType::ALL : AudioDeviceType::PLAYBACK;
        return;
    }
    bool updateStream = !inputEnabled_ && withInput;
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
}

void
CoreLayer::setCallAudioSessionManaged(bool managed)
{
    dispatch_async(audioConfigurationQueueIOS(), ^{
        sessionManaged_ = managed;
        if (!managed) {
            // The calls are over; their streams are not started any more.
            sessionActive_ = false;
            pendingStream_.reset();
        }
    });
}

// Call audio stops while the system has the session inactive, and resumes when
// it is active again.
void
CoreLayer::setCallAudioSessionActive(bool active)
{
    dispatch_async(audioConfigurationQueueIOS(), ^{
        sessionActive_ = active;
        if (active) {
            if (auto pending = std::exchange(pendingStream_, std::nullopt))
                startStreamOnQueue(*pending);
        } else if (status_ == Status::Started) {
            pendingStream_ = inputEnabled_ ? AudioDeviceType::ALL : AudioDeviceType::PLAYBACK;
            status_ = Status::Idle;
            destroyAudioLayer();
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
    if (!sessionManaged_)
        [session setActive: false withOptions: AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error: nil];
}

// The unit's formats are set from the hardware when it is initialized, so a
// route with another sample rate (Bluetooth HFP runs at 16 kHz) needs the unit
// set up again. The session and its routing are left untouched.
void
CoreLayer::handleRouteChange()
{
    if (status_ != Status::Started)
        return;
    Float64 hardwareRate = [AVAudioSession sharedInstance].sampleRate;
    if (hardwareRate <= 0
        || (hardwareRate == outSampleRate_ && (!inputEnabled_ || hardwareRate == inSampleRate_)))
        return;
    JAMI_LOG("iOS CoreLayer - hardware sample rate changed from {} to {}, reinitializing audio unit",
             outSampleRate_,
             hardwareRate);
    auto stream = inputEnabled_ ? AudioDeviceType::ALL : AudioDeviceType::PLAYBACK;
    disposeAudioUnit();
    if (!initAudioLayerIO(stream) || AudioUnitInitialize(ioUnit_) || AudioOutputUnitStart(ioUnit_)) {
        JAMI_ERROR("iOS CoreLayer - unable to restart audio unit at {} Hz", hardwareRate);
        destroyAudioLayer();
        status_ = Status::Idle;
    }
}

void
CoreLayer::stopStream(AudioDeviceType stream)
{
    dispatch_async(audioConfigurationQueueIOS(), ^{
        JAMI_DEBUG("iOS CoreLayer - Stop Stream");
        if (pendingStream_ && !(stream == AudioDeviceType::PLAYBACK && *pendingStream_ == AudioDeviceType::ALL))
            pendingStream_.reset();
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
        if (alive.lock() && status_ == Status::Started && (inputEnabled_ || sessionManaged_))
            applySelection();
    });
}

// Routes running call audio to the selection. The category options come first,
// as setting them drops the speaker override.
void
CoreLayer::applySelection()
{
    auto output = selection();
    AVAudioSession* session = [AVAudioSession sharedInstance];
    AVAudioSessionCategoryOptions options = bluetoothAllowed(output) ? AVAudioSessionCategoryOptionAllowBluetooth : 0;
    if (session.categoryOptions != options) {
        NSError* error = nil;
        [session setCategory:session.category mode:session.mode options:options error:&error];
        if (error)
            JAMI_ERROR("iOS CoreLayer - unable to set audio session options: {}", error.localizedDescription.UTF8String);
    }
    applyOutput(output);
}

} // namespace jami

#pragma GCC diagnostic pop

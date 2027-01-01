/*
 * Copyright (C) 2004-2026 Savoir-faire Linux Inc.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "client/videomanager.h"
#include "video_rtp_session.h"
#include "video_sender.h"
#include "video_receive_thread.h"
#include "video_mixer.h"
#include "video_device.h"
#include "socket_pair.h"
#include "manager.h"
#ifdef ENABLE_PLUGIN
#endif
#include "logger.h"
#include "string_utils.h"
#include "call.h"
#include "conference.h"
#include "congestion_control.h"
#include "dtls_srtp.h"
#include "transport_cc_controller.h"
#include "jami/media_const.h"

#include <dhtnet/ice_socket.h>
#include <asio/post.hpp>
#include <asio/io_context.hpp>

#include <array>
#include <string>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>

namespace jami {
namespace video {

using std::string;

static constexpr unsigned MAX_REMB_DEC {1};
static constexpr uint64_t BITS_PER_KILOBIT {1000};
static constexpr double CONFERENCE_START_BITS_PER_PIXEL {0.08};
static constexpr float REMB_DECREASE_RATIO {0.85f};
static constexpr float REMB_INCREASE_RATIO {1.05f};
// Pace RTP output above the encoder target so transient overshoots
// (keyframes, CRF bursts) drain without building queue delay, as WebRTC
// pacers do. Congestion control remains responsible for the average rate.
static constexpr float PACING_RATE_MULTIPLIER {2.5f};
// Minimum delay between two outgoing PLI packets, and between two keyframes
// forced by incoming PLI/FIR feedback (WebRTC peers repeat PLI until a
// keyframe arrives).
static constexpr auto MIN_KEYFRAME_FEEDBACK_INTERVAL {std::chrono::milliseconds(500)};

struct SendBitrateLimit
{
    unsigned maxPixels;
    unsigned kbps;
};
// Maximum bitrate in one-to-one calls, except for screen sharing, by source size at 30 fps.
// Up to 720p, H.264 reaches about 40 dB PSNR on camera clips at these limits, and
// a higher bitrate uses much more data for little visible gain.
static constexpr std::array<SendBitrateLimit, 4> SEND_BITRATE_LIMITS {{
    {640 * 360, 1000},
    {960 * 540, 1500},
    {1280 * 720, 1700},
    {1920 * 1080, 3600},
}};
static constexpr double SEND_BITRATE_LIMITS_FRAME_RATE {30.};

const char*
transportCcStateName(TransportCcBandwidthState state)
{
    switch (state) {
    case TransportCcBandwidthState::Hold:
        return "hold";
    case TransportCcBandwidthState::Increase:
        return "increase";
    case TransportCcBandwidthState::Decrease:
        return "decrease";
    }
    return "unknown";
}

const char*
transportCcEstimatorStateName(TransportCcEstimatorState state)
{
    switch (state) {
    case TransportCcEstimatorState::Startup:
        return "startup";
    case TransportCcEstimatorState::Probing:
        return "probing";
    case TransportCcEstimatorState::Normal:
        return "normal";
    case TransportCcEstimatorState::Overusing:
        return "overusing";
    case TransportCcEstimatorState::Underusing:
        return "underusing";
    case TransportCcEstimatorState::Recovering:
        return "recovering";
    case TransportCcEstimatorState::AppLimited:
        return "app-limited";
    }
    return "unknown";
}

const char*
transportCcReasonName(TransportCcEstimateReason reason)
{
    switch (reason) {
    case TransportCcEstimateReason::Stable:
        return "stable";
    case TransportCcEstimateReason::DelayIncrease:
        return "delay";
    case TransportCcEstimateReason::PacketLoss:
        return "loss";
    case TransportCcEstimateReason::AppLimited:
        return "app-limited";
    }
    return "unknown";
}

const char*
transportCcLossTypeName(TransportCcLossType lossType)
{
    switch (lossType) {
    case TransportCcLossType::None:
        return "none";
    case TransportCcLossType::Random:
        return "random";
    case TransportCcLossType::Burst:
        return "burst";
    case TransportCcLossType::Congestion:
        return "congestion";
    }
    return "unknown";
}

const char*
transportCcFeedbackStateName(TransportCcFeedbackState feedbackState)
{
    switch (feedbackState) {
    case TransportCcFeedbackState::Normal:
        return "normal";
    case TransportCcFeedbackState::Missing:
        return "missing";
    case TransportCcFeedbackState::Reordered:
        return "reordered";
    }
    return "unknown";
}

constexpr auto DELAY_AFTER_RESTART = std::chrono::milliseconds(1000);
constexpr auto EXPIRY_TIME_RTCP = std::chrono::seconds(2);
constexpr auto DELAY_AFTER_REMB_INC = std::chrono::seconds(1);
constexpr auto DELAY_AFTER_REMB_DEC = std::chrono::milliseconds(500);

VideoRtpSession::VideoRtpSession(const string& callId,
                                 const string& streamId,
                                 const DeviceParams& localVideoParams,
                                 const std::shared_ptr<MediaRecorder>& rec)
    : RtpSession(callId, streamId, MediaType::MEDIA_VIDEO)
    , localVideoParams_(localVideoParams)
    , sendFrameRate_(localVideoParams.framerate.real())
    , videoBitrateInfo_ {}
    , rtcpCheckerThread_([] { return true; }, [this] { processRtcpChecker(); }, [] {})
    , cc(std::make_unique<CongestionControl>())
{
    recorder_ = rec;
    setupVideoBitrateInfo(); // reset bitrate
    JAMI_LOG("[{:p}] Video RTP session created for call {} (recorder {:p})",
             fmt::ptr(this),
             callId_,
             fmt::ptr(recorder_));
}

VideoRtpSession::~VideoRtpSession()
{
    deinitRecorder();
    stop();
    JAMI_LOG("[{:p}] Video RTP session destroyed", fmt::ptr(this));
}

const VideoBitrateInfo&
VideoRtpSession::getVideoBitrateInfo()
{
    return videoBitrateInfo_;
}

void
VideoRtpSession::resetBitrateSeedLocked()
{
    bitrateSeeded_ = false;
    seededPixels_ = 0;
    seededCodecId_ = 0;
    uncappedVideoBitrateMax_ = 0;
}

void
VideoRtpSession::seedVideoBitrate(unsigned pixels)
{
    if (pixels == 0)
        return;

    auto codecVideo = std::static_pointer_cast<jami::SystemVideoCodecInfo>(send_.codec);
    if (not codecVideo)
        return;

    const auto frameRate = videoMixer_ ? videoMixer_->getStream("Video Sender").frameRate.real() : 0;
    const auto initialBitrate = videoMixer_ ? static_cast<unsigned>(pixels * frameRate * CONFERENCE_START_BITS_PER_PIXEL
                                                                    / BITS_PER_KILOBIT)
                                            : static_cast<unsigned>(pixels * 0.001);
    const auto senderCount = conferenceSenderCount();
    unsigned currentBitrate = 0;
    {
        std::lock_guard lk(senderMutex_);
        if (bitrateSeeded_ and pixels == seededPixels_)
            return;
        videoBitrateInfo_.videoBitrateCurrent = std::max(initialBitrate, SystemCodecInfo::DEFAULT_VIDEO_BITRATE);
        uncappedVideoBitrateMax_ = std::max((unsigned int) (pixels * 0.0015), SystemCodecInfo::DEFAULT_MAX_BITRATE);
        videoBitrateInfo_.videoBitrateMax = uncappedVideoBitrateMax_;
        bitrateSeeded_ = true;
        seededPixels_ = pixels;
        seededCodecId_ = codecVideo->id;
        applyConferenceBitrateLimitLocked(senderCount);
        currentBitrate = videoBitrateInfo_.videoBitrateCurrent;
    }
    JAMI_LOG("[{}] Initial video bitrate: {} Kbps for {} pixels",
             fmt::ptr(this),
             currentBitrate,
             pixels);
}

/// Setup internal VideoBitrateInfo structure from media descriptors.
///
void
VideoRtpSession::updateMedia(const MediaDescription& send, const MediaDescription& receive)
{
    BaseType::updateMedia(send, receive);
    const auto codecVideo = std::static_pointer_cast<jami::SystemVideoCodecInfo>(send_.codec);
    bool shouldReset = false;
    {
        std::lock_guard lk(senderMutex_);
        if (not codecVideo or codecVideo->id != seededCodecId_) {
            resetBitrateSeedLocked();
            shouldReset = true;
        }
    }
    if (shouldReset)
        setupVideoBitrateInfo();
    const auto pixels = videoMixer_ ? static_cast<unsigned>(videoMixer_->getWidth())
                                          * static_cast<unsigned>(videoMixer_->getHeight())
                                    : localVideoParams_.height * localVideoParams_.width;
    seedVideoBitrate(pixels);
}

void
VideoRtpSession::setRequestKeyFrameCallback(std::function<void(void)> cb)
{
    cbKeyFrameRequest_ = std::move(cb);
}

bool
VideoRtpSession::sendRtcpPli()
{
    if (not(send_.rtcp_fb_nack_pli and receive_.rtcp_fb_nack_pli) or not socketPair_)
        return false;

    const auto remoteSsrc = socketPair_->getRemoteSsrc();
    if (not remoteSsrc)
        return false;

    const auto now = clock::now();
    if (withinInterval(now, lastPliSent_, MIN_KEYFRAME_FEEDBACK_INTERVAL))
        return true; // Negotiated and recently requested; nothing more to do.
    lastPliSent_ = now;

    const auto packet = SocketPair::createRtcpPli(socketPair_->getLocalSsrc().value_or(0), *remoteSsrc);
    JAMI_LOG("[{}] Sending RTCP PLI to request a keyframe", fmt::ptr(this));
    return socketPair_->writeRtcpData(packet.data(), static_cast<int>(packet.size())) > 0;
}

void
VideoRtpSession::requestPeerKeyframe()
{
    if (sendRtcpPli())
        return;
    if (cbKeyFrameRequest_)
        cbKeyFrameRequest_();
}

void
VideoRtpSession::onKeyframeRequestReceived()
{
    const auto now = clock::now();
    if (withinInterval(now, lastKeyframeRequestReceived_, MIN_KEYFRAME_FEEDBACK_INTERVAL))
        return;
    lastKeyframeRequestReceived_ = now;

    JAMI_LOG("[{}] Keyframe requested over RTCP (PLI/FIR)", fmt::ptr(this));
    asio::post(*Manager::instance().ioContext(), [w = weak_from_this()]() {
        if (auto shared = w.lock())
            shared->forceKeyFrame();
    });
}

void
VideoRtpSession::startSender()
{
    std::lock_guard lock(mutex_);

    JAMI_LOG("[{}] Start video RTP sender: input [{}] - muted [{}]",
             fmt::ptr(this),
             conference_ ? "Video Mixer" : input_,
             send_.hold ? "YES" : "NO");

    if (not socketPair_) {
        // Ignore if the transport is not set yet
        JAMI_WARNING("[{}] Transport not set yet", fmt::ptr(this));
        return;
    }

    if (send_.enabled and not send_.hold) {
        if (conferenceSourceRequired_ && (!conference_ || !videoMixer_)) {
            reportStartupFailure("Conference video source is no longer available");
            return;
        }
        if (!send_.codec) {
            JAMI_ERROR("Video sender has no negotiated codec");
            reportStartupFailure("Video sender has no negotiated codec");
            return;
        }
        if (sender_) {
            if (videoLocal_)
                videoLocal_->detach(sender_.get());
            if (videoMixer_)
                videoMixer_->detach(sender_.get());
            JAMI_WARNING("[{}] Restarting video sender", fmt::ptr(this));
        }

        if (not conference_) {
            auto newVideoLocal = getVideoInput(input_);
            {
                std::lock_guard lk(senderMutex_);
                videoLocal_ = std::move(newVideoLocal);
            }
            screenSharing_ = input_.starts_with(libjami::Media::VideoProtocolPrefix::DISPLAY)
                             or input_.ends_with(DEVICE_DESKTOP);
            {
                std::lock_guard lk(senderMutex_);
                isScreenSharing_ = screenSharing_;
            }
            if (videoLocal_) {
                videoLocal_->setRecorderCallback([w = weak_from_this()](const MediaStream& ms) {
                    asio::post(*Manager::instance().ioContext(), [w = std::move(w), ms]() {
                        if (auto shared = w.lock())
                            shared->attachLocalRecorder(ms);
                    });
                });
                auto newParams = videoLocal_->getParams();
                try {
                    if (newParams.valid() && newParams.wait_for(NEWPARAMS_TIMEOUT) == std::future_status::ready) {
                        localVideoParams_ = newParams.get();
                        std::lock_guard lk(senderMutex_);
                        sendFrameRate_ = localVideoParams_.framerate.real();
                    } else {
                        JAMI_ERROR("[{}] No valid new video parameters", fmt::ptr(this));
                        reportStartupFailure("Video sender parameters unavailable");
                        return;
                    }
                } catch (const std::exception& e) {
                    JAMI_ERROR("Exception during retrieving video parameters: {}", e.what());
                    reportStartupFailure(fmt::format("Video sender parameters failed: {}", e.what()));
                    return;
                }
            } else {
                JAMI_WARNING("Unable to lock video input");
                reportStartupFailure("Video sender input unavailable");
                return;
            }

#if (defined(__ANDROID__) || (defined(TARGET_OS_IOS) && TARGET_OS_IOS))
            videoLocal_->setupSink(localVideoParams_.width, localVideoParams_.height);
#endif
        }

        // be sure to not send any packets before saving last RTP seq value
        socketPair_->stopSendOp();

        auto codecVideo = std::static_pointer_cast<jami::SystemVideoCodecInfo>(send_.codec);
        auto autoQuality = codecVideo->isAutoQualityEnabled;

        setupVideoBitrateInfo();
        send_.linkableHW = conference_ == nullptr;
        // A restart may be triggered by a codec configuration change
        // (setCodecDetails), so re-read the bounds before sizing the budget.
        setupVideoBitrateInfo();
        if (not videoMixer_)
            seedVideoBitrate(localVideoParams_.height * localVideoParams_.width);
        {
            std::lock_guard lk(senderMutex_);
            send_.bitrate = videoBitrateInfo_.videoBitrateCurrent;
        }
        // NOTE:
        // Current implementation does not handle resolution change
        // (needed by window sharing feature) with HW codecs, so HW
        // codecs will be disabled for now.
        bool allowHwAccel = (localVideoParams_.format != "x11grab" && localVideoParams_.format != "dxgigrab"
                             && localVideoParams_.format != "lavfi");

        if (socketPair_)
            initSeqVal_ = socketPair_->lastSeqValOut();

        try {
            {
                std::lock_guard lk(senderMutex_);
                sender_.reset();
            }
            socketPair_->stopSendOp(false);
            MediaStream ms = !videoMixer_
                                 ? MediaStream("video sender",
                                               AV_PIX_FMT_YUV420P,
                                               1 / static_cast<rational<int>>(localVideoParams_.framerate),
                                               localVideoParams_.width == 0 ? 1080
                                                                            : static_cast<int>(localVideoParams_.width),
                                               localVideoParams_.height == 0
                                                   ? 720
                                                   : static_cast<int>(localVideoParams_.height),
                                               static_cast<int>(send_.bitrate),
                                               static_cast<rational<int>>(localVideoParams_.framerate))
                                 : videoMixer_->getStream("Video Sender");
            if (videoMixer_) {
                // The mixer stream carries no bitrate. Size the encoder budget
                // from the composited surface instead of letting it fall back
                // to the default bitrate, which starves the conference stream.
                // Seed once per mixer surface so later RTCP-driven adaptations
                // (including congestion decreases) survive sender restarts,
                // while a mixer resolution change re-seeds the budget.
                const auto pixels = static_cast<unsigned>(ms.width) * static_cast<unsigned>(ms.height);
                seedVideoBitrate(pixels);
                {
                    std::lock_guard lk(senderMutex_);
                    send_.bitrate = videoBitrateInfo_.videoBitrateCurrent;
                }
                ms.bitrate = static_cast<int>(send_.bitrate);
            }
            socketPair_->setRtpPacingBitrate(uint64_t(send_.bitrate * PACING_RATE_MULTIPLIER) * BITS_PER_KILOBIT);
            auto newSender = std::make_unique<VideoSender>(
                getRemoteRtpUri(), ms, send_, *socketPair_, initSeqVal_ + 1, mtu_, allowHwAccel);
            {
                std::lock_guard lk(senderMutex_);
                if (changeOrientationCallback_)
                    newSender->setChangeOrientationCallback(changeOrientationCallback_);
                sender_ = std::move(newSender);
                senderGeneration_.fetch_add(1, std::memory_order_release);
            }
            if (socketPair_) {
                socketPair_->setPacketLossCallback([this]() { requestPeerKeyframe(); });
                socketPair_->setKeyframeRequestCallback([this]() { onKeyframeRequestReceived(); });
            }

        } catch (const MediaEncoderException& e) {
            JAMI_ERROR("{}", e.what());
            send_.enabled = false;
            reportStartupFailure(fmt::format("Video encoder setup failed: {}", e.what()));
            return;
        }
        lastMediaRestart_ = clock::now();
        last_REMB_inc_ = clock::now();
        last_REMB_dec_ = clock::now();
        const auto needsRtcpChecker = autoQuality || shouldSendTransportCcFeedback();
        if (needsRtcpChecker and not rtcpCheckerThread_.isRunning())
            rtcpCheckerThread_.start();
        else if (not needsRtcpChecker and rtcpCheckerThread_.isRunning())
            rtcpCheckerThread_.join();
        // Block reads to received feedback packets
        if (socketPair_)
            socketPair_->setReadBlockingMode(true);
    }
}

void
VideoRtpSession::restartSender()
{
    std::lock_guard lock(mutex_);
    restartSenderLocked();
}

void
VideoRtpSession::restartSenderLocked()
{
    // ensure that start has been called before restart
    if (not socketPair_)
        return;

    startSender();

    if (conference_)
        setupConferenceVideoPipeline(*conference_, Direction::SEND);
    else
        setupVideoPipeline();
}

void
VideoRtpSession::stopSender(bool forceStopSocket)
{
    // Concurrency protection must be done by caller.

    JAMI_LOG("[{}] Stop video RTP sender: input [{}] - muted [{}]",
             fmt::ptr(this),
             conference_ ? "Video Mixer" : input_,
             send_.hold ? "YES" : "NO");

    if (sender_) {
        if (videoLocal_)
            videoLocal_->detach(sender_.get());
        if (videoMixer_)
            videoMixer_->detach(sender_.get());
        std::lock_guard lk(senderMutex_);
        sender_.reset();
        senderGeneration_.fetch_add(1, std::memory_order_release);
    }

    if (socketPair_) {
        bool const isReceivingVideo = receive_.enabled && !receive_.hold;
        if (forceStopSocket || !isReceivingVideo) {
            socketPair_->stopSendOp();
            socketPair_->setReadBlockingMode(false);
        }
    }
}

void
VideoRtpSession::startReceiver()
{
    // Concurrency protection must be done by caller.

    JAMI_LOG("[{}] Starting receiver", fmt::ptr(this));

    if (receive_.enabled and not receive_.hold) {
        if (receiveThread_)
            JAMI_WARNING("[{}] Already has a receiver, restarting", fmt::ptr(this));
        receiveThread_.reset(new VideoReceiveThread(callId_, !conference_, receive_.receiving_sdp, mtu_));

        // ensure that start has been called
        if (not socketPair_)
            return;

        // XXX keyframe requests can timeout if unanswered
        receiveThread_->addIOContext(*socketPair_);
        receiveThread_->setSuccessfulSetupCb(onSuccessfulSetup_);
        receiveThread_->setSetupFailureCb([w = weak_from_this()](const std::string& reason) {
            if (auto session = w.lock())
                session->reportStartupFailure(reason);
        });
        receiveThread_->setRequestKeyFrameCallback([this]() { requestPeerKeyframe(); });
        receiveThread_->setRotation(rotation_.load());
        if (videoMixer_ and conference_) {
            // Note, this should be managed differently, this is a bit hacky
            auto audioId = streamId_;
            string_replace(audioId, "video", "audio");
            auto activeStream = videoMixer_->verifyActive(audioId);
            videoMixer_->removeAudioOnlySource(callId_, audioId);
            if (activeStream)
                videoMixer_->setActiveStream(streamId_);
        }
        receiveThread_->setRecorderCallback([w = weak_from_this()](const MediaStream& ms) {
            asio::post(*Manager::instance().ioContext(), [w = std::move(w), ms]() {
                if (auto shared = w.lock())
                    shared->attachRemoteRecorder(ms);
            });
        });

        socketPair_->setReadBlockingMode(true);
        // Started last: setup() reads the callbacks above from the receiver's
        // own thread, so they must all be in place before it can run.
        receiveThread_->startLoop();
    } else {
        JAMI_LOG("[{}] Video receiver disabled", fmt::ptr(this));
        if (videoMixer_ and conference_) {
            // Note, this should be managed differently, this is a bit hacky
            auto audioId_ = streamId_;
            string_replace(audioId_, "video", "audio");
            if (receiveThread_) {
                auto activeStream = videoMixer_->verifyActive(streamId_);
                videoMixer_->addAudioOnlySource(callId_, audioId_);
                receiveThread_->detach(videoMixer_.get());
                if (activeStream)
                    videoMixer_->setActiveStream(audioId_);
            } else {
                // Add audio-only source when video is disabled or muted.
                // Called after ICE negotiation, when peers can properly create video sinks.
                if (not receive_.enabled or receive_.hold) {
                    videoMixer_->addAudioOnlySource(callId_, audioId_);
                }
            }
        }
    }
}

void
VideoRtpSession::stopReceiver(bool forceStopSocket)
{
    // Concurrency protection must be done by caller.

    JAMI_LOG("[{}] Stopping receiver", fmt::ptr(this));

    if (not receiveThread_)
        return;

    if (videoMixer_) {
        auto activeStream = videoMixer_->verifyActive(streamId_);
        auto audioId = streamId_;
        string_replace(audioId, "video", "audio");
        videoMixer_->addAudioOnlySource(callId_, audioId);
        receiveThread_->detach(videoMixer_.get());
        if (activeStream)
            videoMixer_->setActiveStream(audioId);
    }

    // We need to disable the read operation, otherwise the
    // receiver thread will block since the peer stopped sending
    // RTP packets.
    bool const isSendingVideo = send_.enabled && !send_.hold;
    if (socketPair_) {
        if (forceStopSocket || !isSendingVideo) {
            socketPair_->setReadBlockingMode(false);
            socketPair_->stopSendOp();
        }
    }

    if (recorder_) {
        auto ms = receiveThread_->getInfo();
        if (auto* ob = recorder_->getStream(ms.name)) {
            receiveThread_->detach(ob);
            recorder_->removeStream(ms);
        }
    }

    if (forceStopSocket || !isSendingVideo)
        receiveThread_->stopLoop();
    receiveThread_->stopSink();
}

void
VideoRtpSession::start(std::unique_ptr<dhtnet::IceSocket> rtp_sock, std::unique_ptr<dhtnet::IceSocket> rtcp_sock)
{
    startupFailed_.store(false);
    dtlsAbort_->store(false);
    std::lock_guard lock(mutex_);
    srtpInstalled_ = false;
    dtlsAbort_->store(false);

    if (not send_.enabled and not receive_.enabled) {
        stop();
        return;
    }

    try {
        bool hasDtlsSrtp = false;
        DtlsSrtpContext dtlsSrtp {};
        const auto rtcpMux = isRtcpMuxNegotiated();

        if (bundleSocketContext_) {
            if (send_.key_exchange == KeyExchangeProtocol::DTLS && receive_.key_exchange == KeyExchangeProtocol::DTLS) {
                dtlsSrtp = getDtlsSrtpContext(nullptr);
                hasDtlsSrtp = true;
            }
            socketPair_.reset(new SocketPair(bundleSocketContext_, rtcpMux, bundleRtpPayloadType_));
            socketPair_->setDefaultRemoteAddresses(send_.addr, getRemoteRtcpAddr());
        } else if (rtp_sock) {
            if (send_.addr) {
                rtp_sock->setDefaultRemoteAddress(send_.addr);
            }

            auto rtcpAddr = getRemoteRtcpAddr();
            if (rtcp_sock and rtcpAddr) {
                rtcp_sock->setDefaultRemoteAddress(rtcpAddr);
            }

            if (send_.key_exchange == KeyExchangeProtocol::DTLS && receive_.key_exchange == KeyExchangeProtocol::DTLS) {
                dtlsSrtp = getDtlsSrtpContext(rtp_sock.get());
                hasDtlsSrtp = true;
            }
            socketPair_.reset(new SocketPair(std::move(rtp_sock), std::move(rtcp_sock), rtcpMux));
        } else {
            if (send_.key_exchange == KeyExchangeProtocol::DTLS || receive_.key_exchange == KeyExchangeProtocol::DTLS)
                throw std::runtime_error("DTLS-SRTP currently requires ICE media sockets");

            socketPair_.reset(
                new SocketPair(send_.addr, getRemoteRtcpAddr(), receive_.addr.getPort(), getLocalRtcpPort(), rtcpMux));
        }

        last_REMB_inc_ = clock::now();
        last_REMB_dec_ = clock::now();

        socketPair_->setRtpDelayCallback([&](int gradient, int deltaT) { delayMonitor(gradient, deltaT); });
        configureBundleSocketPair();

        if (hasDtlsSrtp) {
            socketPair_->createSRTP(dtlsSrtp.suite.c_str(),
                                    dtlsSrtp.outboundKeyInfo.c_str(),
                                    dtlsSrtp.suite.c_str(),
                                    dtlsSrtp.inboundKeyInfo.c_str());
            srtpInstalled_ = true;
            // WebRTC endpoints require SRTCP (RFC 5764); legacy SDES peers
            // exchange plaintext RTCP.
            socketPair_->setRtcpProtection(true);
        } else if (send_.crypto and receive_.crypto) {
            socketPair_->createSRTP(receive_.crypto.getCryptoSuite().c_str(),
                                    receive_.crypto.getSrtpKeyInfo().c_str(),
                                    send_.crypto.getCryptoSuite().c_str(),
                                    send_.crypto.getSrtpKeyInfo().c_str());
            srtpInstalled_ = true;
        }
    } catch (const std::runtime_error& e) {
        JAMI_ERROR("[{}] Socket creation failed: {}", fmt::ptr(this), e.what());
        reportStartupFailure(fmt::format("Video transport setup failed: {}", e.what()));
        return;
    }

    try {
        startReceiver();
        startSender();

        if (conference_) {
            if (send_.enabled and not send_.hold) {
                setupConferenceVideoPipeline(*conference_, Direction::SEND);
            }
            if (receive_.enabled and not receive_.hold) {
                setupConferenceVideoPipeline(*conference_, Direction::RECV);
            }
        } else {
            setupVideoPipeline();
        }
    } catch (const std::exception& e) {
        reportStartupFailure(fmt::format("Video RTP startup failed: {}", e.what()));
        throw;
    }
}

bool
VideoRtpSession::isRtpReady(bool expectSender, bool expectReceiver)
{
    std::lock_guard lock(mutex_);
    return !startupFailed_.load() && socketPair_ && srtpInstalled_ && dtlsSrtpSession_
           && (expectSender || expectReceiver) && (!expectSender || sender_) && (!expectReceiver || receiveThread_);
}

void
VideoRtpSession::stop()
{
    std::shared_ptr<Conference> previousOwner;
    // Release a start() still blocked on a DTLS-SRTP handshake before asking for
    // the mutex it holds, otherwise stopping waits out the handshake timeout.
    dtlsAbort_->store(true);
    std::lock_guard lock(mutex_);
    srtpInstalled_ = false;

    if (conferenceOwner_)
        exitConferenceLocked(previousOwner);
    stopSender(true);
    stopReceiver(true);
    receiveThread_.reset();

    if (socketPair_)
        socketPair_->interrupt();

    rtcpCheckerThread_.join();

    // reset default video quality if exist
    {
        std::lock_guard lk(senderMutex_);
        senderGeneration_.fetch_add(1, std::memory_order_release);
        if (videoBitrateInfo_.videoQualityCurrent != SystemCodecInfo::DEFAULT_NO_QUALITY)
            videoBitrateInfo_.videoQualityCurrent = SystemCodecInfo::DEFAULT_CODEC_QUALITY;

        videoBitrateInfo_.videoBitrateCurrent = SystemCodecInfo::DEFAULT_VIDEO_BITRATE;
        resetBitrateSeedLocked();
    }

    socketPair_.reset();
    {
        std::lock_guard lk(senderMutex_);
        videoLocal_.reset();
    }
}

void
VideoRtpSession::setMuted(bool mute, Direction dir)
{
    std::lock_guard lock(mutex_);

    // Sender
    if (dir == Direction::SEND) {
        if (send_.hold == mute) {
            JAMI_LOG("[{}] Local already {}", fmt::ptr(this), mute ? "muted" : "un-muted");
            return;
        }

        if ((send_.hold = mute)) {
            if (videoLocal_) {
                auto ms = videoLocal_->getInfo();
                if (auto* ob = recorder_->getStream(ms.name)) {
                    videoLocal_->detach(ob);
                    recorder_->removeStream(ms);
                }
            }
            stopSender();
        } else {
            restartSender();
        }
        return;
    }

    // Receiver
    if (receive_.hold == mute) {
        JAMI_LOG("[{}] Remote already {}", fmt::ptr(this), mute ? "muted" : "un-muted");
        return;
    }

    if ((receive_.hold = mute)) {
        if (receiveThread_) {
            auto ms = receiveThread_->getInfo();
            if (auto* ob = recorder_->getStream(ms.name)) {
                receiveThread_->detach(ob);
                recorder_->removeStream(ms);
            }
        }
        stopReceiver();
    } else {
        startReceiver();
        if (conference_ and not receive_.hold) {
            setupConferenceVideoPipeline(*conference_, Direction::RECV);
        }
    }
}

void
VideoRtpSession::forceKeyFrame()
{
    std::lock_guard lock(mutex_);
#if __ANDROID__
    if (!videoMixer_) {
        if (videoLocal_)
            emitSignal<libjami::VideoSignal::RequestKeyFrame>(videoLocal_->getName());
        return;
    }
#endif
    std::lock_guard lk(senderMutex_);
    if (sender_)
        sender_->forceKeyFrame();
}

void
VideoRtpSession::setRotation(int rotation)
{
    rotation_.store(rotation);
    if (receiveThread_)
        receiveThread_->setRotation(rotation);
}

void
VideoRtpSession::setupVideoPipeline()
{
    if (sender_) {
        if (videoLocal_) {
            JAMI_LOG("[{}] Setup video pipeline on local capture device", fmt::ptr(this));
            videoLocal_->attach(sender_.get());
        }
    } else {
        std::lock_guard lk(senderMutex_);
        videoLocal_.reset();
    }
}

void
VideoRtpSession::setupConferenceVideoPipeline(Conference& conference, Direction dir)
{
    if (dir == Direction::SEND) {
        JAMI_DEBUG("[conf:{}] Setup video sender pipeline for call {}", conference.getConfId(), callId_);
        videoMixer_ = conference.getVideoMixer();
        {
            std::lock_guard lk(senderMutex_);
            hasVideoMixer_ = videoMixer_ != nullptr;
        }
        if (sender_) {
            // Swap sender from local video to conference video mixer
            if (videoLocal_)
                videoLocal_->detach(sender_.get());
            if (videoMixer_)
                videoMixer_->attach(sender_.get());
        } else {
            JAMI_WARNING("[{}] no sender", fmt::ptr(this));
        }
    } else {
        JAMI_DEBUG("[conf:{}] Setup video receiver pipeline for call {}", conference.getConfId(), callId_);
        if (receiveThread_) {
            receiveThread_->stopSink();
            if (videoMixer_)
                videoMixer_->attachVideo(receiveThread_.get(), callId_, streamId_);
        } else {
            JAMI_WARNING("[{}] no receiver", fmt::ptr(this));
        }
    }
}

bool
VideoRtpSession::prepareConference(const std::shared_ptr<Conference>& conference)
{
    if (!conference)
        return false;

    std::shared_ptr<Conference> previousOwner;
    std::lock_guard lock(mutex_);
    if (socketPair_ || sender_ || receiveThread_)
        return false;

    if (!conference->getVideoMixer())
        return false;

    if (conference_ != conference.get())
        enterConferenceLocked(*conference, previousOwner);
    conferenceOwner_ = conference;
    conferenceSourceRequired_ = true;
    return true;
}

void
VideoRtpSession::enterConference(Conference& conference)
{
    std::shared_ptr<Conference> previousOwner;
    std::lock_guard lock(mutex_);
    enterConferenceLocked(conference, previousOwner);
}

void
VideoRtpSession::enterConferenceLocked(Conference& conference, std::shared_ptr<Conference>& previousOwner)
{
    if (conference_ == &conference && conferenceOwner_)
        return;

    exitConferenceLocked(previousOwner);

    conference_ = &conference;
    videoMixer_ = conference.getVideoMixer();
    {
        std::lock_guard lk(senderMutex_);
        hasVideoMixer_ = videoMixer_ != nullptr;
        resetBitrateSeedLocked();
    }
    JAMI_DEBUG("[conf:{}] Entering conference", conference.getConfId());

    if (send_.enabled or receiveThread_) {
        // Restart encoder with conference parameter ON in order to unlink HW encoder
        // from HW decoder.
        restartSender();
        if (conference_) {
            setupConferenceVideoPipeline(conference, Direction::RECV);
        }
    }
}

void
VideoRtpSession::exitConference()
{
    std::shared_ptr<Conference> previousOwner;
    std::lock_guard lock(mutex_);
    exitConferenceLocked(previousOwner);
}

void
VideoRtpSession::exitConferenceLocked(std::shared_ptr<Conference>& previousOwner)
{
    previousOwner = std::move(conferenceOwner_);
    if (!conference_)
        return;

    JAMI_DEBUG("[conf:{}] Exiting conference", conference_->getConfId());

    if (videoMixer_) {
        if (sender_)
            videoMixer_->detach(sender_.get());

        if (receiveThread_) {
            auto activeStream = videoMixer_->verifyActive(streamId_);
            videoMixer_->detachVideo(receiveThread_.get());
            receiveThread_->startSink();
            if (activeStream)
                videoMixer_->setActiveStream(streamId_);
        }

        videoMixer_.reset();
    }

    conference_ = nullptr;
    std::lock_guard lk(senderMutex_);
    hasVideoMixer_ = false;
    resetBitrateSeedLocked();
}

bool
VideoRtpSession::check_RCTP_Info_RR(RTCPInfo& rtcpi)
{
    auto rtcpInfoVect = socketPair_->getRtcpRR();
    unsigned totalLost = 0;
    unsigned totalJitter = 0;
    unsigned nbDropNotNull = 0;
    auto vectSize = rtcpInfoVect.size();

    if (vectSize != 0) {
        for (const auto& it : rtcpInfoVect) {
            if (it.fraction_lost != 0) // Exclude null drop
                nbDropNotNull++;
            totalLost += it.fraction_lost;
            totalJitter += ntohl(it.jitter);
        }
        rtcpi.packetLoss = nbDropNotNull ? static_cast<float>((100 * totalLost) / (256.0 * nbDropNotNull)) : 0;
        // Jitter is expressed in timestamp unit -> convert to milliseconds
        // https://stackoverflow.com/questions/51956520/convert-jitter-from-rtp-timestamp-unit-to-millisseconds
        rtcpi.jitter = static_cast<unsigned int>(
            (static_cast<float>(totalJitter) / static_cast<float>(vectSize) / 90000.0f) * 1000.0f);
        rtcpi.nb_sample = vectSize;
        rtcpi.latency = static_cast<float>(socketPair_->getLastLatency());
        return true;
    }
    return false;
}

bool
VideoRtpSession::check_RCTP_Info_REMB(uint64_t* br)
{
    auto rtcpInfoVect = socketPair_->getRtcpREMB();

    if (!rtcpInfoVect.empty()) {
        auto pkt = rtcpInfoVect.back();
        auto bitrateBps = cc->parseREMB(pkt);
        if (bitrateBps) {
            *br = bitrateBps;
            return true;
        }
    }
    return false;
}

bool
VideoRtpSession::check_RTCP_Info_TCC(uint64_t* br, RTCPInfo& rtcpi)
{
    socketPair_->setTransportCcBitrate(uint64_t(videoBitrateInfo_.videoBitrateCurrent) * BITS_PER_KILOBIT,
                                       uint64_t(videoBitrateInfo_.videoBitrateMin) * BITS_PER_KILOBIT,
                                       uint64_t(sendBitrateMax()) * BITS_PER_KILOBIT);
    const auto share = socketPair_->getTransportCcBandwidthShare();
    if (!share)
        return false;

    const auto* estimate = &share->estimate;
    *br = clampVideoBitrateBps(share->targetBitrateBps);
    JAMI_DEBUG("[BandwidthAdapt][TCC] target={} Kbps ack={} Kbps sent={} Kbps confidence={:.2f} feedbackAge={} us "
               "loss={:.2f}% lossType={} delay={} us queue={} us received={} lost={} feedback={} "
               "missingFeedback={} reorderedFeedback={} missingHistory={} probe={} probeTarget={} Kbps "
               "probeDuration={} us probeObserved={} us probeMinPackets={} validatedProbe={} probeSucceeded={} "
               "failedProbes={} action={} "
               "mode={} reason={}",
               *br / BITS_PER_KILOBIT,
               estimate->acknowledgedBitrateBps / BITS_PER_KILOBIT,
               estimate->sentBitrateBps / BITS_PER_KILOBIT,
               estimate->confidence,
               estimate->feedbackAgeUs,
               estimate->packetLossRatio * 100.0,
               transportCcLossTypeName(estimate->lossType),
               estimate->delayTrendUs,
               estimate->queueDelayUs,
               estimate->receivedPackets,
               estimate->lostPackets,
               transportCcFeedbackStateName(estimate->feedbackState),
               estimate->missingFeedbackReports,
               estimate->reorderedFeedbackReports,
               estimate->missingSendHistoryPackets,
               estimate->probeClusterId,
               estimate->probeTargetBitrateBps / BITS_PER_KILOBIT,
               estimate->probeDurationUs,
               estimate->probeObservedDurationUs,
               estimate->probeMinPackets,
               estimate->validatedProbeClusterId,
               estimate->probeSucceeded,
               estimate->failedProbeClusters,
               transportCcStateName(estimate->state),
               transportCcEstimatorStateName(estimate->estimatorState),
               transportCcReasonName(estimate->reason));
    rtcpi.packetLoss = static_cast<float>(estimate->packetLossRatio * 100.0);
    rtcpi.jitter = 0;
    rtcpi.nb_sample = estimate->receivedPackets;
    rtcpi.latency = static_cast<float>(socketPair_->getLastLatency());
    emitMediaQualityState(*estimate, *br);
    return true;
}

void
VideoRtpSession::emitMediaQualityState(const TransportCcControllerEstimate& estimate, uint64_t targetBitrateBps) const
{
    std::map<std::string, std::string> state {
        {"callId", callId_},
        {"streamId", streamId_},
        {"mediaType", "video"},
        {"controller", "transport-cc"},
        {"targetBitrateBps", std::to_string(targetBitrateBps)},
        {"targetBitrateKbps", std::to_string(targetBitrateBps / BITS_PER_KILOBIT)},
        {"estimatedTargetBitrateBps", std::to_string(estimate.targetBitrateBps)},
        {"currentBitrateKbps", std::to_string(videoBitrateInfo_.videoBitrateCurrent)},
        {"minBitrateKbps", std::to_string(videoBitrateInfo_.videoBitrateMin)},
        {"maxBitrateKbps", std::to_string(sendBitrateMax())},
        {"acknowledgedBitrateBps", std::to_string(estimate.acknowledgedBitrateBps)},
        {"sentBitrateBps", std::to_string(estimate.sentBitrateBps)},
        {"packetLossRatio", std::to_string(estimate.packetLossRatio)},
        {"receivedPackets", std::to_string(estimate.receivedPackets)},
        {"lostPackets", std::to_string(estimate.lostPackets)},
        {"delayTrendUs", std::to_string(estimate.delayTrendUs)},
        {"queueDelayUs", std::to_string(estimate.queueDelayUs)},
        {"confidence", std::to_string(estimate.confidence)},
        {"feedbackAgeUs", std::to_string(estimate.feedbackAgeUs)},
        {"missingFeedbackReports", std::to_string(estimate.missingFeedbackReports)},
        {"reorderedFeedbackReports", std::to_string(estimate.reorderedFeedbackReports)},
        {"missingSendHistoryPackets", std::to_string(estimate.missingSendHistoryPackets)},
        {"probeClusterId", std::to_string(estimate.probeClusterId)},
        {"probeTargetBitrateBps", std::to_string(estimate.probeTargetBitrateBps)},
        {"validatedProbeClusterId", std::to_string(estimate.validatedProbeClusterId)},
        {"probeResultValid", estimate.probeResultValid ? TRUE_STR : FALSE_STR},
        {"probeSucceeded", estimate.probeSucceeded ? TRUE_STR : FALSE_STR},
        {"failedProbeClusters", std::to_string(estimate.failedProbeClusters)},
        {"bandwidthState", transportCcStateName(estimate.state)},
        {"estimatorState", transportCcEstimatorStateName(estimate.estimatorState)},
        {"reason", transportCcReasonName(estimate.reason)},
        {"lossType", transportCcLossTypeName(estimate.lossType)},
        {"feedbackState", transportCcFeedbackStateName(estimate.feedbackState)},
    };
    emitSignal<libjami::VideoSignal::MediaQualityChanged>(callId_, streamId_, state);
}

void
VideoRtpSession::adaptQualityAndBitrate()
{
    setupVideoBitrateInfo();

    uint64_t br;
    RTCPInfo rtcpi {};
    if (check_RTCP_Info_TCC(&br, rtcpi)) {
        lastTransportCcEstimate_ = clock::now();
        applyAbsoluteBitrate(br);
    }
    if (withinInterval(clock::now(), lastTransportCcEstimate_, EXPIRY_TIME_RTCP)) {
        socketPair_->getRtcpREMB();
        socketPair_->getRtcpRR();
        return;
    }

    if (check_RCTP_Info_REMB(&br)) {
        processRembFeedback(br);
    }

    if (check_RCTP_Info_RR(rtcpi)) {
        dropProcessing(&rtcpi);
    }
}

void
VideoRtpSession::dropProcessing(RTCPInfo* rtcpi)
{
    // If bitrate has changed, let time to receive fresh RTCP packets
    auto now = clock::now();
    auto restartTimer = now - lastMediaRestart_;
    if (restartTimer < DELAY_AFTER_RESTART) {
        return;
    }
#ifndef __ANDROID__
    // Do nothing if jitter is more than 1 second
    if (rtcpi->jitter > 1000) {
        return;
    }
#endif
    auto pondLoss = getPonderateLoss(rtcpi->packetLoss);
    unsigned oldBitrate = 0;
    {
        std::lock_guard lk(senderMutex_);
        oldBitrate = videoBitrateInfo_.videoBitrateCurrent;
    }
    int newBitrate = static_cast<int>(oldBitrate);

    // Fill histoLoss and histoJitter_ with samples
    if (restartTimer < DELAY_AFTER_RESTART + std::chrono::seconds(1)) {
        return;
    } else {
        // If ponderate drops are inferior to 10% that mean drop are not from congestion but from
        // network...
        // ... we can increase
        if (pondLoss >= 5.0f && rtcpi->packetLoss > 0.0f) {
            newBitrate = static_cast<int>(std::lround(newBitrate * (1.0f - rtcpi->packetLoss / 150.0f)));
            histoLoss_.clear();
            lastMediaRestart_ = now;
            JAMI_LOG("[BandwidthAdapt] Detected transmission bandwidth overuse, decrease bitrate from {} Kbps to {} "
                     "Kbps, ratio {} (ponderate loss: {}%, packet loss rate: {}%)",
                     oldBitrate,
                     newBitrate,
                     (float) newBitrate / oldBitrate,
                     pondLoss,
                     rtcpi->packetLoss);
        }
    }

    setNewBitrate(newBitrate);
}

void
VideoRtpSession::processRembFeedback(uint64_t bitrateBps)
{
    const auto legacyMode = legacyRembEnabled_.load() && !(send_.rtcp_fb_goog_remb && receive_.rtcp_fb_goog_remb);
    const auto legacyCommand = legacyRembCommand(bitrateBps, legacyMode);
    if (legacyCommand != LegacyRembCommand::NONE) {
        unsigned newBitrate = 0;
        time_point prevDecrease {};
        {
            std::lock_guard lk(senderMutex_);
            newBitrate = videoBitrateInfo_.videoBitrateCurrent;
            prevDecrease = lastBitrateDecrease;
        }
        if (legacyCommand == LegacyRembCommand::DECREASE) {
            newBitrate = static_cast<unsigned>(std::lround(newBitrate * 0.85f));
        } else {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - prevDecrease);
            const auto increase = std::min(static_cast<float>(elapsed.count()) / 600000.0f + 1.0f, 1.05f);
            newBitrate = static_cast<unsigned>(std::lround(newBitrate * increase));
        }
        setNewBitrate(newBitrate);
        return;
    }

    applyAbsoluteBitrate(bitrateBps);
}

void
VideoRtpSession::applyAbsoluteBitrate(uint64_t bitrateBps)
{
    if (bitrateBps == 0)
        return;

    const auto bitrateKbps = (bitrateBps + BITS_PER_KILOBIT - 1) / BITS_PER_KILOBIT;
    const auto newBitrate = static_cast<unsigned>(std::min<uint64_t>(bitrateKbps, std::numeric_limits<unsigned>::max()));

    setNewBitrate(newBitrate);
}

unsigned
VideoRtpSession::sendBitrateMax() const
{
    std::lock_guard lk(senderMutex_);
    return sendBitrateMaxLocked();
}

unsigned
VideoRtpSession::sendBitrateMaxLocked() const
{
    const auto max = videoBitrateInfo_.videoBitrateMax;
    if (not bitrateSeeded_ or hasVideoMixer_ or isScreenSharing_)
        return max;

    const auto limit = std::find_if(SEND_BITRATE_LIMITS.begin(), SEND_BITRATE_LIMITS.end(), [this](const auto& l) {
        return seededPixels_ <= l.maxPixels;
    });
    if (limit == SEND_BITRATE_LIMITS.end())
        return max;

    const auto frameRateScale = std::max(1.0, sendFrameRate_ / SEND_BITRATE_LIMITS_FRAME_RATE);
    return std::min(max, static_cast<unsigned>(limit->kbps * frameRateScale));
}

uint64_t
VideoRtpSession::clampVideoBitrateBps(uint64_t bitrateBps) const
{
    uint64_t minBitrateBps = 0;
    uint64_t maxBitrateBps = 0;
    {
        std::lock_guard lk(senderMutex_);
        minBitrateBps = uint64_t(videoBitrateInfo_.videoBitrateMin) * BITS_PER_KILOBIT;
        maxBitrateBps = uint64_t(videoBitrateInfo_.videoBitrateMax) * BITS_PER_KILOBIT;
    }

    if (minBitrateBps && bitrateBps < minBitrateBps)
        bitrateBps = minBitrateBps;
    if (maxBitrateBps && bitrateBps > maxBitrateBps)
        bitrateBps = maxBitrateBps;
    return bitrateBps;
}

void
VideoRtpSession::sendReceiverEstimatedMaxBitrate(uint64_t bitrateBps)
{
    if (!socketPair_)
        return;

    const auto remoteSsrc = socketPair_->getRemoteSsrc();
    if (!remoteSsrc)
        return;

    const auto senderSsrc = socketPair_->getLocalSsrc().value_or(0);
    auto packet = cc->createREMB(bitrateBps, senderSsrc, {*remoteSsrc});
    if (packet.empty())
        return;

    socketPair_->writeRtcpData(packet.data(), static_cast<int>(packet.size()));
}

void
VideoRtpSession::setNewBitrate(unsigned int newBR)
{
    bool changed = false;
    {
        std::lock_guard lk(senderMutex_);
        newBR = std::max(newBR, videoBitrateInfo_.videoBitrateMin);
        newBR = std::min(newBR, sendBitrateMaxLocked());
        if (newBR < videoBitrateInfo_.videoBitrateCurrent)
            lastBitrateDecrease = clock::now();
        if (videoBitrateInfo_.videoBitrateCurrent != newBR) {
            videoBitrateInfo_.videoBitrateCurrent = newBR;
            changed = true;
        }
    }
    if (socketPair_)
        socketPair_->setRtpPacingBitrate(uint64_t(newBR * PACING_RATE_MULTIPLIER) * BITS_PER_KILOBIT);

    if (changed) {
#if __ANDROID__
        std::shared_ptr<VideoInput> inputDevice;
        {
            std::lock_guard lk(senderMutex_);
            inputDevice = std::dynamic_pointer_cast<VideoInput>(videoLocal_);
        }
        if (inputDevice)
            emitSignal<libjami::VideoSignal::SetBitrate>(inputDevice->getConfig().name, (int) newBR);
#endif

        bool hasSender = false;
        int ret = -1;
        uint64_t generation = 0;
        {
            std::lock_guard lk(senderMutex_);
            if (sender_) {
                hasSender = true;
                generation = senderGeneration_.load(std::memory_order_acquire);
                ret = sender_->setBitrate(newBR);
            }
        }
        if (!hasSender) {
            JAMI_ERROR("Fail to access the sender");
        } else if (ret == -1) {
            JAMI_ERROR("Fail to access the encoder");
        } else if (ret == 0 && !restartPending_.exchange(true, std::memory_order_acq_rel)) {
            asio::post(*Manager::instance().ioContext(), [w = weak_from_this(), generation]() {
                if (auto shared = w.lock()) {
                    shared->restartPending_.store(false, std::memory_order_release);
                    std::lock_guard lock(shared->mutex_);
                    if (shared->senderGeneration_.load(std::memory_order_acquire) == generation)
                        shared->restartSenderLocked();
                }
            });
        }
    }
}

void
VideoRtpSession::setupVideoBitrateInfo()
{
    auto codecVideo = std::static_pointer_cast<jami::SystemVideoCodecInfo>(send_.codec);
    const auto senderCount = conferenceSenderCount();
    std::lock_guard lk(senderMutex_);
    if (codecVideo) {
        // Once seeded, the current bitrate belongs to RTCP adaptation and the
        // maximum to the output resolution; only the bounds coming from the
        // codec configuration are refreshed here.
        const auto current = videoBitrateInfo_.videoBitrateCurrent;
        videoBitrateInfo_ = {
            codecVideo->bitrate,
            codecVideo->minBitrate,
            codecVideo->maxBitrate,
            codecVideo->quality,
            codecVideo->minQuality,
            codecVideo->maxQuality,
            videoBitrateInfo_.cptBitrateChecking,
            videoBitrateInfo_.maxBitrateChecking,
            videoBitrateInfo_.packetLostThreshold,
        };
        if (bitrateSeeded_) {
            videoBitrateInfo_.videoBitrateCurrent = current;
            videoBitrateInfo_.videoBitrateMax = uncappedVideoBitrateMax_;
        }
    } else {
        videoBitrateInfo_ = {0, 0, 0, 0, 0, 0, 0, MAX_ADAPTATIVE_BITRATE_ITERATION, PACKET_LOSS_THRESHOLD};
    }
    applyConferenceBitrateLimitLocked(senderCount);
}

size_t
VideoRtpSession::conferenceSenderCount() const
{
    if (!conference_)
        return 1;
    return std::max<size_t>(1, conference_->getSubCalls().size());
}

void
VideoRtpSession::applyConferenceBitrateLimitLocked(size_t senderCount)
{
    if (!conference_ || videoBitrateInfo_.videoBitrateMax == 0)
        return;

    // The encoder clamps at this limit, so initial sizing must use the same budget.
    const auto availableMax = std::min(videoBitrateInfo_.videoBitrateMax, SystemCodecInfo::DEFAULT_MAX_BITRATE);
    const auto maxPerSender = std::max<unsigned>(videoBitrateInfo_.videoBitrateMin, availableMax / senderCount);
    videoBitrateInfo_.videoBitrateMax = maxPerSender;
    videoBitrateInfo_.videoBitrateCurrent = std::min(videoBitrateInfo_.videoBitrateCurrent, maxPerSender);
}

void
VideoRtpSession::processRtcpChecker()
{
    auto codecVideo = std::static_pointer_cast<jami::SystemVideoCodecInfo>(send_.codec);
    if (codecVideo->isAutoQualityEnabled)
        adaptQualityAndBitrate();
    else
        socketPair_->clearTransportCcBitrate();
    sendTransportCcFeedback();

    auto waitInterval = std::chrono::duration_cast<std::chrono::milliseconds>(rtcp_checking_interval);
    if (shouldSendTransportCcFeedback())
        waitInterval = std::chrono::milliseconds(100);
    socketPair_->waitForRTCP(waitInterval);
}

void
VideoRtpSession::attachRemoteRecorder(const MediaStream& ms)
{
    std::lock_guard lock(mutex_);
    if (!recorder_ || !receiveThread_)
        return;
    if (auto* ob = recorder_->addStream(ms)) {
        receiveThread_->attach(ob);
    }
}

void
VideoRtpSession::attachLocalRecorder(const MediaStream& ms)
{
    std::lock_guard lock(mutex_);
    if (!recorder_ || !videoLocal_ || !Manager::instance().videoPreferences.getRecordPreview())
        return;
    if (auto* ob = recorder_->addStream(ms)) {
        videoLocal_->attach(ob);
    }
}

void
VideoRtpSession::initRecorder()
{
    std::lock_guard lock(mutex_);
    if (!recorder_)
        return;
    if (receiveThread_) {
        receiveThread_->setRecorderCallback([w = weak_from_this()](const MediaStream& ms) {
            asio::post(*Manager::instance().ioContext(), [w = std::move(w), ms]() {
                if (auto shared = w.lock())
                    shared->attachRemoteRecorder(ms);
            });
        });
    }
    if (videoLocal_ && !send_.hold) {
        videoLocal_->setRecorderCallback([w = weak_from_this()](const MediaStream& ms) {
            asio::post(*Manager::instance().ioContext(), [w = std::move(w), ms]() {
                if (auto shared = w.lock())
                    shared->attachLocalRecorder(ms);
            });
        });
    }
}

void
VideoRtpSession::deinitRecorder()
{
    std::lock_guard lock(mutex_);
    if (!recorder_)
        return;
    if (receiveThread_) {
        auto ms = receiveThread_->getInfo();
        if (auto* ob = recorder_->getStream(ms.name)) {
            receiveThread_->detach(ob);
            recorder_->removeStream(ms);
        }
    }
    if (videoLocal_) {
        auto ms = videoLocal_->getInfo();
        if (auto* ob = recorder_->getStream(ms.name)) {
            videoLocal_->detach(ob);
            recorder_->removeStream(ms);
        }
    }
}

void
VideoRtpSession::setChangeOrientationCallback(std::function<void(int)> cb)
{
    std::lock_guard lk(senderMutex_);
    changeOrientationCallback_ = std::move(cb);
    if (sender_)
        sender_->setChangeOrientationCallback(changeOrientationCallback_);
}

float
VideoRtpSession::getPonderateLoss(float lastLoss)
{
    float pond = 0.0f, pondLoss = 0.0f, totalPond = 0.0f;
    constexpr float coefficient_a = -1 / 100.0f;
    constexpr float coefficient_b = 100.0f;

    auto now = clock::now();

    histoLoss_.emplace_back(now, lastLoss);

    for (auto it = histoLoss_.begin(); it != histoLoss_.end();) {
        auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->first);

        // 1ms      -> 100%
        // 2000ms   -> 80%
        if (delay <= EXPIRY_TIME_RTCP) {
            if (it->second == 0.0f)
                pond = 20.0f; // Reduce weight of null drop
            else
                pond = std::min(static_cast<float>(delay.count()) * coefficient_a + coefficient_b, 100.0f);
            totalPond += pond;
            pondLoss += it->second * pond;
            ++it;
        } else
            it = histoLoss_.erase(it);
    }
    if (totalPond == 0)
        return 0.0f;

    return pondLoss / totalPond;
}

void
VideoRtpSession::delayMonitor(int gradient, int deltaT)
{
    const auto currentBitrateBps = uint64_t(videoBitrateInfo_.videoBitrateCurrent) * BITS_PER_KILOBIT;
    if (currentBitrateBps == 0)
        return;
    if (receiverEstimatedBitrateBps_ == 0)
        receiverEstimatedBitrateBps_ = clampVideoBitrateBps(currentBitrateBps);

    float estimation = cc->kalmanFilter(gradient);
    float thresh = cc->get_thresh();

    cc->update_thresh(estimation, deltaT);

    BandwidthUsage bwState = cc->get_bw_state(estimation, thresh);
    auto now = clock::now();

    if (bwState == BandwidthUsage::bwOverusing) {
        auto remb_timer_dec = now - last_REMB_dec_;
        if ((not remb_dec_cnt_) or (remb_timer_dec > DELAY_AFTER_REMB_DEC)) {
            last_REMB_dec_ = now;
            remb_dec_cnt_ = 0;
            remb_timer_dec = now - last_REMB_dec_;
        }

        // Limit REMB decrease to MAX_REMB_DEC every DELAY_AFTER_REMB_DEC ms
        if (remb_dec_cnt_ < MAX_REMB_DEC && remb_timer_dec < DELAY_AFTER_REMB_DEC) {
            remb_dec_cnt_++;
            JAMI_WARNING("[BandwidthAdapt] Detected reception bandwidth overuse");
            receiverEstimatedBitrateBps_ = clampVideoBitrateBps(
                static_cast<uint64_t>(std::lround(receiverEstimatedBitrateBps_ * REMB_DECREASE_RATIO)));
            sendReceiverEstimatedMaxBitrate(receiverEstimatedBitrateBps_);
            last_REMB_inc_ = clock::now();
        }
    } else if (bwState == BandwidthUsage::bwNormal) {
        auto remb_timer_inc = now - last_REMB_inc_;
        if (remb_timer_inc > DELAY_AFTER_REMB_INC) {
            receiverEstimatedBitrateBps_ = clampVideoBitrateBps(
                static_cast<uint64_t>(std::lround(receiverEstimatedBitrateBps_ * REMB_INCREASE_RATIO)));
            sendReceiverEstimatedMaxBitrate(receiverEstimatedBitrateBps_);
            last_REMB_inc_ = clock::now();
        }
    }
}
} // namespace video
} // namespace jami

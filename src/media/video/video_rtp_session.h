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

#include "media/rtp_session.h"
#include "media/media_device.h"

#include "media_stream.h"
#include "threadloop.h"

#include <atomic>
#include <functional>
#include <string>
#include <memory>

namespace jami {
namespace test {
class CongestionControlTest;
}

class CongestionControl;
class Conference;
class MediaRecorder;
struct TransportCcControllerEstimate;
} // namespace jami

namespace jami {
namespace video {

class VideoInput;
class VideoMixer;
class VideoSender;
class VideoReceiveThread;

struct RTCPInfo
{
    float packetLoss;
    unsigned int jitter;
    unsigned int nb_sample;
    float latency;
};

struct VideoBitrateInfo
{
    unsigned videoBitrateCurrent;
    unsigned videoBitrateMin;
    unsigned videoBitrateMax;
    unsigned videoQualityCurrent;
    unsigned videoQualityMin;
    unsigned videoQualityMax;
    unsigned cptBitrateChecking;
    unsigned maxBitrateChecking;
    float packetLostThreshold;
};

class VideoRtpSession : public RtpSession, public std::enable_shared_from_this<VideoRtpSession>
{
public:
    using BaseType = RtpSession;

    /**
     * Return whether `last` marks an event within `interval` of `now`.
     * time_point::min() is the "never happened" sentinel: naive subtraction
     * from it overflows the duration representation and must not be treated
     * as a recent event.
     */
    static bool withinInterval(std::chrono::steady_clock::time_point now,
                               std::chrono::steady_clock::time_point last,
                               std::chrono::steady_clock::duration interval)
    {
        return last != std::chrono::steady_clock::time_point::min() && now - last < interval;
    }

    VideoRtpSession(const std::string& callId,
                    const std::string& streamId,
                    const DeviceParams& localVideoParams,
                    const std::shared_ptr<MediaRecorder>& rec);
    ~VideoRtpSession();

    void setRequestKeyFrameCallback(std::function<void(void)> cb);

    void updateMedia(const MediaDescription& send, const MediaDescription& receive) override;
    void setLegacyRembEnabled(bool enabled) { legacyRembEnabled_.store(enabled); }

    void start(std::unique_ptr<dhtnet::IceSocket> rtp_sock, std::unique_ptr<dhtnet::IceSocket> rtcp_sock) override;
    void restartSender() override;
    void stop() override;
    void setMuted(bool mute, Direction dir = Direction::SEND) override;

    // Later asynchronous decoder failures are reported by setStartupFailureCb.
    bool isRtpReady(bool expectSender, bool expectReceiver);

    /**
     * Set video orientation
     *
     * Send to the receive thread rotation to apply to the video (counterclockwise)
     *
     * @param rotation Rotation in degrees (counterclockwise)
     */
    void setRotation(int rotation);
    void forceKeyFrame();
    void bindMixer(VideoMixer* mixer);
    void unbindMixer();
    /**
     * Bind a conference mixer before starting RTP and retain the conference
     * until exitConference() or stop(), even if the host releases its own
     * reference. A prepared session must never fall back to local capture.
     * Returns false if RTP has already started or no mixer is available.
     */
    bool prepareConference(const std::shared_ptr<Conference>& conference);
    void enterConference(Conference& conference);
    void exitConference();

    void setChangeOrientationCallback(std::function<void(int)> cb);
    void initRecorder() override;
    void deinitRecorder() override;

    const VideoBitrateInfo& getVideoBitrateInfo();

    bool hasConference() { return conference_; }

    std::shared_ptr<VideoInput>& getVideoLocal() { return videoLocal_; }

    std::shared_ptr<VideoMixer>& getVideoMixer() { return videoMixer_; }

    std::shared_ptr<VideoReceiveThread>& getVideoReceive() { return receiveThread_; }

private:
    friend class test::CongestionControlTest;

    void enterConferenceLocked(Conference& conference, std::shared_ptr<Conference>& previousOwner);
    void exitConferenceLocked(std::shared_ptr<Conference>& previousOwner);
    void setupConferenceVideoPipeline(Conference& conference, Direction dir);
    void setupVideoPipeline();
    void startSender();
    void stopSender(bool forceStopSocket = false);
    void startReceiver();
    void stopReceiver(bool forceStopSocket = false);
    void seedVideoBitrate(unsigned pixels);
    using clock = std::chrono::steady_clock;
    using time_point = clock::time_point;

    /**
     * Ask the remote sender for a keyframe: over RTCP PLI when negotiated,
     * otherwise through the out-of-band keyframe request callback.
     */
    void requestPeerKeyframe();
    bool sendRtcpPli();
    void onKeyframeRequestReceived();
    void runAfterKeyframeInterval(time_point last,
                                  std::atomic_bool& pending,
                                  std::function<void(VideoRtpSession&)> action);

    DeviceParams localVideoParams_;

    std::unique_ptr<VideoSender> sender_;
    std::shared_ptr<VideoReceiveThread> receiveThread_;
    std::shared_ptr<Conference> conferenceOwner_;
    Conference* conference_ {nullptr};
    bool conferenceSourceRequired_ {false};
    std::shared_ptr<VideoMixer> videoMixer_;
    std::shared_ptr<VideoInput> videoLocal_;
    uint16_t initSeqVal_ = 0;
    // Seed once per output resolution, then let RTCP adaptation drive the bitrate.
    bool bitrateSeeded_ {false};
    unsigned seededPixels_ {0};
    unsigned seededCodecId_ {0};
    unsigned uncappedVideoBitrateMax_ {0};

    std::function<void(void)> requestKeyFrameCallback_;

    bool check_RCTP_Info_RR(RTCPInfo&);
    bool check_RCTP_Info_REMB(uint64_t*);
    bool check_RTCP_Info_TCC(uint64_t*, RTCPInfo&);
    void adaptQualityAndBitrate();
    void setupVideoBitrateInfo();
    size_t conferenceSenderCount() const;
    void applyConferenceBitrateLimit();
    void checkReceiver();
    float getPonderateLoss(float lastLoss);
    void delayMonitor(int gradient, int deltaT);
    void dropProcessing(RTCPInfo* rtcpi);
    void processRembFeedback(uint64_t bitrateBps);
    void applyAbsoluteBitrate(uint64_t bitrateBps);
    void setNewBitrate(unsigned int newBR);
    unsigned sendBitrateMax() const;
    uint64_t clampVideoBitrateBps(uint64_t bitrateBps) const;
    void sendReceiverEstimatedMaxBitrate(uint64_t bitrateBps);
    void emitMediaQualityState(const TransportCcControllerEstimate& estimate, uint64_t targetBitrateBps) const;

    // no packet loss can be calculated as no data in input
    static constexpr float NO_INFO_CALCULATED {-1.0};
    // bitrate and quality info struct
    VideoBitrateInfo videoBitrateInfo_;
    std::list<std::pair<time_point, float>> histoLoss_;

    // 5 tries in a row
    static constexpr unsigned MAX_ADAPTATIVE_BITRATE_ITERATION {5};
    // packet loss threshold
    static constexpr float PACKET_LOSS_THRESHOLD {1.0};

    InterruptedThreadLoop rtcpCheckerThread_;
    void processRtcpChecker();

    std::function<void(int)> changeOrientationCallback_;

    std::function<void(bool)> recordingStateCallback_;

    // interval in seconds between RTCP checkings
    std::chrono::seconds rtcp_checking_interval {4};

    time_point lastMediaRestart_ {time_point::min()};
    time_point last_REMB_inc_ {time_point::min()};
    time_point last_REMB_dec_ {time_point::min()};
    time_point lastBitrateDecrease {clock::now()};
    time_point lastTransportCcEstimate_ {time_point::min()};
    std::atomic<time_point> lastPliSent_ {time_point::min()};
    std::atomic<time_point> lastKeyframeRequestReceived_ {time_point::min()};
    std::atomic_bool pliPending_ {false};
    std::atomic_bool keyframePending_ {false};

    uint64_t receiverEstimatedBitrateBps_ {0};
    unsigned remb_dec_cnt_ {0};
    std::atomic_bool legacyRembEnabled_ {false};
    std::atomic_bool screenSharing_ {false};
    std::atomic_bool sendingVideo_ {false};

    std::unique_ptr<CongestionControl> cc;

    std::function<void(void)> cbKeyFrameRequest_;

    std::atomic<int> rotation_ {0};

    void attachRemoteRecorder(const MediaStream& ms);
    void attachLocalRecorder(const MediaStream& ms);
};

} // namespace video
} // namespace jami

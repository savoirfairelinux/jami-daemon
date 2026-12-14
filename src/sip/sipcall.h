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

#pragma once

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "call.h"
#include <dhtnet/ice_transport.h>
#include "media/media_codec.h" // for MediaType enum
#include "sip/sdp.h"

#include "media/rtp_session.h"
#ifdef ENABLE_VIDEO
#include "media/video/video_receive_thread.h"
#include "media/video/video_rtp_session.h"
#endif
#ifdef ENABLE_PLUGIN
#include "plugin/streamdata.h"
#endif
#include "noncopyable.h"

#include <asio/steady_timer.hpp>
#include <atomic>
#include <cstdint>
#include <memory>
#include <atomic>
#include <optional>

extern "C" {
#include <pjsip/sip_config.h>
struct pjsip_evsub;
struct pjsip_inv_session;
struct pjmedia_sdp_session;
struct pj_ice_sess_cand;
struct pjsip_rx_data;
}

namespace dhtnet {
class IceSocket;
namespace upnp {
class Controller;
}
} // namespace dhtnet

namespace dht {
namespace crypto {
struct Certificate;
struct PrivateKey;
} // namespace crypto
} // namespace dht

namespace jami {

namespace test {
class DtlsCallTest;
class RtcpMuxSdpTest;
}

class Sdp;
class SIPAccountBase;
class SipTransport;
class AudioRtpSession;

namespace test {
class HandoverTest;
}

using IceCandidate = pj_ice_sess_cand;

/**
 * @file sipcall.h
 * @brief SIPCall are SIP implementation of a normal Call
 */
class SIPCall : public Call
{
private:
    friend class test::DtlsCallTest;
    friend class test::RtcpMuxSdpTest;

    using clock = std::chrono::steady_clock;
    using time_point = clock::time_point;

    NON_COPYABLE(SIPCall);

public:
    static constexpr LinkType LINK_TYPE = LinkType::SIP;

    struct RtpStream
    {
        std::shared_ptr<RtpSession> rtpSession_ {};
        std::shared_ptr<MediaAttribute> mediaAttribute_ {};
        std::shared_ptr<MediaAttribute> remoteMediaAttribute_;
        std::unique_ptr<dhtnet::IceSocket> rtpSocket_;
        std::unique_ptr<dhtnet::IceSocket> rtcpSocket_;
    };

    /**
     * Destructor
     */
    ~SIPCall();

    /**
     * Constructor
     * @param id The call identifier
     * @param type The type of the call (incoming/outgoing)
     * @param mediaList A list of medias to include in the call
     * @throws std::runtime_error if native media requires DTLS and its identity cannot be loaded
     */
    SIPCall(const std::shared_ptr<SIPAccountBase>& account,
            const std::string& id,
            Call::CallType type,
            const std::vector<libjami::MediaMap>& mediaList,
            bool externalMediaConferenceAudio = false);

    // Inherited from Call class
    LinkType getLinkType() const override { return LINK_TYPE; }

    // Override of Call class
private:
    void merge(Call& call) override; // not public - only called by Call

public:
    void answer(const std::vector<libjami::MediaMap>& mediaList) override;
    void answerMediaChangeRequestWithExternalSdp(const std::string& sdp);

    /**
     * True when the call media is delegated to an external endpoint
     * (e.g. a WebRTC browser): the daemon performs the signaling but does
     * not run local ICE/RTP for the call media.
     */
    bool hasExternalMedia() const { return not externalSdp_.empty(); }
    const std::string& externalSdp() const { return externalSdp_; }

    /**
     * Report the raw remote SDP answer received on the wire for a call whose
     * media is delegated to an external endpoint. This must be the verbatim
     * peer answer: the pjmedia negotiator rewrites (and mangles) WebRTC codec
     * lines, so the external endpoint must be given the untouched SDP.
     */
    void reportExternalRemoteAnswer(std::string sdp);
    bool promoteExternalMedia(const std::string& requestId, const std::shared_ptr<Conference>& conference = {});
    std::string getExternalMediaPromotionState() const;
    bool cancelExternalMediaPromotion(const std::string& requestId);
    bool isNativeMediaReady() const;
    bool prepareExternalMediaConferenceVideo(const std::shared_ptr<Conference>& conference);
    bool requestExternalMediaDemotion(const std::string& requestId,
                                      const std::string& sdpOffer,
                                      const std::shared_ptr<Conference>& conference);
    bool completeExternalMediaDemotion(const std::string& requestId);
    bool usesExternalMediaConferenceAudio() const { return externalMediaConferenceAudio_; }

    bool checkMediaChangeRequest(const std::vector<libjami::MediaMap>& remoteMediaList) override;
    void handleMediaChangeRequest(const std::vector<libjami::MediaMap>& remoteMediaList) override;
    void answerMediaChangeRequest(const std::vector<libjami::MediaMap>& mediaList, bool isRemote = false) override;
    void hangup(int code) override;
    void refuse() override;
    void transfer(const std::string& to) override;
    bool attendedTransfer(const std::string& to) override;
    bool hold(OnReadyCb&& cb) override;
    bool resume(OnReadyCb&& cb) override;
    void switchInput(const std::string& resource = {}) override;
    void peerHungup() override;
    void carryingDTMFdigits(char code) override;
    bool requestMediaChange(const std::vector<libjami::MediaMap>& mediaList) override;
    std::vector<libjami::MediaMap> currentMediaList() const override;
    void sendTextMessage(const std::map<std::string, std::string>& messages, const std::string& from) override;
    void removeCall(int code = 0) override;
    void muteMedia(const std::string& mediaType, bool isMuted) override;
    std::vector<MediaAttribute> getMediaAttributeList() const override;
    std::map<std::string, bool> getAudioStreams() const override;
    std::map<std::string, bool> getRemoteAudioStreams() const override;
    void restartMediaSender() override;
    std::shared_ptr<SystemCodecInfo> getAudioCodec() const override;
    std::shared_ptr<SystemCodecInfo> getVideoCodec() const override;
    /**
     * Send device orientation through SIP INFO
     * @param streamIdx  The stream to rotate
     * @param rotation   Device orientation (0/90/180/270) (counterclockwise)
     */
    void setVideoOrientation(int streamIdx, int rotation) override;
    void sendKeyframe(int streamIdx = -1) override;
    bool isIceEnabled() const override;
    std::map<std::string, std::string> getDetails() const override;
    void enterConference(std::shared_ptr<Conference> conference) override;
    void exitConference() override;
#ifdef ENABLE_VIDEO
    std::mutex sinksMtx_;
    void createSinks(ConfInfo& infos) override;
    std::map<std::string, std::shared_ptr<video::SinkClient>> callSinksMap_ {};
    std::map<std::string, std::string> local2RemoteSinks_ {};
#endif
    bool hasVideo() const override;

    // TODO: cleanup this (used by conference + Call::getDetails() (and clients can use this))
    bool isCaptureDeviceMuted(const MediaType& mediaType) const override;
    bool isSrtpEnabled() const { return srtpEnabled_; }
    // End of override of Call class

    // Override of Recordable class
    bool toggleRecording() override;
    // End of override of Recordable class

    // Override PeerRecorder
    void peerRecording(bool state) override;
    void peerMuted(bool state, int streamIdx) override;
    void peerVoice(bool state) override;
    // end override PeerRecorder

    void monitor() const override;

    /**
     * Set peer's User-Agent found in the message header
     */
    void setPeerUaVersion(std::string_view ua);

    /**
     * Set peer's allowed methods
     */
    void setPeerAllowMethods(std::vector<std::string> methods);

    /**
     * Check if a SIP method is allowed by peer
     */
    bool isSipMethodAllowedByPeer(const std::string_view method) const;

    /**
     * Return the SDP's manager of this call
     */
    Sdp& getSDP() { return *sdp_; }

    // Implementation of events reported by SipVoipLink.
    /**
     * Call is in ringing state on peer's side
     */
    void onPeerRinging();
    /**
     * Peer answered the call
     */
    void onAnswered();
    /**
     * Called to report server/internal errors
     * @param code Optional SIP response code (see RFC3261)
     */
    void onFailure(int code = 0);
    /**
     * Peer answered busy
     */
    void onBusyHere();
    /**
     * Peer closed the connection
     */
    void onClosed();

    pj_status_t onReceiveReinvite(const pjmedia_sdp_session* offer, pjsip_rx_data* rdata);
    bool onReceiveOfferIn200OK(const pjmedia_sdp_session* offer);
    enum class RejectedSdp { OFFER, ANSWER, NO_NEGOTIATED_MEDIA };
    void rejectInviteSdp(pj_int32_t cseq, RejectedSdp kind) { rejectedInviteSdp_ = RejectedInviteSdp {cseq, kind}; }
    bool hasRejectedInviteSdp() const { return rejectedInviteSdp_.has_value(); }
    std::optional<RejectedSdp> rejectedInviteSdp(pj_int32_t cseq) const
    {
        if (rejectedInviteSdp_ && rejectedInviteSdp_->cseq == cseq)
            return rejectedInviteSdp_->kind;
        return std::nullopt;
    }

    /**
     * Called when the media negotiation (SDP offer/answer) has
     * completed.
     */
    void onMediaNegotiationComplete();
    void onInviteTransactionTerminated(int status);
    // End fo SiPVoipLink events

    const std::string& getContactHeader() const;

    void setSipTransport(const std::shared_ptr<SipTransport>& transport, const std::string& contactHdr = {});

    SipTransport* getTransport() { return sipTransport_.get(); }

    // Account of the peer authenticated by the SIP channel, empty without one.
    std::string getPeerAccountId() const;

    void setPeerHandoverSupported(bool supported) { peerSupportsHandover_.store(supported); }
    bool peerSupportsHandover() const { return peerSupportsHandover_.load(); }
    bool isRetiredSipTransport(const pjsip_transport* transport) const;
    // Handover requests filtered before dialog processing: stale re-INVITEs
    // get 491, malformed ones 400, and the caller answers recovery probes.
    enum class HandoverRequest { Pass, Probe, Stale, Invalid };
    static HandoverRequest classifyHandoverRequest(const pjsip_rx_data* rdata, bool caller, std::uint64_t generation);
    std::uint64_t recoveryGeneration() const { return recoveryGeneration_.load(); }
    bool isCurrentMediaNegotiation() const;
    void retryRecoveryOffer(std::uint64_t generation);

    bool beginCallRecovery(bool newNetwork = false);
    bool isRecovering() const
    {
        std::lock_guard lk {callMutex_};
        return recovering_;
    }
    bool needsNewSipChannel() const
    {
        std::lock_guard lk {callMutex_};
        return recovering_ and waitingForRecoveryChannel_;
    }
    std::optional<std::uint64_t> startRecoveryAttempt(bool force = false);
    bool finishRecoveryAttempt(std::uint64_t attempt);
    bool useRecoveredTransport(const std::shared_ptr<SipTransport>& transport,
                               const std::string& contact,
                               std::optional<std::uint64_t> attempt);
    // Caller only: move the dialog to the channel of the callee's recovery probe.
    void followPeerTransport(const std::shared_ptr<SipTransport>& transport, const std::string& contact,
                             std::uint64_t generation, std::uint64_t request);
    void onInviteTransactionEnded();

    void sendSIPInfo(std::string_view body, std::string_view subtype);

    void requestKeyframe(int streamIdx = -1);

    void updateRecState(bool state) override;

    std::shared_ptr<SIPAccountBase> getSIPAccount() const;

    bool remoteHasValidIceAttributes(const pjmedia_sdp_session* session = nullptr) const;
    void addLocalIceAttributes();

    std::shared_ptr<dhtnet::IceTransport> getIceMedia() const
    {
        std::lock_guard lk(transportMtx_);
        return reinvIceMedia_ ? reinvIceMedia_ : iceMedia_;
    };

    // Set ICE instance. Must be called only for sub-calls
    void setIceMedia(std::shared_ptr<dhtnet::IceTransport> ice, bool isReinvite = false);

    // Switch to re-invite ICE media if needed
    void switchToIceReinviteIfNeeded();

    /**
     * Setup ICE locally to answer to an ICE offer. The ICE session has
     * the controlled role (slave)
     */
    void setupIceResponse(bool isReinvite = false, bool withoutUpnpWait = false);

    void terminateSipSession(int status);

    /**
     * The invite session to be reused in case of transfer
     */
    struct InvSessionDeleter
    {
        void operator()(pjsip_inv_session*) const noexcept;
    };

#ifdef ENABLE_VIDEO
    void setRotation(int streamIdx, int rotation);
#endif
    // Get the list of current RTP sessions
    std::vector<std::shared_ptr<RtpSession>> getRtpSessionList(MediaType type = MediaType::MEDIA_ALL) const;
    static size_t getActiveMediaStreamCount(const std::vector<MediaAttribute>& mediaAttrList);
    void setActiveMediaStream(const std::string& accountUri,
                              const std::string& deviceId,
                              const std::string& streamId,
                              const bool& state);

    void setPeerRegisteredName(const std::string& name) { peerRegisteredName_ = name; }

    void setPeerUri(const std::string& peerUri) { peerUri_ = peerUri; }

    std::string_view peerUri() const { return peerUri_; }

    // Create a new ICE media session. If we already have an instance,
    // it will be destroyed first.
    bool createIceMediaTransport(bool isReinvite);

    // Initialize the ICE session.
    // The initialization is performed asynchronously, i.e, the instance
    // may not be ready to use when this method returns.
    bool initIceMediaTransport(bool master, std::optional<dhtnet::IceTransportOptions> options = std::nullopt);

    std::vector<std::string> getLocalIceCandidates(unsigned compId) const;

    void setInviteSession(pjsip_inv_session* inviteSession = nullptr);

    std::unique_ptr<pjsip_inv_session, InvSessionDeleter> inviteSession_;

    inline std::weak_ptr<const SIPCall> weak() const { return std::weak_ptr<const SIPCall>(shared()); }
    inline std::weak_ptr<SIPCall> weak() { return std::weak_ptr<SIPCall>(shared()); }
    /**
     * Announce to the client that medias are successfully negotiated
     */
    void reportMediaNegotiationStatus();

    const std::vector<RtpStream>& getRtpStreams() const { return rtpStreams_; }

private:
    friend class test::HandoverTest;

    void stopCallRecovery();
    void startRecoveryLocked();
    bool rebindSipDialogLocked(const std::shared_ptr<SipTransport>& transport, const std::string& contact);
    // Callee only: move the dialog to the channel of the caller's recovery offer.
    bool adoptRecoveryOfferLocked(const std::shared_ptr<SipTransport>& transport,
                                  const std::string& contact,
                                  std::uint64_t generation);
    // Requires callMutex_ and the dialog lock.
    bool isPendingReinviteLocked(pj_int32_t cseq) const;
    // Answers only the matching pending re-INVITE when a CSeq is supplied.
    void rejectPendingReinviteLocked(std::optional<pj_int32_t> cseq = std::nullopt,
                                     int statusCode = PJSIP_SC_REQUEST_PENDING);
    struct RejectedInviteSdp
    {
        pj_int32_t cseq;
        RejectedSdp kind;
    };
    std::optional<RejectedInviteSdp> rejectedInviteSdp_;
    void requestIceRestart(const std::shared_ptr<SipTransport>& transport);
    void sendRecoveryProbeLocked(const std::shared_ptr<SipTransport>& transport);
    void scheduleRecoveryProbeLocked();
    void restartIceAfterRecovery(dhtnet::IceTransportOptions&& options,
                                 std::optional<std::uint64_t> generation = std::nullopt);
    void completeRecoveryIfReadyLocked();
    bool isReinviteBusyLocked() const;
    void drainPendingRequests();
    // Returns the client callback to run with the result, if any, so that
    // callers holding callMutex_ can run it once released.
    std::function<void()> processRemainingRequest();

    void generateMediaPorts();
    void refreshLocalPublishedPorts();
    bool accountSupportsBundle(const std::shared_ptr<SIPAccountBase>& account) const;
    void setRtcpMuxEnabled(bool enabled);
    void setBundleEnabled(bool enabled);
    // Answer an incoming call with an SDP session provided by an external
    // media endpoint.
    void answerWithExternalSdp(const std::string& sdp);
    // Report the negotiated remote SDP session to the API client.
    void emitRemoteSdp() const;
    void emitExternalRemoteSdp(const std::string& sdp) const;
    bool remoteOfferSupportsRtcpMux(const pjmedia_sdp_session* session = nullptr) const;
    bool remoteOfferSupportsBundle(const pjmedia_sdp_session* session = nullptr) const;
    unsigned getIceCompCountPerStream() const;
    unsigned getIceStreamsCount() const;
    unsigned getRtpCompId(unsigned streamIdx) const;

    void openPortsUPnP();

    bool isIceRunning() const;

    std::unique_ptr<dhtnet::IceSocket> newIceSocket(unsigned compId);

    void deinitRecorder();

    void updateRecordingMediaState(bool readyToRecord);

    void rtpSetupSuccess();

    void setupVoiceCallback(const std::shared_ptr<RtpSession>& rtpSession);

    void sendMuteState(bool state);
    void sendVoiceActivity(std::string_view streamId, bool state);

    void resetTransport(std::shared_ptr<dhtnet::IceTransport>&& transport);

    mutable std::mutex transportMtx_ {};

#ifdef ENABLE_PLUGIN
    /**
     * Call Streams and some typedefs
     */
    using AVMediaStream = Observable<std::shared_ptr<MediaFrame>>;
    using MediaStreamSubject = PublishMapSubject<std::shared_ptr<MediaFrame>, AVFrame*>;

    /**
     * @brief createCallAVStream
     * Creates a call AV stream like video input, video receive, audio input or audio receive
     * @param StreamData The type of the stream (audio/video, input/output,
     * @param streamSource
     * @param mediaStreamSubject
     */
    void createCallAVStream(const StreamData& StreamData,
                            AVMediaStream& streamSource,
                            const std::shared_ptr<MediaStreamSubject>& mediaStreamSubject);
    /**
     * @brief createCallAVStreams
     * Creates all Call AV Streams (2 if audio, 4 if audio video)
     */
    void createCallAVStreams();

    /**
     * @brief Detach all plugins from call streams;
     */
    void clearCallAVStreams();

    std::mutex avStreamsMtx_ {};
    std::map<std::string, std::shared_ptr<MediaStreamSubject>> callAVStreams;
#endif // ENABLE_PLUGIN

    void setCallMediaLocal();
    void startIceMedia();
    void onIceInitDone(const std::shared_ptr<dhtnet::IceTransport>& initializedIce, bool ok,
                       std::optional<std::uint64_t> generation = std::nullopt);
    void onIceNegoDone(const std::shared_ptr<dhtnet::IceTransport>& negotiatedIce, bool ok,
                       std::optional<std::uint64_t> generation = std::nullopt);
    void onIceNegoSucceed(const std::shared_ptr<dhtnet::IceTransport>& negotiatedIce, bool fromSubcall = false);
    void setupNegotiatedMedia();
    void startAllMedia();
    // Start every negotiated RTP stream, optionally binding them to a shared
    // bundle transport (RFC 8843).
    void startRtpStreams(const std::shared_ptr<SocketPair::BundleContext>& bundleSocketContext,
                         bool iceRunning,
                         const std::vector<MediaAttribute>& remoteMediaList);
    void stopAllMedia();

    /**
     * Transfer method used for both type of transfer
     */
    bool transferCommon(const pj_str_t* dst);

    bool internalResume(const std::function<void()>& SDPUpdateFunc);

    bool hold();

    bool resume();

    // Update the attributes of a media stream
    void updateMediaStream(const MediaAttribute& newMediaAttr, size_t streamIdx);
    bool updateAllMediaStreams(const std::vector<MediaAttribute>& mediaAttrList, bool isRemote);
    // Check if a SIP re-invite must be sent to negotiate the new media
    bool isReinviteRequired(const std::vector<MediaAttribute>& mediaAttrList);
    // Check if a new ICE media session is needed when performing a re-invite
    bool isNewIceMediaRequired(const std::vector<MediaAttribute>& mediaAttrList);
    void requestReinvite(const std::vector<MediaAttribute>& mediaAttrList, bool needNewIce);
    bool requestTransportFallback();
    void startPendingTransportFallback();
    void failPendingTransportFallback();
    enum class ReinviteResult { Sent, Deferred, Failed };
    ReinviteResult trySIPSessionReinvite(const std::vector<MediaAttribute>& mediaAttrList,
                                         bool needNewIce,
                                         std::optional<dhtnet::IceTransportOptions> iceOptions = std::nullopt,
                                         bool recoveryOffer = false);
    int SIPSessionReinvite(const std::vector<MediaAttribute>& mediaAttrList,
                           bool needNewIce,
                           std::optional<dhtnet::IceTransportOptions> iceOptions = std::nullopt,
                           bool recoveryOffer = false);
    int SIPSessionReinvite();
    // Add a media stream to the call.
    void addMediaStream(const MediaAttribute& mediaAttr);
    // Init media streams
    size_t initMediaStreams(const std::vector<MediaAttribute>& mediaAttrList);
    // Create a new stream from SDP description.
    void createRtpSession(RtpStream& rtpStream);
    // Configure the RTP session from SDP description.
    void configureRtpSession(const std::shared_ptr<RtpSession>& rtpSession,
                             const std::shared_ptr<MediaAttribute>& mediaAttr,
                             const MediaDescription& localMedia,
                             const MediaDescription& remoteMedia);
    // Find the stream index with the matching label
    int findRtpStreamIndex(const std::string& label) const;

    std::vector<IceCandidate> getAllRemoteCandidates(dhtnet::IceTransport& transport) const;

    inline std::shared_ptr<const SIPCall> shared() const
    {
        return std::static_pointer_cast<const SIPCall>(shared_from_this());
    }
    inline std::shared_ptr<SIPCall> shared() { return std::static_pointer_cast<SIPCall>(shared_from_this()); }

    // Peer's User-Agent.
    std::string peerUserAgent_ {};
    bool peerUsesLegacyRemb_ {false};
    // Flag to indicate if the peer's Daemon version supports multi-stream.
    bool peerSupportMultiStream_ {false};
    // Flag to indicate if the peer's Daemon version supports multi-stream.
    bool peerSupportMultiAudioStream_ {false};
    // Flag to indicate if the peer's Daemon version can negotiate more than 2 ICE medias
    bool peerSupportMultiIce_ {false};

    // Flag to indicate if the peer's Daemon version supports re-invite
    // without ICE renegotiation.
    bool peerSupportReuseIceInReinv_ {false};
    std::atomic_bool peerSupportsHandover_ {false};
    // Set when the peer sent its re-INVITE on a new channel after a network change.
    std::atomic_bool peerMovedInReinvite_ {false};
    std::atomic_bool recovering_ {false};
    bool waitingForRecoveryChannel_ {false};
    bool recoveryAttemptPending_ {false};
    std::uint64_t recoveryAttempt_ {0};
    bool recoveryRestartPending_ {false};
    std::unique_ptr<asio::steady_timer> recoveryTimer_;
    struct RecoveryNegotiation
    {
        enum class Phase { IcePending, MediaReady };
        std::uint64_t generation;
        std::weak_ptr<SipTransport> transport;
        std::shared_ptr<dhtnet::IceTransport> ice;
        Phase phase {Phase::IcePending};
    };
    std::optional<RecoveryNegotiation> recoveryNegotiation_;
    // Channels left for a newer one, which the dialog must not follow back.
    std::vector<std::weak_ptr<SipTransport>> abandonedTransports_;
    // Issued by the caller, adopted by the callee with the recovery offer.
    // Written under callMutex_, read lock-free by request admission.
    std::atomic<std::uint64_t> recoveryGeneration_ {0};
    std::uint64_t recoveryRequest_ {0};
    std::uint64_t lastPeerRecoveryRequest_ {0};
    std::uint64_t recoveryEpisode_ {0};
    std::atomic<std::uint64_t> mediaNegotiationGeneration_ {0};
    std::shared_ptr<SipTransport> recoveryCandidate_;
    // Media change requested during a recovery, sent once it is over.
    std::optional<std::vector<libjami::MediaMap>> pendingMediaChange_;

    // Peer's allowed methods. Set under the pjsip dialog lock, so not guarded by callMutex_.
    mutable std::mutex peerAllowedMethodsMutex_;
    std::vector<std::string> peerAllowedMethods_;

    // Vector holding the current RTP sessions.
    std::vector<RtpStream> rtpStreams_;

    /**
     * Hold the transport used for SIP communication.
     * Will be different from the account registration transport for
     * non-IP2IP calls.
     */
    std::shared_ptr<SipTransport> sipTransport_ {};

    /**
     * The SDP session
     */
    std::unique_ptr<Sdp> sdp_ {};
    bool peerHold_ {false};

    bool isWaitingForIceAndMedia_ {false};
    enum class Request : uint8_t { Hold, Resume, SwitchInput, NoRequest };
    Request remainingRequest_ {Request::NoRequest};

    std::string peerRegisteredName_ {};

    std::string contactHeader_ {};

    std::shared_ptr<dhtnet::upnp::Controller> upnp_;
    std::shared_ptr<dht::crypto::Certificate> dtlsCertificate_ {};
    std::shared_ptr<dht::crypto::PrivateKey> dtlsPrivateKey_ {};

    /** Local audio port, as seen by me. */
    unsigned int localAudioPort_ {0};
    /** Local video port, as seen by me. */
    unsigned int localVideoPort_ {0};

    bool mediaRestartRequired_ {true};
    bool enableIce_ {true};
    bool externalMediaConferenceAudio_ {false};
    std::shared_ptr<Conference> conferenceMediaSource_ {};
    bool srtpEnabled_ {false};
    bool rtcpMuxEnabled_ {false};
    bool bundleEnabled_ {false};
    bool transportFallbackPending_ {false};
    bool legacySdesFallback_ {false};

    // SDP session provided by an external media endpoint. When set, the
    // call media is delegated: no local ICE/RTP is created.
    std::string externalSdp_ {};
    bool externalAudioMuted_ {false};

    // Raw remote SDP answer received on the wire for an external-media call.
    // Reported verbatim to the endpoint instead of the pjmedia-negotiated
    // session, which mangles WebRTC codec lines.
    std::string externalRemoteSdp_ {};
    std::string promotionRequestId_ {};
    bool promotionNegotiated_ {false};
    bool promotionAccepted_ {false};
    bool promotionEnding_ {false};
    std::string promotionStateLocked() const;
    void checkPromotionReady();
    std::string takePromotionReadyLocked();
    void reportPromotionReady(const std::string& requestId) const;
    std::string takePromotionFailureLocked();
    void reportPromotionFailure(const std::string& requestId, const std::string& reason) const;
    void queuePromotionFailureLocked(const std::string& reason);
    std::string demotionRequestId_ {};
    std::shared_ptr<Conference> demotionConference_ {};
    bool demotionAnswerReceived_ {false};
    std::optional<Sdp::LocalOfferState> demotionPriorOffer_ {};
    void failDemotion(const std::string& reason);
    bool isNativeMediaReadyLocked() const;

    // ICE media transport
    std::shared_ptr<dhtnet::IceTransport> iceMedia_;
    // Re-invite (temporary) ICE media transport.
    std::shared_ptr<dhtnet::IceTransport> reinvIceMedia_;

    std::string peerUri_ {};

    bool readyToRecord_ {false};
    bool pendingRecord_ {false};

    time_point lastKeyFrameReq_ {time_point::min()};

    OnReadyCb holdCb_ {};
    OnReadyCb resumeCb_ {};

    std::atomic_bool waitForIceInit_ {false};

    void detachAudioFromConference();

    std::mutex mediaStateMutex_;
#ifdef ENABLE_VIDEO
    int rotation_ {0};
#endif

    std::string mediaPlayerId_ {};
};

// Helpers

/**
 * Obtain a shared smart pointer of instance
 */
inline std::shared_ptr<SIPCall>
getPtr(SIPCall& call)
{
    return std::static_pointer_cast<SIPCall>(call.shared_from_this());
}

} // namespace jami

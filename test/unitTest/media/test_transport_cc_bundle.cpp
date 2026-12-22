#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <dhtnet/ip_utils.h>
#include <dhtnet/ice_socket.h>
#include <dhtnet/ice_transport.h>
#include <dhtnet/ice_transport_factory.h>

extern "C" {
#include <libavformat/avio.h>
}

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <list>
#include <optional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "jami.h"
#include "manager.h"
#include "media/dtls_srtp.h"
#include "media/media_io_handle.h"
#include "media/socket_pair.h"
#include "media/system_codec_container.h"
#include "sip/sdp.h"
#include "test_runner.h"

namespace jami {
namespace test {
namespace {

constexpr unsigned TRANSPORT_CC_EXT_ID = 5;
constexpr uint8_t AUDIO_PT = 104; // Opus
constexpr uint8_t VIDEO_PT = 96;
constexpr uint32_t AUDIO_SSRC = 0x1111;
constexpr uint32_t VIDEO_SSRC = 0x2222;
constexpr uint64_t VIDEO_BITRATE_BPS = 1'000'000;
constexpr uint64_t VIDEO_MIN_BITRATE_BPS = 200'000;
constexpr uint64_t VIDEO_MAX_BITRATE_BPS = 6'000'000;
constexpr const char* SRTP_SUITE = "AES_CM_128_HMAC_SHA1_80";
constexpr const char* SENDER_KEY = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmn";
constexpr const char* RECEIVER_KEY = "nmlkjihgfedcbaZYXWVUTSRQPONMLKJIHGFEDCBA";

template<typename Predicate>
bool
waitFor(Predicate predicate, std::chrono::milliseconds timeout = std::chrono::seconds(10))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

std::vector<uint8_t>
rtpPacket(uint8_t payloadType, uint32_t ssrc, uint16_t sequence)
{
    std::vector<uint8_t> packet(12 + 200, 0);
    packet[0] = 0x80;
    packet[1] = payloadType;
    packet[2] = static_cast<uint8_t>(sequence >> 8);
    packet[3] = static_cast<uint8_t>(sequence);
    packet[8] = static_cast<uint8_t>(ssrc >> 24);
    packet[9] = static_cast<uint8_t>(ssrc >> 16);
    packet[10] = static_cast<uint8_t>(ssrc >> 8);
    packet[11] = static_cast<uint8_t>(ssrc);
    return packet;
}

struct Endpoint
{
    std::shared_ptr<dhtnet::IceTransport> ice;
    std::shared_ptr<SocketPair::BundleContext> bundle;
    std::unique_ptr<SocketPair> audio;
    std::unique_ptr<SocketPair> video;
    std::unique_ptr<MediaIOHandle> audioIo;
    std::unique_ptr<MediaIOHandle> videoIo;

    void open(const std::optional<DtlsSrtpContext>& dtls = std::nullopt)
    {
        close();
        bundle = SocketPair::createBundleContext(std::make_unique<dhtnet::IceSocket>(ice, 1), nullptr, true);
        if (dtls)
            SocketPair::setBundleDtlsContext(bundle, *dtls);
        audio = std::make_unique<SocketPair>(bundle, true, AUDIO_PT);
        video = std::make_unique<SocketPair>(bundle, true, VIDEO_PT);
        for (auto* socketPair : {audio.get(), video.get()}) {
            socketPair->setTransportCcExtension(TRANSPORT_CC_EXT_ID, TRANSPORT_CC_EXT_ID);
            socketPair->setReadBlockingMode(false);
            if (dtls) {
                socketPair->createSRTP(dtls->suite.c_str(),
                                       dtls->outboundKeyInfo.c_str(),
                                       dtls->suite.c_str(),
                                       dtls->inboundKeyInfo.c_str());
                socketPair->setRtcpProtection(true);
            }
        }
        audioIo.reset(audio->createIOContext(1500));
        videoIo.reset(video->createIOContext(1500));
    }

    // One stream over ICE without BUNDLE.
    void openStandalone()
    {
        close();
        video = std::make_unique<SocketPair>(std::make_unique<dhtnet::IceSocket>(ice, 1), nullptr, true);
        video->setTransportCcExtension(TRANSPORT_CC_EXT_ID, TRANSPORT_CC_EXT_ID);
        video->setReadBlockingMode(false);
        videoIo.reset(video->createIOContext(1500));
    }

    void close()
    {
        if (!bundle && !video)
            return;
        audioIo.reset();
        videoIo.reset();
        for (auto* socketPair : {audio.get(), video.get()})
            if (socketPair)
                socketPair->interrupt();
        audio.reset();
        video.reset();
        bundle.reset();
    }
};

void
write(MediaIOHandle& io, const std::vector<uint8_t>& packet)
{
    auto* context = io.getContext();
    context->write_packet(context->opaque, packet.data(), static_cast<int>(packet.size()));
}

// Lets the session parse queued RTCP, as its receive thread does, and returns the RTP packets read.
size_t
drain(MediaIOHandle& io)
{
    auto* context = io.getContext();
    std::vector<uint8_t> buffer(1500);
    size_t rtpPackets = 0;
    int size;
    while ((size = context->read_packet(context->opaque, buffer.data(), static_cast<int>(buffer.size()))) >= 0) {
        if (size >= 2 && ((buffer[1] & 0x7f) == AUDIO_PT || (buffer[1] & 0x7f) == VIDEO_PT))
            ++rtpPackets;
    }
    return rtpPackets;
}

void
sendFeedback(SocketPair& socketPair)
{
    const auto remoteSsrc = socketPair.getRemoteSsrc();
    CPPUNIT_ASSERT(remoteSsrc);
    const auto packet = socketPair.createRtcpTransportCcFeedback(0, *remoteSsrc);
    CPPUNIT_ASSERT(!packet.empty());
    CPPUNIT_ASSERT(socketPair.writeRtcpData(packet.data(), static_cast<int>(packet.size())) > 0);
}

// Generic NACK for one packet.
void
sendNack(SocketPair& socketPair, uint32_t mediaSsrc, uint16_t sequence)
{
    std::vector<uint8_t> nack(16, 0);
    nack[0] = 0x81;
    nack[1] = 205;
    nack[3] = 3;
    nack[8] = static_cast<uint8_t>(mediaSsrc >> 24);
    nack[9] = static_cast<uint8_t>(mediaSsrc >> 16);
    nack[10] = static_cast<uint8_t>(mediaSsrc >> 8);
    nack[11] = static_cast<uint8_t>(mediaSsrc);
    nack[12] = static_cast<uint8_t>(sequence >> 8);
    nack[13] = static_cast<uint8_t>(sequence);
    CPPUNIT_ASSERT(socketPair.writeRtcpData(nack.data(), static_cast<int>(nack.size())) > 0);
}

} // namespace

class TransportCcBundleTest : public CppUnit::TestFixture
{
public:
    static std::string name() { return "transport_cc_bundle"; }

    void setUp() override;
    void tearDown() override;

private:
    void offeredTransportCcCoexistsWithAbsSendTime();
    void bundleParsesEachFeedbackOnce();
    void videoShareExcludesAudioRate();
    void videoWithoutTransportCcGetsNoShare();
    void videoShareExcludesAudioWithoutTransportCc();
    void sharesStayWithinEstimateAndBounds();
    void pendingShareSurvivesBitrateRegistration();
    void mutedStreamGetsNoShare();
    void streamThatStopsAdaptingGetsNoShare();
    void adaptiveStreamUnnumberedRtpIsNotReserved();
    void retransmissionIsReservedAndCreditedOnce();
    void unnumberedRetransmissionIsUntracked();
    void feedbackForAudioWakesVideo();
    void encryptedFeedbackIsParsedByBundle();
    void standaloneIceKeepsFeedbackMediaSsrc();
    void concurrentStreamsSendInSequenceOrder();

    // Send packets on both streams, then feedback from the receiver's audio or video session.
    void sendRound(unsigned packetsPerStream, bool feedbackFromAudio, bool sendVideo = true);

    CPPUNIT_TEST_SUITE(TransportCcBundleTest);
    CPPUNIT_TEST(offeredTransportCcCoexistsWithAbsSendTime);
    CPPUNIT_TEST(bundleParsesEachFeedbackOnce);
    CPPUNIT_TEST(videoShareExcludesAudioRate);
    CPPUNIT_TEST(videoWithoutTransportCcGetsNoShare);
    CPPUNIT_TEST(videoShareExcludesAudioWithoutTransportCc);
    CPPUNIT_TEST(sharesStayWithinEstimateAndBounds);
    CPPUNIT_TEST(pendingShareSurvivesBitrateRegistration);
    CPPUNIT_TEST(mutedStreamGetsNoShare);
    CPPUNIT_TEST(streamThatStopsAdaptingGetsNoShare);
    CPPUNIT_TEST(adaptiveStreamUnnumberedRtpIsNotReserved);
    CPPUNIT_TEST(retransmissionIsReservedAndCreditedOnce);
    CPPUNIT_TEST(unnumberedRetransmissionIsUntracked);
    CPPUNIT_TEST(feedbackForAudioWakesVideo);
    CPPUNIT_TEST(encryptedFeedbackIsParsedByBundle);
    CPPUNIT_TEST(standaloneIceKeepsFeedbackMediaSsrc);
    CPPUNIT_TEST(concurrentStreamsSendInSequenceOrder);
    CPPUNIT_TEST_SUITE_END();

    std::shared_ptr<dhtnet::IceTransportFactory> factory_;
    Endpoint sender_;
    Endpoint receiver_;
    uint16_t audioSequence_ {0};
    uint16_t videoSequence_ {0};
    size_t receivedPackets_ {0};
    bool daemonInitialized_ {false};
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(TransportCcBundleTest, TransportCcBundleTest::name());

void
TransportCcBundleTest::setUp()
{
    factory_ = std::make_shared<dhtnet::IceTransportFactory>();
    dhtnet::IceTransportOptions options;
    options.factory = factory_;
    options.accountLocalAddr = dhtnet::IpAddr {"127.0.0.1"};
    sender_.ice = factory_->createTransport("tcc-bundle-sender");
    sender_.ice->initIceInstance(options);
    options.master = false;
    receiver_.ice = factory_->createTransport("tcc-bundle-receiver");
    receiver_.ice->initIceInstance(options);
    CPPUNIT_ASSERT(sender_.ice->waitForInitialization(std::chrono::seconds(10)));
    CPPUNIT_ASSERT(receiver_.ice->waitForInitialization(std::chrono::seconds(10)));

    const auto start = [](dhtnet::IceTransport& local, const dhtnet::IceTransport& remote) {
        std::vector<dhtnet::IceCandidate> candidates;
        for (const auto& line : remote.getLocalCandidates(1)) {
            dhtnet::IceCandidate candidate;
            if (local.parseIceAttributeLine(0, line, candidate))
                candidates.emplace_back(candidate);
        }
        CPPUNIT_ASSERT(local.startIce(remote.getLocalAttributes(), std::move(candidates)));
    };
    start(*sender_.ice, *receiver_.ice);
    start(*receiver_.ice, *sender_.ice);
    CPPUNIT_ASSERT(waitFor([&] { return sender_.ice->isRunning() && receiver_.ice->isRunning(); }));

    sender_.open();
    receiver_.open();
}

void
TransportCcBundleTest::tearDown()
{
    sender_.close();
    receiver_.close();
    sender_.ice.reset();
    receiver_.ice.reset();
    factory_.reset();
    if (daemonInitialized_)
        libjami::fini();
}

void
TransportCcBundleTest::offeredTransportCcCoexistsWithAbsSendTime()
{
    const auto flags = libjami::LIBJAMI_FLAG_NO_LOCAL_MEDIA | libjami::LIBJAMI_FLAG_NO_AUTOLOAD;
    daemonInitialized_ = libjami::init(libjami::InitFlag(flags));
    CPPUNIT_ASSERT(daemonInitialized_);
    CPPUNIT_ASSERT(libjami::start("jami-sample.yml"));

    const auto codec = Manager::instance().getSystemCodecContainer()->searchCodecByPayload(AUDIO_PT, MEDIA_AUDIO);
    CPPUNIT_ASSERT(codec);
    Sdp sdp("transport-cc-bundle");
    sdp.setPublishedIP("127.0.0.1", pj_AF_INET());
    sdp.setLocalPublishedAudioPorts(4000, 0);
    sdp.setLocalMediaCapabilities(MEDIA_AUDIO, {codec});
    sdp.enableRtcpMux(true);
    sdp.enableBundle(true);
    MediaAttribute audio(MEDIA_AUDIO);
    audio.label_ = "audio_0";
    audio.enabled_ = true;
    CPPUNIT_ASSERT(sdp.createOffer({audio}));
    const auto descriptions = sdp.getMediaDescriptions(sdp.getLocalSdpSession(), false);
    CPPUNIT_ASSERT_EQUAL(size_t(1), descriptions.size());
    const auto& media = descriptions.front();
    CPPUNIT_ASSERT(media.rtcp_fb_transport_cc);
    for (auto* socket : {sender_.audio.get(), receiver_.audio.get()}) {
        socket->setBundleMidExtension(media.mid, media.mid_rtp_ext_id, media.mid, media.mid_rtp_ext_id);
        socket->setTransportCcExtension(media.transport_cc_rtp_ext_id, media.transport_cc_rtp_ext_id);
    }

    // Jami's FFmpeg RTP muxer already writes a three-byte abs-send-time at ID 3.
    auto packet = rtpPacket(AUDIO_PT, AUDIO_SSRC, 42);
    packet[0] |= 0x10;
    packet.insert(packet.begin() + 12, {0xbe, 0xde, 0x00, 0x01, 0x32, 0x12, 0x34, 0x56});
    write(*sender_.audioIo, packet);
    CPPUNIT_ASSERT_EQUAL(size_t(1), sender_.audio->getTransportCcSentPacketCount());

    std::array<uint8_t, 1500> received {};
    auto* io = receiver_.audioIo->getContext();
    CPPUNIT_ASSERT(waitFor([&] { return io->read_packet(io->opaque, received.data(), received.size()) >= 20; }));
    CPPUNIT_ASSERT(std::equal(packet.begin() + 16, packet.begin() + 20, received.begin() + 16));
    sendFeedback(*receiver_.audio);
    std::list<TransportCcReport> reports;
    CPPUNIT_ASSERT(waitFor([&] {
        reports = sender_.audio->getRtcpTransportCcReports();
        return !reports.empty();
    }));
    CPPUNIT_ASSERT_EQUAL(size_t(1), reports.front().packets.size());
    CPPUNIT_ASSERT(reports.front().packets.front().status != TransportCcPacketStatus::NotReceived);
}

void
TransportCcBundleTest::sendRound(unsigned packetsPerStream, bool feedbackFromAudio, bool sendVideo)
{
    for (unsigned i = 0; i < packetsPerStream; ++i) {
        write(*sender_.audioIo, rtpPacket(AUDIO_PT, AUDIO_SSRC, audioSequence_++));
        if (sendVideo)
            write(*sender_.videoIo, rtpPacket(VIDEO_PT, VIDEO_SSRC, videoSequence_++));
    }
    const auto expected = receivedPackets_ + packetsPerStream * (sendVideo ? 2 : 1);
    CPPUNIT_ASSERT(waitFor([&] {
        receivedPackets_ += drain(*receiver_.audioIo) + drain(*receiver_.videoIo);
        return receivedPackets_ == expected;
    }));
    sendFeedback(feedbackFromAudio ? *receiver_.audio : *receiver_.video);
}

void
TransportCcBundleTest::bundleParsesEachFeedbackOnce()
{
    // The receiver alternates feedback between its sessions. The sender's readers never run:
    // the bundle parses feedback on receipt, whichever session it is addressed to.
    constexpr unsigned rounds = 6;
    constexpr unsigned packetsPerStream = 5;
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    size_t estimates = 0;
    std::optional<TransportCcBandwidthShare> share;
    for (unsigned round = 0; round < rounds; ++round) {
        sendRound(packetsPerStream, round % 2);
        CPPUNIT_ASSERT(waitFor([&] {
            if (auto next = sender_.video->getTransportCcBandwidthShare()) {
                share = next;
                ++estimates;
            }
            return estimates == round + 1;
        }));
    }

    size_t reportedPackets = 0;
    for (const auto& report : sender_.video->getRtcpTransportCcReports())
        reportedPackets += report.packets.size();
    CPPUNIT_ASSERT_EQUAL(size_t(rounds * packetsPerStream * 2), reportedPackets);
    CPPUNIT_ASSERT_EQUAL(size_t(0), share->estimate.missingFeedbackReports);
    CPPUNIT_ASSERT_EQUAL(size_t(0), share->estimate.lostPackets);
}

void
TransportCcBundleTest::videoShareExcludesAudioRate()
{
    constexpr unsigned packets = 10;
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(packets, false);
    std::optional<TransportCcBandwidthShare> share;
    CPPUNIT_ASSERT(waitFor([&] { return (share = sender_.video->getTransportCcBandwidthShare()).has_value(); }));

    // Audio sent 212-byte RTP packets plus the transport-cc extension in the last second.
    CPPUNIT_ASSERT(share->targetBitrateBps >= VIDEO_MIN_BITRATE_BPS);
    const auto audioBitrateBps = share->estimate.targetBitrateBps - share->targetBitrateBps;
    CPPUNIT_ASSERT(audioBitrateBps >= packets * 212 * 8);
    CPPUNIT_ASSERT(audioBitrateBps <= packets * 240 * 8);
}

void
TransportCcBundleTest::videoWithoutTransportCcGetsNoShare()
{
    // Only audio negotiated transport-cc: video keeps REMB and receiver reports.
    sender_.video->setTransportCcExtension(std::nullopt, TRANSPORT_CC_EXT_ID);
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(5, true);
    CPPUNIT_ASSERT(waitFor([&] { return !sender_.audio->getRtcpTransportCcReports().empty(); }));
    CPPUNIT_ASSERT(!sender_.video->getTransportCcBandwidthShare());
}

void
TransportCcBundleTest::videoShareExcludesAudioWithoutTransportCc()
{
    // Audio sends without transport-cc numbers but still uses the transport.
    constexpr unsigned packets = 10;
    sender_.audio->setTransportCcExtension(std::nullopt, TRANSPORT_CC_EXT_ID);
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(packets, false);
    std::optional<TransportCcBandwidthShare> share;
    CPPUNIT_ASSERT(waitFor([&] { return (share = sender_.video->getTransportCcBandwidthShare()).has_value(); }));

    const auto audioBitrateBps = share->estimate.targetBitrateBps - share->targetBitrateBps;
    CPPUNIT_ASSERT(audioBitrateBps >= packets * 212 * 8);
    CPPUNIT_ASSERT(audioBitrateBps <= packets * 240 * 8);
}

void
TransportCcBundleTest::sharesStayWithinEstimateAndBounds()
{
    // Two adaptive streams with different minimums: an equal split would push the second one
    // up to its minimum and oversubscribe the estimate.
    constexpr uint64_t firstMin = 200'000, firstMax = 6'000'000;
    constexpr uint64_t secondMin = 3'000'000, secondMax = 4'000'000;
    sender_.audio->setTransportCcBitrate(1'000'000, firstMin, firstMax);
    sender_.video->setTransportCcBitrate(secondMin, secondMin, secondMax);
    sendRound(10, false);
    std::optional<TransportCcBandwidthShare> first, second;
    CPPUNIT_ASSERT(waitFor([&] {
        if (!first)
            first = sender_.audio->getTransportCcBandwidthShare();
        if (!second)
            second = sender_.video->getTransportCcBandwidthShare();
        return first && second;
    }));

    const auto firstBps = std::clamp(first->targetBitrateBps, firstMin, firstMax);
    const auto secondBps = std::clamp(second->targetBitrateBps, secondMin, secondMax);
    CPPUNIT_ASSERT_EQUAL(first->targetBitrateBps, firstBps);
    CPPUNIT_ASSERT_EQUAL(second->targetBitrateBps, secondBps);
    CPPUNIT_ASSERT(firstBps + secondBps <= first->estimate.targetBitrateBps);
}

void
TransportCcBundleTest::pendingShareSurvivesBitrateRegistration()
{
    constexpr unsigned packets = 5;
    constexpr uint64_t oldBitrate = 5'000'000;
    constexpr uint64_t reducedMax = 1'000'000;
    constexpr uint64_t externalBitrate = 3'000'000;
    size_t reports = 0;
    const auto waitForReport = [&](size_t expected) {
        return waitFor([&] {
            reports += sender_.video->getRtcpTransportCcReports().size();
            return reports >= expected;
        });
    };

    sender_.video->setTransportCcBitrate(oldBitrate, VIDEO_MIN_BITRATE_BPS, reducedMax);
    sendRound(packets, false);
    CPPUNIT_ASSERT(waitForReport(1));

    sender_.video->setTransportCcBitrate(oldBitrate, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(packets, false);
    CPPUNIT_ASSERT(waitForReport(2));
    auto share = sender_.video->getTransportCcBandwidthShare();
    CPPUNIT_ASSERT(share);
    CPPUNIT_ASSERT(share->targetBitrateBps < 2 * reducedMax);

    sender_.video->setTransportCcBitrate(externalBitrate, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(packets, false);
    CPPUNIT_ASSERT(waitForReport(3));
    share = sender_.video->getTransportCcBandwidthShare();
    CPPUNIT_ASSERT(share);
    CPPUNIT_ASSERT(share->targetBitrateBps > 2 * reducedMax);
}

void
TransportCcBundleTest::mutedStreamGetsNoShare()
{
    // Both streams adapt, then video stops sending but stays registered, as when muted.
    sender_.audio->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(5, false);
    bool audioShared = false, videoShared = false;
    CPPUNIT_ASSERT(waitFor([&] {
        audioShared |= sender_.audio->getTransportCcBandwidthShare().has_value();
        videoShared |= sender_.video->getTransportCcBandwidthShare().has_value();
        return audioShared && videoShared;
    }));

    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    sendRound(5, true, false);
    std::optional<TransportCcBandwidthShare> share;
    CPPUNIT_ASSERT(waitFor([&] { return (share = sender_.audio->getTransportCcBandwidthShare()).has_value(); }));
    CPPUNIT_ASSERT(!sender_.video->getTransportCcBandwidthShare());
    CPPUNIT_ASSERT_EQUAL(share->estimate.targetBitrateBps, share->targetBitrateBps);
}

void
TransportCcBundleTest::streamThatStopsAdaptingGetsNoShare()
{
    // Video has an allocation it has not read yet when it stops adapting.
    sender_.audio->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(5, false);
    CPPUNIT_ASSERT(waitFor([&] { return sender_.audio->getTransportCcBandwidthShare().has_value(); }));

    sender_.video->clearTransportCcBitrate();
    CPPUNIT_ASSERT(!sender_.video->getTransportCcBandwidthShare());

    // Re-enable only video at a new rate before any more feedback arrives.
    sender_.audio->clearTransportCcBitrate();
    sender_.video->setTransportCcBitrate(3'000'000, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    CPPUNIT_ASSERT(!sender_.video->getTransportCcBandwidthShare());
    sendRound(5, false);
    std::optional<TransportCcBandwidthShare> share;
    CPPUNIT_ASSERT(waitFor([&] { return (share = sender_.video->getTransportCcBandwidthShare()).has_value(); }));
    CPPUNIT_ASSERT(share->targetBitrateBps > 2 * VIDEO_BITRATE_BPS);
}

void
TransportCcBundleTest::adaptiveStreamUnnumberedRtpIsNotReserved()
{
    // Video adapts but sends without transport-cc numbers: its packets are in its encoder rate.
    constexpr unsigned packets = 10;
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sender_.video->setTransportCcExtension(std::nullopt, TRANSPORT_CC_EXT_ID);
    sendRound(packets, false);
    std::optional<TransportCcBandwidthShare> share;
    CPPUNIT_ASSERT(waitFor([&] { return (share = sender_.video->getTransportCcBandwidthShare()).has_value(); }));

    // Only audio is reserved; the unnumbered video packets count as delivered.
    const auto reservedBps = share->estimate.targetBitrateBps - share->targetBitrateBps;
    CPPUNIT_ASSERT(reservedBps <= packets * 240 * 8);
    CPPUNIT_ASSERT(share->estimate.untrackedBitrateBps >= packets * 212 * 8);
}

void
TransportCcBundleTest::retransmissionIsReservedAndCreditedOnce()
{
    constexpr unsigned packets = 5;
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(packets, false);
    CPPUNIT_ASSERT(waitFor([&] { return sender_.video->getTransportCcBandwidthShare().has_value(); }));

    // The receiver is closed while a video packet is in flight: the packet is lost.
    receiver_.close();
    const auto lostSequence = videoSequence_++;
    write(*sender_.videoIo, rtpPacket(VIDEO_PT, VIDEO_SSRC, lostSequence));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    receiver_.open();

    // The receiver asks for it and gets the retransmission before sending feedback.
    sendNack(*receiver_.video, VIDEO_SSRC, lostSequence);
    CPPUNIT_ASSERT(waitFor([&] {
        drain(*sender_.videoIo);
        receivedPackets_ = drain(*receiver_.videoIo);
        return receivedPackets_ == 1;
    }));
    receivedPackets_ = 0;
    sendRound(packets, false);
    std::optional<TransportCcBandwidthShare> share;
    CPPUNIT_ASSERT(waitFor([&] { return (share = sender_.video->getTransportCcBandwidthShare()).has_value(); }));

    // Feedback reports the original number as received; the retransmission adds no other credit.
    CPPUNIT_ASSERT_EQUAL(size_t(0), share->estimate.lostPackets);
    CPPUNIT_ASSERT_EQUAL(uint64_t(0), share->estimate.untrackedBitrateBps);
    // Audio from both rounds and the retransmission are reserved.
    const auto reservedBps = share->estimate.targetBitrateBps - share->targetBitrateBps;
    CPPUNIT_ASSERT(reservedBps >= (packets * 2 + 1) * 212 * 8);
}

void
TransportCcBundleTest::unnumberedRetransmissionIsUntracked()
{
    // Audio sends without transport-cc numbers; a retry of its packets gets no feedback either.
    constexpr unsigned packets = 5;
    sender_.audio->setTransportCcExtension(std::nullopt, TRANSPORT_CC_EXT_ID);
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(packets, false);
    CPPUNIT_ASSERT(waitFor([&] { return sender_.video->getTransportCcBandwidthShare().has_value(); }));

    sendNack(*receiver_.audio, AUDIO_SSRC, static_cast<uint16_t>(audioSequence_ - 1));
    CPPUNIT_ASSERT(waitFor([&] {
        drain(*sender_.audioIo);
        return drain(*receiver_.audioIo) == 1;
    }));
    sendRound(packets, false);
    std::optional<TransportCcBandwidthShare> share;
    CPPUNIT_ASSERT(waitFor([&] { return (share = sender_.video->getTransportCcBandwidthShare()).has_value(); }));

    // Audio from both rounds and its retry count as delivered and are reserved.
    const auto audioBitrateBps = (packets * 2 + 1) * 212 * 8;
    CPPUNIT_ASSERT(share->estimate.untrackedBitrateBps >= audioBitrateBps);
    CPPUNIT_ASSERT(share->estimate.targetBitrateBps - share->targetBitrateBps >= audioBitrateBps);
}

void
TransportCcBundleTest::feedbackForAudioWakesVideo()
{
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(5, true);
    CPPUNIT_ASSERT(sender_.video->waitForRTCP(std::chrono::seconds(5)));
    CPPUNIT_ASSERT(sender_.video->getTransportCcBandwidthShare());
}

void
TransportCcBundleTest::encryptedFeedbackIsParsedByBundle()
{
    sender_.open(DtlsSrtpContext {SRTP_SUITE, SENDER_KEY, RECEIVER_KEY});
    receiver_.open(DtlsSrtpContext {SRTP_SUITE, RECEIVER_KEY, SENDER_KEY});
    sender_.video->setTransportCcBitrate(VIDEO_BITRATE_BPS, VIDEO_MIN_BITRATE_BPS, VIDEO_MAX_BITRATE_BPS);
    sendRound(5, true);
    std::optional<TransportCcBandwidthShare> share;
    CPPUNIT_ASSERT(waitFor([&] { return (share = sender_.video->getTransportCcBandwidthShare()).has_value(); }));
    CPPUNIT_ASSERT_EQUAL(size_t(10), share->estimate.receivedPackets);
}

void
TransportCcBundleTest::standaloneIceKeepsFeedbackMediaSsrc()
{
    // The controller resets on a media SSRC change, so only bundled feedback may drop the SSRC.
    sender_.openStandalone();
    receiver_.openStandalone();
    write(*sender_.videoIo, rtpPacket(VIDEO_PT, VIDEO_SSRC, 0));
    CPPUNIT_ASSERT(waitFor([&] { return drain(*receiver_.videoIo) != 0; }));
    sendFeedback(*receiver_.video);

    std::list<TransportCcReport> reports;
    CPPUNIT_ASSERT(waitFor([&] {
        drain(*sender_.videoIo);
        reports.splice(reports.end(), sender_.video->getRtcpTransportCcReports());
        return !reports.empty();
    }));
    CPPUNIT_ASSERT_EQUAL(VIDEO_SSRC, reports.front().feedback.mediaSsrc);
}

void
TransportCcBundleTest::concurrentStreamsSendInSequenceOrder()
{
    constexpr unsigned packetsPerStream = 128;
    sender_.video->setRtpPacingBitrate(VIDEO_BITRATE_BPS);
    std::mutex mutex;
    std::vector<uint16_t> sequences;
    receiver_.close();
    receiver_.ice->setOnRecv(1, [&](unsigned char* data, size_t size) {
        // RTP header, extension header, then the only entry: transport-cc.
        if (size > 19 && ((data[1] & 0x7f) == AUDIO_PT || (data[1] & 0x7f) == VIDEO_PT)
            && data[16] == (TRANSPORT_CC_EXT_ID << 4 | 1)) {
            std::lock_guard lock(mutex);
            sequences.push_back(static_cast<uint16_t>(data[17] << 8 | data[18]));
        }
        return static_cast<ssize_t>(size);
    });

    // Race unpaced audio against each video packet while the video pacer is active.
    std::barrier nextPair(2);
    const auto send = [&](MediaIOHandle& io, uint8_t payloadType, uint32_t ssrc) {
        for (unsigned i = 0; i < packetsPerStream; ++i) {
            nextPair.arrive_and_wait();
            write(io, rtpPacket(payloadType, ssrc, static_cast<uint16_t>(i)));
        }
    };
    std::thread audio(send, std::ref(*sender_.audioIo), AUDIO_PT, AUDIO_SSRC);
    std::thread video(send, std::ref(*sender_.videoIo), VIDEO_PT, VIDEO_SSRC);
    audio.join();
    video.join();
    const auto complete = waitFor(
        [&] {
            std::lock_guard lock(mutex);
            return sequences.size() >= 2 * packetsPerStream;
        },
        std::chrono::seconds(2));
    receiver_.ice->setOnRecv(1, nullptr);

    std::lock_guard lock(mutex);
    CPPUNIT_ASSERT(complete);
    CPPUNIT_ASSERT_EQUAL(size_t(2 * packetsPerStream), sequences.size());
    for (size_t i = 1; i < sequences.size(); ++i)
        CPPUNIT_ASSERT_EQUAL(static_cast<uint16_t>(sequences[i - 1] + 1), sequences[i]);
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::TransportCcBundleTest::name());

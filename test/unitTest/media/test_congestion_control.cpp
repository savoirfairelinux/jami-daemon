#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <list>
#include <memory>
#include <vector>

#include "jami.h"
#include "media/congestion_control.h"
#include "test_runner.h"

#ifdef ENABLE_VIDEO
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>

extern "C" {
#include <libavcodec/codec_id.h>
#include <libavformat/avio.h>
}

#include "media/system_codec_container.h"
#include "media/video/video_mixer.h"
#include "media/video/video_rtp_session.h"
#endif

namespace jami {
namespace test {
namespace {

uint32_t
readUint32(const std::vector<uint8_t>& packet, size_t offset)
{
    return (uint32_t(packet[offset]) << 24) | (uint32_t(packet[offset + 1]) << 16) | (uint32_t(packet[offset + 2]) << 8)
           | uint32_t(packet[offset + 3]);
}

} // namespace

class CongestionControlTest : public CppUnit::TestFixture
{
public:
    static std::string name() { return "congestion_control"; }

    void setUp();
    void tearDown();

private:
    void createRembUsesStandardBitrateAndSsrcs();
    void createRembRejectsMissingFeedbackSsrc();
    void recognizesLegacyRembCommands();
#ifdef ENABLE_VIDEO
    void rembAdaptationUsesNegotiatedMode();
    void sendBitrateIsLimitedBySourceSize();
    void replacementTransportAcceptsRemb();
    void absoluteAdaptationNeverUsesLegacyCommands();
    void bitrateFeedbackKeepsRestartSizingBudget();
#endif
    void transportCcEstimateReducesOnDelayAndLoss();
    void transportCcEstimateIncreasesOnCleanFeedback();

    CPPUNIT_TEST_SUITE(CongestionControlTest);
    CPPUNIT_TEST(createRembUsesStandardBitrateAndSsrcs);
    CPPUNIT_TEST(createRembRejectsMissingFeedbackSsrc);
    CPPUNIT_TEST(recognizesLegacyRembCommands);
#ifdef ENABLE_VIDEO
    CPPUNIT_TEST(rembAdaptationUsesNegotiatedMode);
    CPPUNIT_TEST(sendBitrateIsLimitedBySourceSize);
    CPPUNIT_TEST(replacementTransportAcceptsRemb);
    CPPUNIT_TEST(absoluteAdaptationNeverUsesLegacyCommands);
    CPPUNIT_TEST(bitrateFeedbackKeepsRestartSizingBudget);
#endif
    CPPUNIT_TEST(transportCcEstimateReducesOnDelayAndLoss);
    CPPUNIT_TEST(transportCcEstimateIncreasesOnCleanFeedback);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(CongestionControlTest, CongestionControlTest::name());

void
CongestionControlTest::setUp()
{
    libjami::init(libjami::InitFlag(libjami::LIBJAMI_FLAG_DEBUG | libjami::LIBJAMI_FLAG_CONSOLE_LOG));
}

void
CongestionControlTest::tearDown()
{
    libjami::fini();
}

void
CongestionControlTest::createRembUsesStandardBitrateAndSsrcs()
{
    CongestionControl cc;
    constexpr uint64_t bitrateBps = 2'500'000;
    constexpr uint32_t senderSsrc = 0x12345678;
    const std::vector<uint32_t> feedbackSsrcs {0x23456789, 0x3456789a};

    auto packet = cc.createREMB(bitrateBps, senderSsrc, feedbackSsrcs);

    CPPUNIT_ASSERT_EQUAL(size_t(28), packet.size());
    CPPUNIT_ASSERT_EQUAL(uint8_t(0x8f), packet[0]);
    CPPUNIT_ASSERT_EQUAL(uint8_t(206), packet[1]);
    CPPUNIT_ASSERT_EQUAL(uint16_t(6), uint16_t((packet[2] << 8) | packet[3]));
    CPPUNIT_ASSERT_EQUAL(senderSsrc, readUint32(packet, 4));
    CPPUNIT_ASSERT_EQUAL(uint32_t(0), readUint32(packet, 8));
    CPPUNIT_ASSERT_EQUAL(uint32_t(0x52454d42), readUint32(packet, 12));
    CPPUNIT_ASSERT_EQUAL(uint8_t(feedbackSsrcs.size()), packet[16]);
    CPPUNIT_ASSERT_EQUAL(feedbackSsrcs[0], readUint32(packet, 20));
    CPPUNIT_ASSERT_EQUAL(feedbackSsrcs[1], readUint32(packet, 24));

    rtcpREMBHeader header {};
    std::memcpy(&header, packet.data(), sizeof(header));
    CPPUNIT_ASSERT_EQUAL(bitrateBps, cc.parseREMB(header));
}

void
CongestionControlTest::createRembRejectsMissingFeedbackSsrc()
{
    CongestionControl cc;
    const std::vector<uint32_t> feedbackSsrcs;

    CPPUNIT_ASSERT(cc.createREMB(500'000, 0x12345678, feedbackSsrcs).empty());
}

void
CongestionControlTest::recognizesLegacyRembCommands()
{
    CPPUNIT_ASSERT(legacyRembCommand(0x6803, true) == LegacyRembCommand::DECREASE);
    CPPUNIT_ASSERT(legacyRembCommand(0x7378, true) == LegacyRembCommand::INCREASE);
    CPPUNIT_ASSERT(legacyRembCommand(2'500'000, true) == LegacyRembCommand::NONE);
    CPPUNIT_ASSERT(legacyRembCommand(0x6803, false) == LegacyRembCommand::NONE);
    CPPUNIT_ASSERT(legacyRembCommand(0x7378, false) == LegacyRembCommand::NONE);
}

#ifdef ENABLE_VIDEO
void
CongestionControlTest::rembAdaptationUsesNegotiatedMode()
{
    struct Context
    {
        bool legacyPeer;
        bool localRemb;
        bool remoteRemb;
        bool relative;
    };
    constexpr Context contexts[] {
        {false, false, false, false},
        {false, true, true, false},
        {true, false, false, true},
        {true, true, false, true},
        {true, false, true, true},
        {true, true, true, false},
    };
    CongestionControl cc;
    video::VideoRtpSession session("remb-test", "video_0", DeviceParams {}, {});
    for (const auto& context : contexts) {
        MediaDescription local;
        MediaDescription remote;
        local.rtcp_fb_goog_remb = context.localRemb;
        remote.rtcp_fb_goog_remb = context.remoteRemb;
        session.setLegacyRembEnabled(context.legacyPeer);
        session.updateMedia(remote, local);
        for (const auto bitrateBps : {uint64_t(0x6803), uint64_t(0x7378)}) {
            const auto packet = cc.createREMB(bitrateBps, 0x12345678, {0x23456789});
            rtcpREMBHeader header {};
            std::memcpy(&header, packet.data(), sizeof(header));
            session.videoBitrateInfo_.videoBitrateCurrent = 1000;
            session.videoBitrateInfo_.videoBitrateMin = 1;
            session.videoBitrateInfo_.videoBitrateMax = 2000;
            session.lastBitrateDecrease = std::chrono::steady_clock::now() - std::chrono::minutes(1);
            session.processRembFeedback(cc.parseREMB(header));
            const unsigned expected = context.relative ? (bitrateBps == 0x6803 ? 850 : 1050)
                                                       : (bitrateBps == 0x6803 ? 27 : 30);
            CPPUNIT_ASSERT_EQUAL(expected, session.getVideoBitrateInfo().videoBitrateCurrent);
        }
    }
}

void
CongestionControlTest::sendBitrateIsLimitedBySourceSize()
{
    auto codecs = std::make_shared<SystemCodecContainer>();
    codecs->init(false);
    MediaDescription send;
    send.enabled = true;
    send.codec = codecs->searchCodecByName("H264", MEDIA_VIDEO);
    CPPUNIT_ASSERT(send.codec);

    video::VideoRtpSession session("bitrate-limit-test", "video_0", DeviceParams {}, {});
    session.updateMedia(send, send);

    const auto maxFor = [&](unsigned pixels, double frameRate = 30) {
        session.localVideoParams_.framerate = frameRate;
        session.seedVideoBitrate(pixels);
        return session.sendBitrateMax();
    };
    CPPUNIT_ASSERT_EQUAL(1000u, maxFor(640 * 360));
    CPPUNIT_ASSERT_EQUAL(1500u, maxFor(640 * 360 + 1));
    CPPUNIT_ASSERT_EQUAL(1500u, maxFor(960 * 540));
    CPPUNIT_ASSERT_EQUAL(1700u, maxFor(960 * 540 + 1));
    CPPUNIT_ASSERT_EQUAL(1700u, maxFor(1280 * 720));
    CPPUNIT_ASSERT_EQUAL(3600u, maxFor(1280 * 720 + 1));
    CPPUNIT_ASSERT_EQUAL(3600u, maxFor(1920 * 1080));
    CPPUNIT_ASSERT_EQUAL(6000u, maxFor(1920 * 1080 + 1));

    CPPUNIT_ASSERT_EQUAL(1700u, maxFor(1280 * 720, 15));
    CPPUNIT_ASSERT_EQUAL(3400u, maxFor(1280 * 720, 60));

    CPPUNIT_ASSERT_EQUAL(1700u, maxFor(1280 * 720));
    session.setNewBitrate(6000);
    CPPUNIT_ASSERT_EQUAL(1700u, session.getVideoBitrateInfo().videoBitrateCurrent);
    session.setNewBitrate(900);
    CPPUNIT_ASSERT_EQUAL(900u, session.getVideoBitrateInfo().videoBitrateCurrent);

    session.screenSharing_ = true;
    CPPUNIT_ASSERT_EQUAL(6000u, session.sendBitrateMax());
    session.screenSharing_ = false;
    CPPUNIT_ASSERT_EQUAL(1700u, session.sendBitrateMax());

    session.videoMixer_ = std::make_shared<video::VideoMixer>("bitrate-limit-test");
    CPPUNIT_ASSERT_EQUAL(6000u, session.sendBitrateMax());
    session.videoMixer_.reset();
}

CongestionControlTest::replacementTransportAcceptsRemb()
{
    // Hold the stream to exercise transport restarts without starting a camera or an RTCP thread.
    video::VideoRtpSession session("remb-restart", "video_0", DeviceParams {}, {});
    MediaDescription media;
    media.type = MEDIA_VIDEO;
    media.enabled = true;
    media.hold = true;
    media.rtcp_mux = true;
    media.rtcp_fb_goog_remb = true;
    media.codec = std::make_shared<SystemVideoCodecInfo>(96, AV_CODEC_ID_VP8, "VP8", "VP8", "libvpx");
    media.codec->bitrate = 1'000;
    media.codec->quality = SystemCodecInfo::DEFAULT_NO_QUALITY;

    asio::io_context context;
    asio::ip::udp::socket reservation(context, {asio::ip::address_v4::loopback(), 0});
    media.addr = dhtnet::IpAddr("127.0.0.1");
    media.addr.setPort(reservation.local_endpoint().port());
    reservation.close();
    session.updateMedia(media, media);

    const auto remb = CongestionControl().createREMB(500'000, 0x12345678, {0x23456789});
    const auto bitrateAfterRemb = [&] {
        CPPUNIT_ASSERT(session.socketPair_);
        auto& socket = *session.socketPair_;
        socket.setReadBlockingMode(true);
        std::unique_ptr<MediaIOHandle> io {socket.createIOContext(1500)};
        CPPUNIT_ASSERT(socket.writeRtcpData(remb.data(), static_cast<int>(remb.size())) > 0);
        std::array<uint8_t, 1500> buffer {};
        const auto received = avio_read_partial(io->getContext(), buffer.data(), static_cast<int>(buffer.size()));
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(remb.size()), received);
        session.adaptQualityAndBitrate();
        CPPUNIT_ASSERT(socket.getRtcpREMB().empty());
        return session.getVideoBitrateInfo().videoBitrateCurrent;
    };

    session.start(nullptr, nullptr);
    session.lastTransportCcEstimate_ = std::chrono::steady_clock::now();
    CPPUNIT_ASSERT_EQUAL(1'000u, bitrateAfterRemb());
    session.stop();
    session.start(nullptr, nullptr);
    CPPUNIT_ASSERT_EQUAL(500u, bitrateAfterRemb());
}

void
CongestionControlTest::absoluteAdaptationNeverUsesLegacyCommands()
{
    video::VideoRtpSession session("absolute-bitrate-test", "video_0", DeviceParams {}, {});
    session.setLegacyRembEnabled(true);
    session.videoBitrateInfo_.videoBitrateMin = 1;
    session.videoBitrateInfo_.videoBitrateMax = 2000;
    for (const auto bitrateBps : {uint64_t(0x6803), uint64_t(0x7378)}) {
        session.videoBitrateInfo_.videoBitrateCurrent = 1000;
        session.applyAbsoluteBitrate(bitrateBps);
        CPPUNIT_ASSERT_EQUAL(bitrateBps == 0x6803 ? 27u : 30u, session.getVideoBitrateInfo().videoBitrateCurrent);
    }
    session.videoBitrateInfo_.videoBitrateMin = 100;
    session.applyAbsoluteBitrate(0x6803);
    CPPUNIT_ASSERT_EQUAL(100u, session.getVideoBitrateInfo().videoBitrateCurrent);
}

void
CongestionControlTest::bitrateFeedbackKeepsRestartSizingBudget()
{
    auto codecs = std::make_shared<SystemCodecContainer>();
    codecs->init(false);
    auto h264Codec = std::static_pointer_cast<SystemVideoCodecInfo>(codecs->searchCodecByName("H264", MEDIA_VIDEO));
    CPPUNIT_ASSERT(h264Codec);

    video::VideoRtpSession session("restart-dim-test", "video_0", DeviceParams {}, {});
    MediaDescription send;
    send.enabled = true;
    send.codec = h264Codec;
    MediaDescription receive;
    receive.codec = h264Codec;
    session.updateMedia(send, receive);

    session.seedVideoBitrate(1280 * 720);
    const auto initialSeeded = session.seededVideoBitrate_;
    CPPUNIT_ASSERT(initialSeeded > 0);
    CPPUNIT_ASSERT_EQUAL(initialSeeded, session.getVideoBitrateInfo().videoBitrateCurrent);

    // Congestion feedback updates the live target bitrate without mutating the
    // initial sizing budget used when a sender restarts for the same source.
    session.setNewBitrate(300);
    CPPUNIT_ASSERT_EQUAL(300u, session.getVideoBitrateInfo().videoBitrateCurrent);
    CPPUNIT_ASSERT_EQUAL(initialSeeded, session.seededVideoBitrate_);

    session.setNewBitrate(1300);
    CPPUNIT_ASSERT_EQUAL(1300u, session.getVideoBitrateInfo().videoBitrateCurrent);
    CPPUNIT_ASSERT_EQUAL(initialSeeded, session.seededVideoBitrate_);

    // A genuine source resolution change re-seeds the sizing budget.
    session.seedVideoBitrate(1920 * 1080);
    CPPUNIT_ASSERT(session.seededVideoBitrate_ > initialSeeded);
}
#endif

void
CongestionControlTest::transportCcEstimateReducesOnDelayAndLoss()
{
    CongestionControl cc;
    TransportCcReport report;
    report.packets = {{100, TransportCcPacketStatus::SmallDelta, 1200, 0, 0},
                      {101, TransportCcPacketStatus::SmallDelta, 1200, 10'000, 35'000},
                      {102, TransportCcPacketStatus::NotReceived, 1200, 20'000, 0}};

    const auto estimate = cc.estimateTransportCcBitrate(1'000'000, std::list<TransportCcReport> {report});

    CPPUNIT_ASSERT(estimate);
    CPPUNIT_ASSERT(estimate->bitrateBps < 1'000'000);
    CPPUNIT_ASSERT(estimate->packetLoss > 30.0f);
    CPPUNIT_ASSERT(estimate->delayTrendUs > 0);
}

void
CongestionControlTest::transportCcEstimateIncreasesOnCleanFeedback()
{
    CongestionControl cc;
    TransportCcReport report;
    report.packets = {{200, TransportCcPacketStatus::SmallDelta, 1200, 0, 0},
                      {201, TransportCcPacketStatus::SmallDelta, 1200, 10'000, 10'000},
                      {202, TransportCcPacketStatus::SmallDelta, 1200, 20'000, 20'000},
                      {203, TransportCcPacketStatus::SmallDelta, 1200, 30'000, 30'000}};

    const auto estimate = cc.estimateTransportCcBitrate(1'000'000, std::list<TransportCcReport> {report});

    CPPUNIT_ASSERT(estimate);
    CPPUNIT_ASSERT(estimate->bitrateBps > 1'000'000);
    CPPUNIT_ASSERT_EQUAL(0.0f, estimate->packetLoss);
    CPPUNIT_ASSERT_EQUAL(int64_t(0), estimate->delayTrendUs);
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::CongestionControlTest::name());

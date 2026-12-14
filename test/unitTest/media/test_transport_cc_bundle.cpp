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

#include <chrono>
#include <cstdint>
#include <list>
#include <memory>
#include <thread>
#include <vector>

#include "media/media_io_handle.h"
#include "media/socket_pair.h"
#include "media/transport_cc_controller.h"
#include "test_runner.h"

namespace jami {
namespace test {
namespace {

constexpr unsigned TRANSPORT_CC_EXT_ID = 5;
constexpr uint8_t AUDIO_PT = 111;
constexpr uint8_t VIDEO_PT = 96;
constexpr uint32_t AUDIO_SSRC = 0x1111;
constexpr uint32_t VIDEO_SSRC = 0x2222;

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

    void open()
    {
        bundle = SocketPair::createBundleContext(std::make_unique<dhtnet::IceSocket>(ice, 1), nullptr, true);
        audio = std::make_unique<SocketPair>(bundle, true, AUDIO_PT);
        video = std::make_unique<SocketPair>(bundle, true, VIDEO_PT);
        for (auto* socketPair : {audio.get(), video.get()}) {
            socketPair->setTransportCcExtension(TRANSPORT_CC_EXT_ID, TRANSPORT_CC_EXT_ID);
            socketPair->setReadBlockingMode(false);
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

} // namespace

class TransportCcBundleTest : public CppUnit::TestFixture
{
public:
    static std::string name() { return "transport_cc_bundle"; }

    void setUp() override;
    void tearDown() override;

private:
    void videoSessionSeesFeedbackFromAllBundledSessions();
    void standaloneIceKeepsFeedbackMediaSsrc();

    CPPUNIT_TEST_SUITE(TransportCcBundleTest);
    CPPUNIT_TEST(videoSessionSeesFeedbackFromAllBundledSessions);
    CPPUNIT_TEST(standaloneIceKeepsFeedbackMediaSsrc);
    CPPUNIT_TEST_SUITE_END();

    std::shared_ptr<dhtnet::IceTransportFactory> factory_;
    Endpoint sender_;
    Endpoint receiver_;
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
}

void
TransportCcBundleTest::videoSessionSeesFeedbackFromAllBundledSessions()
{
    // Audio and video share one transport-wide sequence space. The receiver's audio and video
    // sessions each drain the shared receive list into their own feedback, and the sender routes
    // each feedback to the session whose SSRC it references.
    constexpr unsigned rounds = 6;
    constexpr unsigned packetsPerSession = 5;
    uint16_t audioSequence = 0;
    uint16_t videoSequence = 0;
    std::list<TransportCcReport> reports;
    size_t receivedPackets = 0;
    size_t reportedPackets = 0;
    for (unsigned round = 0; round < rounds; ++round) {
        for (unsigned i = 0; i < packetsPerSession; ++i) {
            write(*sender_.audioIo, rtpPacket(AUDIO_PT, AUDIO_SSRC, audioSequence++));
            write(*sender_.videoIo, rtpPacket(VIDEO_PT, VIDEO_SSRC, videoSequence++));
        }
        const auto sentPackets = (round + 1) * packetsPerSession * 2;
        CPPUNIT_ASSERT(waitFor([&] {
            receivedPackets += drain(*receiver_.audioIo) + drain(*receiver_.videoIo);
            return receivedPackets == sentPackets;
        }));
        sendFeedback(round % 2 ? *receiver_.audio : *receiver_.video);
        // Without shared reports, feedback addressed to audio never reaches the video session.
        waitFor(
            [&] {
                drain(*sender_.audioIo);
                drain(*sender_.videoIo);
                for (const auto& report : sender_.video->getRtcpTransportCcReports()) {
                    reportedPackets += report.packets.size();
                    reports.push_back(report);
                }
                return reportedPackets == sentPackets;
            },
            std::chrono::seconds(2));
    }

    CPPUNIT_ASSERT_EQUAL(size_t(rounds * packetsPerSession * 2), reportedPackets);

    TransportCcController controller;
    const auto estimate = controller.update(1'000'000, reports);
    CPPUNIT_ASSERT(estimate);
    CPPUNIT_ASSERT_EQUAL(size_t(0), estimate->missingFeedbackReports);
    CPPUNIT_ASSERT_EQUAL(size_t(0), estimate->lostPackets);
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

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::TransportCcBundleTest::name());

#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <dhtnet/ip_utils.h>
#include <dhtnet/ice_socket.h>
#include <dhtnet/ice_transport.h>
#include <dhtnet/ice_transport_factory.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <fmt/format.h>

#include "jami.h"
#include "media/dtls_srtp.h"
#include "media/socket_pair.h"
#include "test_runner.h"

namespace jami {
namespace test {

#ifndef _WIN32
namespace {

using namespace std::chrono_literals;

template<typename Predicate>
bool
waitFor(Predicate predicate)
{
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

dhtnet::IceCandidate
hostCandidate(const dhtnet::IceTransport& ice)
{
    for (const auto& line : ice.getLocalCandidates(1)) {
        dhtnet::IceCandidate candidate;
        if (ice.parseIceAttributeLine(0, line, candidate) && candidate.type == PJ_ICE_CAND_TYPE_HOST
            && candidate.addr.addr.sa_family == pj_AF_INET())
            return candidate;
    }
    throw std::runtime_error("No IPv4 host candidate");
}

// Relays UDP between two ICE agents and drops the first final DTLS flight of the passive one.
class LossyRelay
{
public:
    LossyRelay(const dhtnet::IceCandidate& active, const dhtnet::IceCandidate& passive)
        : active_(loopback(active.addr.ipv4.sin_port))
        , passive_(loopback(passive.addr.ipv4.sin_port))
        , asActive_(openSocket())
        , asPassive_(openSocket())
        , thread_([this] { run(); })
    {}

    ~LossyRelay()
    {
        stop_ = true;
        thread_.join();
        ::close(asActive_);
        ::close(asPassive_);
    }

    dhtnet::IceCandidate activeCandidate(dhtnet::IceCandidate candidate) const { return behind(candidate, asActive_); }
    dhtnet::IceCandidate passiveCandidate(dhtnet::IceCandidate candidate) const
    {
        return behind(candidate, asPassive_);
    }
    unsigned finalFlights() const { return finalFlights_; }

private:
    static sockaddr_in loopback(in_port_t port)
    {
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = port;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return addr;
    }

    static int openSocket()
    {
        const auto addr = loopback(0);
        const auto fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0 || ::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0)
            throw std::runtime_error("Unable to open relay socket");
        return fd;
    }

    static dhtnet::IceCandidate behind(dhtnet::IceCandidate candidate, int fd)
    {
        sockaddr_in addr {};
        socklen_t len = sizeof(addr);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
        candidate.addr.ipv4.sin_port = addr.sin_port;
        candidate.addr.ipv4.sin_addr.s_addr = addr.sin_addr.s_addr;
        candidate.base_addr = candidate.addr;
        return candidate;
    }

    bool isLost(const uint8_t* buf, size_t len)
    {
        constexpr uint8_t changeCipherSpec = 20, handshake = 22;
        if (len < 5)
            return false;
        if (buf[0] == changeCipherSpec)
            dropping_ = ++finalFlights_ == 1;
        const bool encryptedHandshake = buf[0] == handshake && buf[4] == 1;
        return dropping_ && (buf[0] == changeCipherSpec || encryptedHandshake);
    }

    void run()
    {
        std::array<uint8_t, 2048> buf;
        std::array<pollfd, 2> fds {pollfd {asActive_, POLLIN, 0}, pollfd {asPassive_, POLLIN, 0}};
        while (!stop_) {
            if (::poll(fds.data(), fds.size(), 20) <= 0)
                continue;
            for (const auto& fd : fds) {
                if (!(fd.revents & POLLIN))
                    continue;
                const auto len = ::recv(fd.fd, buf.data(), buf.size(), 0);
                const bool fromPassive = fd.fd == asActive_;
                if (len <= 0 || (fromPassive && isLost(buf.data(), len)))
                    continue;
                const auto& to = fromPassive ? active_ : passive_;
                ::sendto(fromPassive ? asPassive_ : asActive_,
                         buf.data(),
                         len,
                         0,
                         reinterpret_cast<const sockaddr*>(&to),
                         sizeof(to));
            }
        }
    }

    const sockaddr_in active_;
    const sockaddr_in passive_;
    const int asActive_;
    const int asPassive_;
    std::atomic_uint finalFlights_ {0};
    bool dropping_ {false};
    std::atomic_bool stop_ {false};
    std::thread thread_;
};

} // namespace
#endif

class DtlsDemuxTest : public CppUnit::TestFixture
{
public:
    static std::string name() { return "dtls_demux"; }
    void setUp();
    void tearDown();

private:
    void dtlsRecordsAreAccepted();
    void srtpAndStunPacketsAreRejected();
    void dtlsContextIsReusableForIceRestart();
    void fingerprintsSupportSha384AndSha512();
    void unsupportedFingerprintHashIsRejected();
#ifndef _WIN32
    void lostFinalFlightIsResentOnBundle();
    void lostFinalFlightIsResentOnSeparateSocket();
    void testLostFinalFlight(bool bundled);
#endif

    CPPUNIT_TEST_SUITE(DtlsDemuxTest);
    CPPUNIT_TEST(dtlsRecordsAreAccepted);
    CPPUNIT_TEST(srtpAndStunPacketsAreRejected);
    CPPUNIT_TEST(dtlsContextIsReusableForIceRestart);
    CPPUNIT_TEST(fingerprintsSupportSha384AndSha512);
    CPPUNIT_TEST(unsupportedFingerprintHashIsRejected);
#ifndef _WIN32
    CPPUNIT_TEST(lostFinalFlightIsResentOnBundle);
    CPPUNIT_TEST(lostFinalFlightIsResentOnSeparateSocket);
#endif
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(DtlsDemuxTest, DtlsDemuxTest::name());

void
DtlsDemuxTest::setUp()
{
    libjami::init(libjami::InitFlag(libjami::LIBJAMI_FLAG_DEBUG | libjami::LIBJAMI_FLAG_CONSOLE_LOG));
}

void
DtlsDemuxTest::tearDown()
{
    libjami::fini();
}

void
DtlsDemuxTest::dtlsRecordsAreAccepted()
{
    // RFC 5764 §5.1.2: first byte in [20..63] is DTLS.
    const std::array<uint8_t, 13> changeCipherSpec {20, 0xfe, 0xfd};
    const std::array<uint8_t, 13> alert {21, 0xfe, 0xfd};
    const std::array<uint8_t, 13> handshake {22, 0xfe, 0xfd};
    const std::array<uint8_t, 13> applicationData {23, 0xfe, 0xfd};

    CPPUNIT_ASSERT(isDtlsPacket(changeCipherSpec.data(), changeCipherSpec.size()));
    CPPUNIT_ASSERT(isDtlsPacket(alert.data(), alert.size()));
    CPPUNIT_ASSERT(isDtlsPacket(handshake.data(), handshake.size()));
    CPPUNIT_ASSERT(isDtlsPacket(applicationData.data(), applicationData.size()));
}

void
DtlsDemuxTest::srtpAndStunPacketsAreRejected()
{
    // RTP/SRTP: first byte is 128..191 (version 2).
    const std::array<uint8_t, 12> srtp {0x80, 0x6f, 0x00, 0x01};
    // RTCP/SRTCP: first byte is also in the RTP range.
    const std::array<uint8_t, 8> srtcp {0x81, 0xc8, 0x00, 0x01};
    // STUN: first byte is 0..3.
    const std::array<uint8_t, 20> stun {0x00, 0x01, 0x00, 0x00};
    // ZRTP/other: first byte 16..19 is not DTLS.
    const std::array<uint8_t, 12> zrtp {0x10, 0x00};
    // Empty packets are not DTLS.
    CPPUNIT_ASSERT(!isDtlsPacket(srtp.data(), srtp.size()));
    CPPUNIT_ASSERT(!isDtlsPacket(srtcp.data(), srtcp.size()));
    CPPUNIT_ASSERT(!isDtlsPacket(stun.data(), stun.size()));
    CPPUNIT_ASSERT(!isDtlsPacket(zrtp.data(), zrtp.size()));
    CPPUNIT_ASSERT(!isDtlsPacket(srtp.data(), 0));
}

void
DtlsDemuxTest::dtlsContextIsReusableForIceRestart()
{
    DtlsSrtpSession session {
        DtlsSetup::PASSIVE,
        "SHA-256",
        "AA:BB:CC",
        {"SRTP_AES128_CM_SHA1_80", "outbound", "inbound"},
    };

    CPPUNIT_ASSERT(session.matches(DtlsSetup::PASSIVE, "sha-256", "AA:BB:CC"));
    CPPUNIT_ASSERT(!session.matches(DtlsSetup::ACTIVE, "sha-256", "AA:BB:CC"));
    CPPUNIT_ASSERT(!session.matches(DtlsSetup::PASSIVE, "sha-256", "DD:EE:FF"));
}

void
DtlsDemuxTest::fingerprintsSupportSha384AndSha512()
{
    const auto identity = generateDtlsSrtpIdentity();
    for (const auto& [hash, digest] : {std::pair {"sha-384", GNUTLS_DIG_SHA384},
                                     std::pair {"sHa-512", GNUTLS_DIG_SHA512}}) {
        std::array<unsigned char, 64> raw {};
        size_t rawSize = raw.size();
        CPPUNIT_ASSERT_EQUAL(GNUTLS_E_SUCCESS,
                             gnutls_x509_crt_get_fingerprint(identity.second->cert,
                                                             digest,
                                                             raw.data(),
                                                             &rawSize));
        const auto fingerprint = getDtlsFingerprint(*identity.second, hash);
        CPPUNIT_ASSERT_EQUAL(rawSize * 3 - 1, fingerprint.size());
        for (size_t i = 0; i < rawSize; ++i) {
            CPPUNIT_ASSERT_EQUAL(fmt::format("{:02X}", raw[i]), fingerprint.substr(i * 3, 2));
            if (i != 0)
                CPPUNIT_ASSERT_EQUAL(':', fingerprint[i * 3 - 1]);
        }
    }
}

void
DtlsDemuxTest::unsupportedFingerprintHashIsRejected()
{
    const auto identity = generateDtlsSrtpIdentity();
    CPPUNIT_ASSERT_THROW(getDtlsFingerprint(*identity.second, "unknown"), std::runtime_error);
}

#ifndef _WIN32
void
DtlsDemuxTest::lostFinalFlightIsResentOnBundle()
{
    testLostFinalFlight(true);
}

void
DtlsDemuxTest::lostFinalFlightIsResentOnSeparateSocket()
{
    testLostFinalFlight(false);
}

void
DtlsDemuxTest::testLostFinalFlight(bool bundled)
{
    auto factory = std::make_shared<dhtnet::IceTransportFactory>();
    dhtnet::IceTransportOptions options;
    options.factory = factory;
    auto activeIce = factory->createTransport("dtls-active");
    activeIce->initIceInstance(options);
    options.master = false;
    auto passiveIce = factory->createTransport("dtls-passive");
    passiveIce->initIceInstance(options);
    CPPUNIT_ASSERT(activeIce->waitForInitialization(10s));
    CPPUNIT_ASSERT(passiveIce->waitForInitialization(10s));

    const auto activeCandidate = hostCandidate(*activeIce);
    const auto passiveCandidate = hostCandidate(*passiveIce);
    LossyRelay relay(activeCandidate, passiveCandidate);
    CPPUNIT_ASSERT(activeIce->startIce(passiveIce->getLocalAttributes(), {relay.passiveCandidate(passiveCandidate)}));
    CPPUNIT_ASSERT(passiveIce->startIce(activeIce->getLocalAttributes(), {relay.activeCandidate(activeCandidate)}));
    CPPUNIT_ASSERT(waitFor([&] { return activeIce->isRunning() && passiveIce->isRunning(); }));

    const auto activeIdentity = generateDtlsSrtpIdentity();
    const auto passiveIdentity = generateDtlsSrtpIdentity();
    const auto activeFingerprint = getDtlsFingerprint(*activeIdentity.second);
    const auto passiveFingerprint = getDtlsFingerprint(*passiveIdentity.second);
    auto abort = std::make_shared<std::atomic_bool>(false);

    auto active = std::async(std::launch::async, [&]() -> std::optional<DtlsSrtpContext> {
        try {
            dhtnet::IceSocket socket(activeIce, 1);
            return negotiateDtlsSrtp(socket,
                                     DtlsSetup::ACTIVE,
                                     "SHA-256",
                                     passiveFingerprint,
                                     activeIdentity.second,
                                     activeIdentity.first,
                                     abort)
                .context;
        } catch (const std::exception&) {
            return std::nullopt;
        }
    });

    DtlsSrtpContext passive;
    std::unique_ptr<SocketPair> socketPair;
    auto socket = std::make_unique<dhtnet::IceSocket>(passiveIce, 1);
    if (bundled) {
        auto bundle = SocketPair::createBundleContext(std::move(socket), nullptr, true, false);
        passive = SocketPair::ensureBundleDtlsContext(bundle,
                                                      DtlsSetup::PASSIVE,
                                                      "SHA-256",
                                                      activeFingerprint,
                                                      passiveIdentity.second,
                                                      passiveIdentity.first,
                                                      abort);
        socketPair = std::make_unique<SocketPair>(bundle, true);
    } else {
        auto negotiation = negotiateDtlsSrtp(*socket,
                                             DtlsSetup::PASSIVE,
                                             "SHA-256",
                                             activeFingerprint,
                                             passiveIdentity.second,
                                             passiveIdentity.first,
                                             abort);
        passive = negotiation.context;
        socketPair = std::make_unique<SocketPair>(std::move(socket), nullptr, std::move(negotiation.association), true);
    }

    active.wait_for(15s);
    *abort = true;
    const auto connected = active.get();
    CPPUNIT_ASSERT(connected);
    CPPUNIT_ASSERT_EQUAL(passive.suite, connected->suite);
    CPPUNIT_ASSERT_EQUAL(passive.inboundKeyInfo, connected->outboundKeyInfo);
    CPPUNIT_ASSERT_EQUAL(passive.outboundKeyInfo, connected->inboundKeyInfo);
    CPPUNIT_ASSERT(relay.finalFlights() >= 2);
}
#endif

} // namespace test
} // namespace jami

JAMI_TEST_RUNNER(jami::test::DtlsDemuxTest::name());

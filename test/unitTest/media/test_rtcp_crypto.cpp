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
#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fmt/format.h>

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
#include "media/srtp.h"
}

#include "media/media_io_handle.h"
#include "media/socket_pair.h"
#include "media/transport_cc.h"
#include "test_runner.h"

namespace jami {
namespace test {
namespace {

constexpr const char* SRTP_SUITE = "AES_CM_128_HMAC_SHA1_80";
// base64 of a 16-byte master key followed by a 14-byte master salt.
constexpr const char* SRTP_PARAMS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmn";
constexpr int SRTCP_OVERHEAD = 4 /* SRTCP index */ + 10 /* HMAC-SHA1-80 */;

class UdpSocket
{
public:
    UdpSocket()
    {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        CPPUNIT_ASSERT(fd_ >= 0);

        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        CPPUNIT_ASSERT_EQUAL(0, ::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));

        socklen_t len = sizeof(addr);
        CPPUNIT_ASSERT_EQUAL(0, ::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len));
        port_ = ntohs(addr.sin_port);

        timeval timeout {2, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    }

    ~UdpSocket()
    {
        if (fd_ >= 0)
            ::close(fd_);
    }

    uint16_t port() const { return port_; }

    std::vector<uint8_t> receive()
    {
        std::vector<uint8_t> buffer(2048);
        const auto received = ::recv(fd_, buffer.data(), buffer.size(), 0);
        CPPUNIT_ASSERT(received > 0);
        buffer.resize(static_cast<size_t>(received));
        return buffer;
    }

    void sendTo(uint16_t port, const std::vector<uint8_t>& packet)
    {
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        CPPUNIT_ASSERT_EQUAL(static_cast<ssize_t>(packet.size()),
                             ::sendto(fd_,
                                      packet.data(),
                                      packet.size(),
                                      0,
                                      reinterpret_cast<sockaddr*>(&addr),
                                      sizeof(addr)));
    }

private:
    int fd_ {-1};
    uint16_t port_ {};
};

std::vector<uint8_t>
createTransportCcFeedback()
{
    TransportCcFeedback feedback;
    feedback.senderSsrc = 0x11223344;
    feedback.mediaSsrc = 0x55667788;
    feedback.baseSequenceNumber = 1;
    feedback.referenceTime = 0x345678;
    feedback.packets = {{1, TransportCcPacketStatus::SmallDelta, 12}};
    return createTransportCcFeedbackPacket(feedback);
}

uint16_t
reserveEphemeralPort()
{
    // Bind then release a loopback port; the small reuse race is acceptable
    // for tests.
    UdpSocket socket;
    return socket.port();
}

std::vector<uint8_t>
protectRtcp(const std::vector<uint8_t>& packet)
{
    SRTPContext context {};
    CPPUNIT_ASSERT_EQUAL(0, jami_srtp_set_crypto(&context, SRTP_SUITE, SRTP_PARAMS));
    std::vector<uint8_t> encrypted(packet.size() + SRTCP_OVERHEAD);
    const auto encryptedSize = jami_srtp_encrypt(&context,
                                                 packet.data(),
                                                 static_cast<int>(packet.size()),
                                                 encrypted.data(),
                                                 static_cast<int>(encrypted.size()));
    jami_srtp_free(&context);
    CPPUNIT_ASSERT_EQUAL(packet.size() + SRTCP_OVERHEAD, static_cast<size_t>(encryptedSize));
    encrypted.resize(static_cast<size_t>(encryptedSize));
    return encrypted;
}

std::vector<uint8_t>
protectRtp(const std::vector<uint8_t>& packet)
{
    SRTPContext context {};
    CPPUNIT_ASSERT_EQUAL(0, jami_srtp_set_crypto(&context, SRTP_SUITE, SRTP_PARAMS));
    std::vector<uint8_t> encrypted(packet.size() + 10);
    const auto encryptedSize = jami_srtp_encrypt(&context,
                                                 packet.data(),
                                                 static_cast<int>(packet.size()),
                                                 encrypted.data(),
                                                 static_cast<int>(encrypted.size()));
    jami_srtp_free(&context);
    CPPUNIT_ASSERT_EQUAL(packet.size() + 10, static_cast<size_t>(encryptedSize));
    encrypted.resize(static_cast<size_t>(encryptedSize));
    return encrypted;
}

std::vector<uint8_t>
rtpPacket(uint16_t sequence)
{
    std::vector<uint8_t> packet(16, 0);
    packet[0] = 0x80;
    packet[1] = 96;
    packet[2] = sequence >> 8;
    packet[3] = sequence & 0xff;
    packet[8] = 0x11;
    packet[9] = 0x22;
    packet[10] = 0x33;
    packet[11] = 0x44;
    packet[12] = 0xde;
    packet[13] = 0xad;
    packet[14] = 0xbe;
    packet[15] = 0xef;
    return packet;
}

std::vector<uint8_t>
genericNack(uint16_t sequence, uint16_t bitmask = 0)
{
    return {
        0x81,
        205,
        0x00,
        0x03,
        0x11,
        0x22,
        0x33,
        0x44,
        0x11,
        0x22,
        0x33,
        0x44,
        static_cast<uint8_t>(sequence >> 8),
        static_cast<uint8_t>(sequence),
        static_cast<uint8_t>(bitmask >> 8),
        static_cast<uint8_t>(bitmask),
    };
}

} // namespace

class RtcpCryptoTest : public CppUnit::TestFixture
{
public:
    static std::string name() { return "rtcp_crypto"; }

private:
    void srtcpRoundTripProtectsRtcpPackets();
    void rtcpProtectionEncryptsOutgoingRtcp();
    void legacyPeersStillReceivePlaintextRtcp();
    void encryptedIncomingPliTriggersKeyframeCallback();
    void plaintextIncomingPliStillTriggersKeyframeCallback();
    void corruptedSrtcpDoesNotEndLiveStream();
    void rtcpByeDoesNotEndLiveStream();
    void rtcpByeFilteringPreservesMalformedCompoundPackets();
    void replayedRtpDoesNotEndStream();
    void genericNackRetransmitsRtp();
    void missingNackPacketRequestsKeyframe();
    void transportCcUsesMidPadding();
    void transportCcFeedbackPreservesUnreportedPackets();
    void transportCcReportKeepsReceiveDeltaWithoutSendHistory();
    void transportCcReportUnwrapsReferenceTime();
    void stoppedReadIsCancelled();
    void rtcpWaitWakesOncePerReport();

    CPPUNIT_TEST_SUITE(RtcpCryptoTest);
    CPPUNIT_TEST(srtcpRoundTripProtectsRtcpPackets);
    CPPUNIT_TEST(rtcpProtectionEncryptsOutgoingRtcp);
    CPPUNIT_TEST(legacyPeersStillReceivePlaintextRtcp);
    CPPUNIT_TEST(encryptedIncomingPliTriggersKeyframeCallback);
    CPPUNIT_TEST(plaintextIncomingPliStillTriggersKeyframeCallback);
    CPPUNIT_TEST(corruptedSrtcpDoesNotEndLiveStream);
    CPPUNIT_TEST(rtcpByeDoesNotEndLiveStream);
    CPPUNIT_TEST(rtcpByeFilteringPreservesMalformedCompoundPackets);
    CPPUNIT_TEST(replayedRtpDoesNotEndStream);
    CPPUNIT_TEST(genericNackRetransmitsRtp);
    CPPUNIT_TEST(missingNackPacketRequestsKeyframe);
    CPPUNIT_TEST(transportCcUsesMidPadding);
    CPPUNIT_TEST(transportCcFeedbackPreservesUnreportedPackets);
    CPPUNIT_TEST(transportCcReportKeepsReceiveDeltaWithoutSendHistory);
    CPPUNIT_TEST(transportCcReportUnwrapsReferenceTime);
    CPPUNIT_TEST(stoppedReadIsCancelled);
    CPPUNIT_TEST(rtcpWaitWakesOncePerReport);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(RtcpCryptoTest, RtcpCryptoTest::name());

void
RtcpCryptoTest::transportCcFeedbackPreservesUnreportedPackets()
{
    for (const auto& [baseSequence, tailOffset] : {std::pair {uint16_t(100), 512}, std::pair {uint16_t(65500), 1024}}) {
        UdpSocket remote;
        const auto localRtpPort = reserveEphemeralPort();
        const dhtnet::IpAddr destination {fmt::format("127.0.0.1:{}", remote.port())};
        SocketPair socketPair(destination, destination, localRtpPort, reserveEphemeralPort());
        socketPair.setTransportCcExtension(3, 3);
        socketPair.setReadBlockingMode(true);
        std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};

        const auto receivePacket = [&](uint16_t sequence) {
            auto packet = rtpPacket(sequence);
            packet[0] |= 0x10;
            packet.insert(packet.begin() + 12,
                          {0xbe,
                           0xde,
                           0x00,
                           0x01,
                           0x31,
                           static_cast<uint8_t>(sequence >> 8),
                           static_cast<uint8_t>(sequence),
                           0x00});
            remote.sendTo(localRtpPort, packet);
            std::vector<uint8_t> buffer(2048);
            CPPUNIT_ASSERT_EQUAL(static_cast<int>(packet.size()),
                                 avio_read_partial(ioHandle->getContext(),
                                                   buffer.data(),
                                                   static_cast<int>(buffer.size())));
        };
        for (const auto offset : {0, 1, tailOffset, tailOffset + 1})
            receivePacket(static_cast<uint16_t>(baseSequence + offset));

        const auto firstPacket = socketPair.createRtcpTransportCcFeedback(1, 0x11223344);
        const auto first = parseTransportCcFeedbackPacket(firstPacket.data(), firstPacket.size());
        CPPUNIT_ASSERT(first);
        CPPUNIT_ASSERT_EQUAL(baseSequence, first->baseSequenceNumber);
        CPPUNIT_ASSERT_EQUAL(uint8_t(0), first->feedbackPacketCount);
        CPPUNIT_ASSERT_EQUAL(size_t(512), first->packets.size());
        for (size_t i = 0; i < first->packets.size(); ++i) {
            CPPUNIT_ASSERT_EQUAL(static_cast<uint16_t>(baseSequence + i), first->packets[i].sequenceNumber);
            CPPUNIT_ASSERT_EQUAL(i >= 2, first->packets[i].status == TransportCcPacketStatus::NotReceived);
        }

        const auto lateOffset = tailOffset > 512 ? 2 : 0;
        if (lateOffset)
            receivePacket(static_cast<uint16_t>(baseSequence + tailOffset - lateOffset));
        receivePacket(static_cast<uint16_t>(baseSequence + tailOffset + 2));
        const auto secondPacket = socketPair.createRtcpTransportCcFeedback(1, 0x11223344);
        const auto second = parseTransportCcFeedbackPacket(secondPacket.data(), secondPacket.size());
        CPPUNIT_ASSERT(second);
        const auto secondBase = static_cast<uint16_t>(baseSequence + tailOffset - lateOffset);
        CPPUNIT_ASSERT_EQUAL(secondBase, second->baseSequenceNumber);
        CPPUNIT_ASSERT_EQUAL(uint8_t(1), second->feedbackPacketCount);
        CPPUNIT_ASSERT_EQUAL(static_cast<size_t>(3 + lateOffset), second->packets.size());
        for (size_t i = 0; i < second->packets.size(); ++i) {
            CPPUNIT_ASSERT_EQUAL(static_cast<uint16_t>(secondBase + i), second->packets[i].sequenceNumber);
            CPPUNIT_ASSERT_EQUAL(lateOffset != 0 && i == 1,
                                 second->packets[i].status == TransportCcPacketStatus::NotReceived);
        }
        CPPUNIT_ASSERT(socketPair.createRtcpTransportCcFeedback(1, 0x11223344).empty());

        for (const auto reportedOffset : {1, 2})
            receivePacket(static_cast<uint16_t>(baseSequence + reportedOffset));
        CPPUNIT_ASSERT(socketPair.createRtcpTransportCcFeedback(1, 0x11223344).empty());

        const auto expectSingle = [&](uint16_t sequence) {
            const auto packet = socketPair.createRtcpTransportCcFeedback(1, 0x11223344);
            const auto report = parseTransportCcFeedbackPacket(packet.data(), packet.size());
            CPPUNIT_ASSERT(report);
            CPPUNIT_ASSERT_EQUAL(sequence, report->baseSequenceNumber);
            CPPUNIT_ASSERT_EQUAL(size_t(1), report->packets.size());
            CPPUNIT_ASSERT(report->packets.front().status != TransportCcPacketStatus::NotReceived);
        };
        const auto newSequence = static_cast<uint16_t>(baseSequence + tailOffset + 3);
        receivePacket(newSequence);
        expectSingle(newSequence);

        // Neither the prefix nor the gap between reports has ever had a status.
        const auto prefix = static_cast<uint16_t>(baseSequence - 1);
        const auto gap = static_cast<uint16_t>(newSequence + 1);
        const auto afterGap = static_cast<uint16_t>(newSequence + 2);
        const auto fresh = static_cast<uint16_t>(newSequence + 3);
        receivePacket(afterGap);
        expectSingle(afterGap);

        // Keep those late arrivals separate from fresh feedback, without reporting intervening packets lost.
        for (const auto sequence : {gap, fresh, prefix})
            receivePacket(sequence);
        for (const auto sequence : {prefix, gap, fresh})
            expectSingle(sequence);
        for (const auto sequence : {prefix, gap, afterGap, fresh})
            receivePacket(sequence);
        CPPUNIT_ASSERT(socketPair.createRtcpTransportCcFeedback(1, 0x11223344).empty());
    }
}

void
RtcpCryptoTest::srtcpRoundTripProtectsRtcpPackets()
{
    const auto pli = SocketPair::createRtcpPli(0x11223344, 0x55667788);
    const auto encrypted = protectRtcp(pli);

    // RFC 3711 3.4: SRTCP appends an index (with the E-bit set when the
    // payload is encrypted) and an authentication tag.
    CPPUNIT_ASSERT_EQUAL(pli.size() + SRTCP_OVERHEAD, encrypted.size());
    CPPUNIT_ASSERT(std::memcmp(encrypted.data(), pli.data(), 8) == 0); // Header stays clear
    CPPUNIT_ASSERT(std::memcmp(encrypted.data() + 8, pli.data() + 8, 4) != 0);
    CPPUNIT_ASSERT_EQUAL(uint8_t(0x80), uint8_t(encrypted[pli.size()] & 0x80)); // E-bit

    SRTPContext decryptContext {};
    CPPUNIT_ASSERT_EQUAL(0, jami_srtp_set_crypto(&decryptContext, SRTP_SUITE, SRTP_PARAMS));
    std::vector<uint8_t> decrypted(encrypted);
    int decryptedSize = static_cast<int>(decrypted.size());
    CPPUNIT_ASSERT_EQUAL(0, jami_srtp_decrypt(&decryptContext, decrypted.data(), &decryptedSize));
    jami_srtp_free(&decryptContext);

    CPPUNIT_ASSERT_EQUAL(pli.size(), static_cast<size_t>(decryptedSize));
    CPPUNIT_ASSERT(std::memcmp(decrypted.data(), pli.data(), pli.size()) == 0);
}

void
RtcpCryptoTest::rtcpProtectionEncryptsOutgoingRtcp()
{
    UdpSocket remoteRtp;
    UdpSocket remoteRtcp;

    const dhtnet::IpAddr rtpDest {fmt::format("127.0.0.1:{}", remoteRtp.port())};
    const dhtnet::IpAddr rtcpDest {fmt::format("127.0.0.1:{}", remoteRtcp.port())};

    SocketPair socketPair(rtpDest, rtcpDest, reserveEphemeralPort(), reserveEphemeralPort());
    socketPair.createSRTP(SRTP_SUITE, SRTP_PARAMS, SRTP_SUITE, SRTP_PARAMS);
    socketPair.setRtcpProtection(true);

    const auto pli = SocketPair::createRtcpPli(0x11223344, 0x55667788);
    CPPUNIT_ASSERT(socketPair.writeRtcpData(pli.data(), static_cast<int>(pli.size())) > 0);

    const auto onWire = remoteRtcp.receive();
    CPPUNIT_ASSERT_EQUAL(pli.size() + SRTCP_OVERHEAD, onWire.size());
    CPPUNIT_ASSERT(std::memcmp(onWire.data() + 8, pli.data() + 8, 4) != 0);  // Payload encrypted
    CPPUNIT_ASSERT_EQUAL(uint8_t(0x80), uint8_t(onWire[pli.size()] & 0x80)); // E-bit

    SRTPContext decryptContext {};
    CPPUNIT_ASSERT_EQUAL(0, jami_srtp_set_crypto(&decryptContext, SRTP_SUITE, SRTP_PARAMS));
    std::vector<uint8_t> decrypted(onWire);
    int decryptedSize = static_cast<int>(decrypted.size());
    CPPUNIT_ASSERT_EQUAL(0, jami_srtp_decrypt(&decryptContext, decrypted.data(), &decryptedSize));
    jami_srtp_free(&decryptContext);
    CPPUNIT_ASSERT_EQUAL(pli.size(), static_cast<size_t>(decryptedSize));
    CPPUNIT_ASSERT(std::memcmp(decrypted.data(), pli.data(), pli.size()) == 0);
}

void
RtcpCryptoTest::legacyPeersStillReceivePlaintextRtcp()
{
    UdpSocket remoteRtp;
    UdpSocket remoteRtcp;

    const dhtnet::IpAddr rtpDest {fmt::format("127.0.0.1:{}", remoteRtp.port())};
    const dhtnet::IpAddr rtcpDest {fmt::format("127.0.0.1:{}", remoteRtcp.port())};

    // SDES-SRTP peers (legacy Jami) expect plaintext RTCP: protection must
    // stay opt-in so backward compatibility is preserved.
    SocketPair socketPair(rtpDest, rtcpDest, reserveEphemeralPort(), reserveEphemeralPort());
    socketPair.createSRTP(SRTP_SUITE, SRTP_PARAMS, SRTP_SUITE, SRTP_PARAMS);

    const auto pli = SocketPair::createRtcpPli(0x11223344, 0x55667788);
    CPPUNIT_ASSERT(socketPair.writeRtcpData(pli.data(), static_cast<int>(pli.size())) > 0);

    const auto onWire = remoteRtcp.receive();
    CPPUNIT_ASSERT_EQUAL(pli.size(), onWire.size());
    CPPUNIT_ASSERT(std::memcmp(onWire.data(), pli.data(), pli.size()) == 0);
}

void
RtcpCryptoTest::encryptedIncomingPliTriggersKeyframeCallback()
{
    UdpSocket remote;

    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    const dhtnet::IpAddr rtpDest {fmt::format("127.0.0.1:{}", remote.port())};
    const dhtnet::IpAddr rtcpDest {fmt::format("127.0.0.1:{}", remote.port())};

    SocketPair socketPair(rtpDest, rtcpDest, localRtpPort, localRtcpPort);
    socketPair.createSRTP(SRTP_SUITE, SRTP_PARAMS, SRTP_SUITE, SRTP_PARAMS);
    socketPair.setRtcpProtection(true);
    socketPair.setReadBlockingMode(true);

    std::atomic_bool keyframeRequested {false};
    socketPair.setKeyframeRequestCallback([&keyframeRequested]() { keyframeRequested = true; });

    const auto pli = SocketPair::createRtcpPli(0x11223344, 0x55667788);
    remote.sendTo(localRtcpPort, protectRtcp(pli));

    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};
    std::vector<uint8_t> buffer(2048);
    const auto readSize = avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size()));

    CPPUNIT_ASSERT(readSize > 0);
    CPPUNIT_ASSERT(keyframeRequested.load());

    // The decrypted packet must be exposed to the RTCP parsing pipeline.
    CPPUNIT_ASSERT_EQUAL(pli.size(), static_cast<size_t>(readSize));
    CPPUNIT_ASSERT(std::memcmp(buffer.data(), pli.data(), pli.size()) == 0);
}

void
RtcpCryptoTest::plaintextIncomingPliStillTriggersKeyframeCallback()
{
    UdpSocket remote;

    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    const dhtnet::IpAddr rtpDest {fmt::format("127.0.0.1:{}", remote.port())};
    const dhtnet::IpAddr rtcpDest {fmt::format("127.0.0.1:{}", remote.port())};

    // Even with protection enabled, a plaintext PLI from a legacy peer must
    // still be understood.
    SocketPair socketPair(rtpDest, rtcpDest, localRtpPort, localRtcpPort);
    socketPair.createSRTP(SRTP_SUITE, SRTP_PARAMS, SRTP_SUITE, SRTP_PARAMS);
    socketPair.setRtcpProtection(true);
    socketPair.setReadBlockingMode(true);

    std::atomic_bool keyframeRequested {false};
    socketPair.setKeyframeRequestCallback([&keyframeRequested]() { keyframeRequested = true; });

    const auto pli = SocketPair::createRtcpPli(0x11223344, 0x55667788);
    remote.sendTo(localRtcpPort, pli);

    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};
    std::vector<uint8_t> buffer(2048);
    const auto readSize = avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size()));

    CPPUNIT_ASSERT(readSize > 0);
    CPPUNIT_ASSERT(keyframeRequested.load());
}

void
RtcpCryptoTest::corruptedSrtcpDoesNotEndLiveStream()
{
    UdpSocket remote;

    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    const dhtnet::IpAddr destination {fmt::format("127.0.0.1:{}", remote.port())};

    SocketPair socketPair(destination, destination, localRtpPort, localRtcpPort);
    socketPair.createSRTP(SRTP_SUITE, SRTP_PARAMS, SRTP_SUITE, SRTP_PARAMS);
    socketPair.setRtcpProtection(true);
    socketPair.setReadBlockingMode(true);

    const auto pli = SocketPair::createRtcpPli(0x11223344, 0x55667788);
    auto corrupted = protectRtcp(pli);
    corrupted.back() ^= 0xff;
    remote.sendTo(localRtcpPort, corrupted);

    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};
    std::vector<uint8_t> buffer(2048);
    CPPUNIT_ASSERT_EQUAL(AVERROR(EAGAIN),
                         avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())));

    remote.sendTo(localRtcpPort, protectRtcp(pli));
    const auto readSize = avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size()));
    CPPUNIT_ASSERT_EQUAL(pli.size(), static_cast<size_t>(readSize));
    CPPUNIT_ASSERT(std::memcmp(buffer.data(), pli.data(), pli.size()) == 0);
}

void
RtcpCryptoTest::rtcpByeDoesNotEndLiveStream()
{
    UdpSocket remoteRtp;
    UdpSocket remoteRtcp;

    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    const dhtnet::IpAddr rtpDest {fmt::format("127.0.0.1:{}", remoteRtp.port())};
    const dhtnet::IpAddr rtcpDest {fmt::format("127.0.0.1:{}", remoteRtcp.port())};

    SocketPair socketPair(rtpDest, rtcpDest, localRtpPort, localRtcpPort);
    socketPair.setReadBlockingMode(true);

    const std::vector<uint8_t> bye {
        0x81,
        203,
        0x00,
        0x01,
        0x11,
        0x22,
        0x33,
        0x44,
    };
    remoteRtcp.sendTo(localRtcpPort, bye);

    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};
    std::vector<uint8_t> buffer(2048);
    CPPUNIT_ASSERT_EQUAL(AVERROR(EAGAIN),
                         avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())));

    const auto firstPli = SocketPair::createRtcpPli(0x11223344, 0x55667788);
    const auto secondPli = SocketPair::createRtcpPli(0x55667788, 0x11223344);
    auto compound = firstPli;
    compound.insert(compound.end(), bye.begin(), bye.end());
    compound.insert(compound.end(), secondPli.begin(), secondPli.end());
    auto expected = firstPli;
    expected.insert(expected.end(), secondPli.begin(), secondPli.end());
    remoteRtcp.sendTo(localRtcpPort, compound);
    CPPUNIT_ASSERT_EQUAL(static_cast<int>(expected.size()),
                         avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())));
    CPPUNIT_ASSERT(std::memcmp(buffer.data(), expected.data(), expected.size()) == 0);

    const auto packet = rtpPacket(42);
    remoteRtp.sendTo(localRtpPort, packet);
    CPPUNIT_ASSERT_EQUAL(static_cast<int>(packet.size()),
                         avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())));
}

void
RtcpCryptoTest::rtcpByeFilteringPreservesMalformedCompoundPackets()
{
    UdpSocket remote;
    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    const dhtnet::IpAddr destination {fmt::format("127.0.0.1:{}", remote.port())};
    SocketPair socketPair(destination, destination, localRtpPort, localRtcpPort);
    socketPair.setReadBlockingMode(true);
    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};
    std::vector<uint8_t> buffer(2048);

    const auto firstPli = SocketPair::createRtcpPli(0x11223344, 0x55667788);
    const auto secondPli = SocketPair::createRtcpPli(0x55667788, 0x11223344);
    const std::vector<uint8_t> bye {
        0x81,
        203,
        0x00,
        0x01,
        0x11,
        0x22,
        0x33,
        0x44,
    };
    auto prefix = firstPli;
    prefix.insert(prefix.end(), bye.begin(), bye.end());
    prefix.insert(prefix.end(), secondPli.begin(), secondPli.end());

    const std::vector<std::vector<uint8_t>> malformedTails {
        {0x80, 206, 0x00},       // Truncated header.
        {0x81, 206, 0x00, 0x02}, // Packet extends past the datagram.
        {0x41, 206, 0x00, 0x00}, // Invalid RTCP version.
    };
    for (const auto& tail : malformedTails) {
        auto compound = prefix;
        compound.insert(compound.end(), tail.begin(), tail.end());
        remote.sendTo(localRtcpPort, compound);
        CPPUNIT_ASSERT_EQUAL(static_cast<int>(compound.size()),
                             avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())));
        CPPUNIT_ASSERT(std::memcmp(buffer.data(), compound.data(), compound.size()) == 0);
    }
}

void
RtcpCryptoTest::replayedRtpDoesNotEndStream()
{
    UdpSocket remote;

    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    const dhtnet::IpAddr rtpDest {fmt::format("127.0.0.1:{}", remote.port())};
    const dhtnet::IpAddr rtcpDest {fmt::format("127.0.0.1:{}", remote.port())};

    SocketPair socketPair(rtpDest, rtcpDest, localRtpPort, localRtcpPort);
    socketPair.createSRTP(SRTP_SUITE, SRTP_PARAMS, SRTP_SUITE, SRTP_PARAMS);
    socketPair.setReadBlockingMode(true);

    const auto packet = rtpPacket(42);
    const auto encrypted = protectRtp(packet);
    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};
    std::vector<uint8_t> buffer(2048);

    remote.sendTo(localRtpPort, encrypted);
    CPPUNIT_ASSERT_EQUAL(static_cast<int>(packet.size()),
                         avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())));

    remote.sendTo(localRtpPort, encrypted);
    const auto nextPacket = rtpPacket(43);
    remote.sendTo(localRtpPort, protectRtp(nextPacket));
    CPPUNIT_ASSERT_EQUAL(static_cast<int>(nextPacket.size()),
                         avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())));
    CPPUNIT_ASSERT(std::memcmp(buffer.data(), nextPacket.data(), nextPacket.size()) == 0);
}

void
RtcpCryptoTest::genericNackRetransmitsRtp()
{
    UdpSocket remoteRtp;
    UdpSocket remoteRtcp;

    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    const dhtnet::IpAddr rtpDest {fmt::format("127.0.0.1:{}", remoteRtp.port())};
    const dhtnet::IpAddr rtcpDest {fmt::format("127.0.0.1:{}", remoteRtcp.port())};

    SocketPair socketPair(rtpDest, rtcpDest, localRtpPort, localRtcpPort);
    socketPair.setReadBlockingMode(true);
    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};

    const auto firstPacket = rtpPacket(42);
    const auto fillerPacket = rtpPacket(43);
    const auto secondPacket = rtpPacket(44);
    avio_write(ioHandle->getContext(), firstPacket.data(), static_cast<int>(firstPacket.size()));
    avio_flush(ioHandle->getContext());
    CPPUNIT_ASSERT(remoteRtp.receive() == firstPacket);
    avio_write(ioHandle->getContext(), fillerPacket.data(), static_cast<int>(fillerPacket.size()));
    avio_flush(ioHandle->getContext());
    CPPUNIT_ASSERT(remoteRtp.receive() == fillerPacket);
    avio_write(ioHandle->getContext(), secondPacket.data(), static_cast<int>(secondPacket.size()));
    avio_flush(ioHandle->getContext());
    CPPUNIT_ASSERT(remoteRtp.receive() == secondPacket);

    // PID 42 plus BLP bit 1 requests sequence 44.
    remoteRtcp.sendTo(localRtcpPort, genericNack(42, 0x0002));
    std::vector<uint8_t> buffer(2048);
    CPPUNIT_ASSERT(avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())) > 0);
    CPPUNIT_ASSERT(remoteRtp.receive() == firstPacket);
    CPPUNIT_ASSERT(remoteRtp.receive() == secondPacket);
}

void
RtcpCryptoTest::missingNackPacketRequestsKeyframe()
{
    UdpSocket remoteRtp;
    UdpSocket remoteRtcp;

    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    const dhtnet::IpAddr rtpDest {fmt::format("127.0.0.1:{}", remoteRtp.port())};
    const dhtnet::IpAddr rtcpDest {fmt::format("127.0.0.1:{}", remoteRtcp.port())};

    SocketPair socketPair(rtpDest, rtcpDest, localRtpPort, localRtcpPort);
    socketPair.setReadBlockingMode(true);
    std::atomic_uint keyframeRequests {0};
    socketPair.setKeyframeRequestCallback([&keyframeRequests] { ++keyframeRequests; });
    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};

    remoteRtcp.sendTo(localRtcpPort, genericNack(42));
    std::vector<uint8_t> buffer(2048);
    CPPUNIT_ASSERT(avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())) > 0);
    CPPUNIT_ASSERT_EQUAL(1u, keyframeRequests.load());

    remoteRtcp.sendTo(localRtcpPort, genericNack(42));
    CPPUNIT_ASSERT(avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())) > 0);
    CPPUNIT_ASSERT_EQUAL(1u, keyframeRequests.load());
}

void
RtcpCryptoTest::transportCcUsesMidPadding()
{
    UdpSocket remote;
    const dhtnet::IpAddr destination {fmt::format("127.0.0.1:{}", remote.port())};
    SocketPair sender(destination, destination, 0, 0, true);
    sender.setBundleMidExtension("vid0", 1, {}, std::nullopt);
    sender.setTransportCcExtension(4, std::nullopt);
    std::unique_ptr<MediaIOHandle> io {sender.createIOContext(1500)};

    auto packet = rtpPacket(42);
    avio_write(io->getContext(), packet.data(), static_cast<int>(packet.size()));
    avio_flush(io->getContext());

    // The transport-cc header and sequence fit exactly in the four-byte MID's three padding bytes.
    packet[0] |= 0x10;
    packet.insert(packet.begin() + 12, {0xbe, 0xde, 0, 2, 0x13, 'v', 'i', 'd', '0', 0x41, 0, 0});
    CPPUNIT_ASSERT(remote.receive() == packet);
    CPPUNIT_ASSERT_EQUAL(size_t(1), sender.getTransportCcSentPacketCount());
}

void
RtcpCryptoTest::transportCcReportKeepsReceiveDeltaWithoutSendHistory()
{
    UdpSocket remoteRtp;
    UdpSocket remoteRtcp;
    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    SocketPair socketPair(dhtnet::IpAddr {fmt::format("127.0.0.1:{}", remoteRtp.port())},
                          dhtnet::IpAddr {fmt::format("127.0.0.1:{}", remoteRtcp.port())},
                          localRtpPort,
                          localRtcpPort);
    socketPair.setTransportCcExtension(3, 3);
    socketPair.setReadBlockingMode(true);
    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};

    // Transport-wide sequence numbers 0 to 3.
    for (uint16_t sequence = 0; sequence < 4; ++sequence) {
        const auto packet = rtpPacket(sequence);
        avio_write(ioHandle->getContext(), packet.data(), static_cast<int>(packet.size()));
        avio_flush(ioHandle->getContext());
        remoteRtp.receive();
    }

    const auto deliverFeedback = [&](TransportCcFeedback feedback) {
        feedback.senderSsrc = 0x55667788;
        feedback.mediaSsrc = 0x11223344;
        feedback.referenceTime = 100;
        remoteRtcp.sendTo(localRtcpPort, createTransportCcFeedbackPacket(feedback));
        std::vector<uint8_t> buffer(2048);
        CPPUNIT_ASSERT(avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())) > 0);
    };

    // 1 is reported lost, which consumes the send history of 0 to 2.
    TransportCcFeedback first;
    first.baseSequenceNumber = 0;
    first.packets = {{0, TransportCcPacketStatus::SmallDelta, 4},
                     {1, TransportCcPacketStatus::NotReceived, 0},
                     {2, TransportCcPacketStatus::SmallDelta, 8}};
    deliverFeedback(first);

    // 1 then arrives late and the receiver reports it again ahead of 3.
    TransportCcFeedback second;
    second.feedbackPacketCount = 1;
    second.baseSequenceNumber = 1;
    second.packets = {{1, TransportCcPacketStatus::SmallDelta, 40},
                      {2, TransportCcPacketStatus::NotReceived, 0},
                      {3, TransportCcPacketStatus::SmallDelta, 20}};
    deliverFeedback(second);

    const auto reports = socketPair.getRtcpTransportCcReports();
    CPPUNIT_ASSERT_EQUAL(size_t(2), reports.size());
    const auto& report = reports.back();
    CPPUNIT_ASSERT_EQUAL(size_t(2), report.missingSendHistoryPackets);
    CPPUNIT_ASSERT_EQUAL(size_t(1), report.packets.size());
    CPPUNIT_ASSERT_EQUAL(uint16_t(3), report.packets.front().sequenceNumber);
    CPPUNIT_ASSERT_EQUAL(int64_t(100) * 64000 + (40 + 20) * TRANSPORT_CC_DELTA_UNIT_US,
                         report.packets.front().receiveTimeOffsetUs);
}

void
RtcpCryptoTest::transportCcReportUnwrapsReferenceTime()
{
    UdpSocket remoteRtp;
    UdpSocket remoteRtcp;
    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    SocketPair socketPair(dhtnet::IpAddr {fmt::format("127.0.0.1:{}", remoteRtp.port())},
                          dhtnet::IpAddr {fmt::format("127.0.0.1:{}", remoteRtcp.port())},
                          localRtpPort,
                          localRtcpPort);
    socketPair.setTransportCcExtension(3, 3);
    socketPair.setReadBlockingMode(true);
    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};

    for (uint16_t sequence = 0; sequence < 3; ++sequence) {
        const auto packet = rtpPacket(sequence);
        avio_write(ioHandle->getContext(), packet.data(), static_cast<int>(packet.size()));
        avio_flush(ioHandle->getContext());
        remoteRtp.receive();
    }

    // The 24-bit, 64 ms reference time wraps between the feedback for 1 and 2, which is reordered.
    for (const auto& [sequence, referenceTime] :
         {std::pair {uint16_t(0), 0xfffffeu}, std::pair {uint16_t(2), 0x000000u}, std::pair {uint16_t(1), 0xffffffu}}) {
        TransportCcFeedback feedback;
        feedback.senderSsrc = 0x55667788;
        feedback.mediaSsrc = 0x11223344;
        feedback.baseSequenceNumber = sequence;
        feedback.referenceTime = referenceTime;
        feedback.feedbackPacketCount = static_cast<uint8_t>(sequence);
        feedback.packets = {{sequence, TransportCcPacketStatus::SmallDelta, 0}};
        remoteRtcp.sendTo(localRtcpPort, createTransportCcFeedbackPacket(feedback));
        std::vector<uint8_t> buffer(2048);
        CPPUNIT_ASSERT(avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())) > 0);
    }

    std::vector<int64_t> receiveTimesUs;
    for (const auto& report : socketPair.getRtcpTransportCcReports())
        receiveTimesUs.push_back(report.packets.at(0).receiveTimeOffsetUs);
    CPPUNIT_ASSERT(receiveTimesUs
                   == (std::vector<int64_t> {0xfffffeLL * 64000, 0x1000000LL * 64000, 0xffffffLL * 64000}));
}

void
RtcpCryptoTest::stoppedReadIsCancelled()
{
    UdpSocket remote;

    const auto localRtpPort = reserveEphemeralPort();
    const auto localRtcpPort = reserveEphemeralPort();
    const dhtnet::IpAddr rtpDest {fmt::format("127.0.0.1:{}", remote.port())};
    const dhtnet::IpAddr rtcpDest {fmt::format("127.0.0.1:{}", remote.port())};

    SocketPair socketPair(rtpDest, rtcpDest, localRtpPort, localRtcpPort);
    std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};
    std::vector<uint8_t> buffer(2048);
    socketPair.setReadBlockingMode(false);
    CPPUNIT_ASSERT_EQUAL(AVERROR_EXIT,
                         avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())));

    socketPair.setReadBlockingMode(true);
    socketPair.interrupt();
    CPPUNIT_ASSERT_EQUAL(AVERROR_EXIT,
                         avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())));
}

void
RtcpCryptoTest::rtcpWaitWakesOncePerReport()
{
    const std::vector<std::vector<uint8_t>> reports {
        {0x8f, 206, 0x00, 0x05, 0x11, 0x22, 0x33, 0x44, 0x00, 0x00, 0x00, 0x00,
         'R',  'E', 'M',  'B',  0x01, 0x00, 0x00, 0x00, 0x55, 0x66, 0x77, 0x88},
        {0x81, 201,  0x00, 0x07, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x00, 0x00, 0x00, 0x00,
         0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
        createTransportCcFeedback(),
    };

    for (const auto& report : reports) {
        UdpSocket remote;

        const auto localRtcpPort = reserveEphemeralPort();
        const dhtnet::IpAddr destination {fmt::format("127.0.0.1:{}", remote.port())};

        SocketPair socketPair(destination, destination, reserveEphemeralPort(), localRtcpPort);
        socketPair.setReadBlockingMode(true);

        remote.sendTo(localRtcpPort, report);

        std::unique_ptr<MediaIOHandle> ioHandle {socketPair.createIOContext(1500)};
        std::vector<uint8_t> buffer(2048);
        CPPUNIT_ASSERT(avio_read_partial(ioHandle->getContext(), buffer.data(), static_cast<int>(buffer.size())) > 0);

        CPPUNIT_ASSERT(socketPair.waitForRTCP(std::chrono::milliseconds(10)));
        CPPUNIT_ASSERT(!socketPair.waitForRTCP(std::chrono::milliseconds(10)));
    }
}

} // namespace test
} // namespace jami

JAMI_TEST_RUNNER(jami::test::RtcpCryptoTest::name());

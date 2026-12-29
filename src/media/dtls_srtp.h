#pragma once

#include "media_codec.h"

#include <opendht/crypto.h>

#include <memory>
#include <string>
#include <string_view>

namespace dhtnet {
class IceSocket;
}

namespace jami {

struct DtlsSrtpContext
{
    std::string suite {};
    std::string outboundKeyInfo {};
    std::string inboundKeyInfo {};
};

class DtlsAssociation
{
public:
    virtual ~DtlsAssociation() = default;
    virtual void onPacket(const uint8_t* buf, size_t len) = 0;
};

struct DtlsSrtpNegotiation
{
    DtlsSrtpContext context {};
    std::unique_ptr<DtlsAssociation> association {};
};

struct DtlsSrtpSession
{
    DtlsSetup localSetup {};
    std::string remoteFingerprintHash {};
    std::string remoteFingerprint {};
    DtlsSrtpContext context {};

    bool matches(DtlsSetup setup,
                 std::string_view fingerprintHash,
                 std::string_view fingerprint) const;
};

dht::crypto::Identity generateDtlsSrtpIdentity();

// Supports SHA-1, SHA-256, SHA-384 and SHA-512 (case-insensitive).
std::string getDtlsFingerprint(const dht::crypto::Certificate& certificate,
                               std::string_view hash = "SHA-256");

// Digest size in bytes, or zero for unsupported fingerprint hash functions.
size_t getDtlsFingerprintHashSize(std::string_view hash);

// RFC 5764 §5.1.2: returns true if the packet must be demultiplexed to the
// DTLS stack (first byte in [20..63]) rather than SRTP/STUN.
bool isDtlsPacket(const uint8_t* buf, size_t len);

// Runs a blocking DTLS-SRTP handshake on the given ICE socket. The optional
// abort flag makes the wait cancellable from another thread (e.g. call
// teardown), in which case a runtime_error is thrown.
DtlsSrtpNegotiation negotiateDtlsSrtp(dhtnet::IceSocket& rtpSocket,
                                      DtlsSetup localSetup,
                                      std::string_view remoteFingerprintHash,
                                      std::string_view remoteFingerprint,
                                      const std::shared_ptr<dht::crypto::Certificate>& localCertificate,
                                      const std::shared_ptr<dht::crypto::PrivateKey>& localPrivateKey,
                                      const std::shared_ptr<std::atomic_bool>& abort = {});

} // namespace jami

#include "dtls_srtp.h"

#include <gnutls/crypto.h>

#include "base64.h"
#include "fileutils.h"
#include "logger.h"
#include "manager.h"

#include <dhtnet/certstore.h>
#include <dhtnet/diffie-hellman.h>
#include <dhtnet/generic_io.h>
#include <dhtnet/ice_socket.h>
#include <dhtnet/tls_session.h>

#include <opendht/crypto.h>
#include <opendht/log.h>

#include <gnutls/gnutls.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <filesystem>
#include <future>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace jami {
namespace {

static constexpr auto DTLS_SRTP_TIMEOUT = std::chrono::seconds(40);
static constexpr std::string_view DTLS_SRTP_PROFILES = "SRTP_AES128_CM_HMAC_SHA1_80:SRTP_AES128_CM_HMAC_SHA1_32";

class IceSocketDtlsTransport final : public dhtnet::GenericSocket<uint8_t>
{
public:
    IceSocketDtlsTransport(dhtnet::IceSocket& socket, bool initiator)
        : socket_(socket)
        , initiator_(initiator)
    {}

    ~IceSocketDtlsTransport() override
    {
        shutdown();
        if (!detached_)
            socket_.setOnRecv(nullptr);
    }

    void shutdown() override { stopped_ = true; }

    void detach()
    {
        if (!detached_.exchange(true))
            socket_.setOnRecv(nullptr);
    }

    ssize_t onPacket(const uint8_t* buf, size_t len)
    {
        RecvCb cb;
        {
            std::lock_guard lk(cbMutex_);
            cb = recvCb_;
        }
        return cb ? cb(buf, len) : static_cast<ssize_t>(len);
    }

    void setOnRecv(RecvCb&& cb) override
    {
        {
            std::lock_guard lk(cbMutex_);
            recvCb_ = std::move(cb);
        }

        if (detached_)
            return;

        if (!recvCb_) {
            socket_.setOnRecv(nullptr);
            return;
        }

        socket_.setOnRecv([this](unsigned char* buf, size_t len) {
            // RFC 5764 §5.1.2: on a multiplexed transport, only feed DTLS
            // records to the TLS stack. Early SRTP/STUN packets from the
            // peer must be ignored here, not interpreted as TLS data/EOF.
            if (!isDtlsPacket(buf, len))
                return static_cast<ssize_t>(len);
            return onPacket(buf, len);
        });
    }

    bool isReliable() const override { return false; }

    bool isInitiator() const override { return initiator_; }

    int maxPayload() const override
    {
        return std::max<int>(512, 1500 - static_cast<int>(socket_.getTransportOverhead()));
    }

    int waitForData(std::chrono::milliseconds timeout, std::error_code& ec) const override
    {
        if (stopped_) {
            ec = std::make_error_code(std::errc::broken_pipe);
            return -1;
        }

        const auto ready = socket_.waitForData(timeout);
        if (ready < 0) {
            ec.assign(errno, std::generic_category());
            return -1;
        }

        ec.clear();
        return ready > 0 ? 1 : 0;
    }

    std::size_t write(const ValueType* buf, std::size_t len, std::error_code& ec) override
    {
        if (stopped_) {
            ec = std::make_error_code(std::errc::broken_pipe);
            return 0;
        }

        const auto written = socket_.send(buf, len);
        if (written < 0) {
            ec.assign(errno, std::generic_category());
            return 0;
        }

        ec.clear();
        return static_cast<std::size_t>(written);
    }

    std::size_t read(ValueType*, std::size_t, std::error_code& ec) override
    {
        ec = std::make_error_code(std::errc::operation_not_supported);
        return 0;
    }

private:
    mutable dhtnet::IceSocket socket_;
    bool initiator_ {false};
    std::atomic_bool stopped_ {false};
    std::atomic_bool detached_ {false};
    mutable std::mutex cbMutex_ {};
    RecvCb recvCb_ {};
};

struct IceDtlsAssociation final : public DtlsAssociation
{
    void onPacket(const uint8_t* buf, size_t len) override { transport->onPacket(buf, len); }

    std::string remoteFingerprintHash {};
    std::string remoteFingerprint {};
    std::mutex stateMutex {};
    std::condition_variable stateCv {};
    dhtnet::tls::TlsSessionState finalState {dhtnet::tls::TlsSessionState::NONE};
    bool completed {false};
    IceSocketDtlsTransport* transport {nullptr};
    // Must stay last: destroyed first, as its thread uses the members above.
    std::unique_ptr<dhtnet::tls::TlsSession> session {};
};

gnutls_digest_algorithm_t
parseDigest(std::string_view hash)
{
    std::string normalized;
    normalized.reserve(hash.size());
    std::transform(hash.begin(), hash.end(), std::back_inserter(normalized), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });

    if (normalized == "SHA-256")
        return GNUTLS_DIG_SHA256;
    if (normalized == "SHA-384")
        return GNUTLS_DIG_SHA384;
    if (normalized == "SHA-512")
        return GNUTLS_DIG_SHA512;
    if (normalized == "SHA-1")
        return GNUTLS_DIG_SHA1;
    return GNUTLS_DIG_UNKNOWN;
}

std::string
normalizeFingerprint(std::string_view fingerprint)
{
    std::string normalized;
    normalized.reserve(fingerprint.size());
    for (const auto c : fingerprint) {
        if (std::isspace(static_cast<unsigned char>(c)))
            continue;
        normalized.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    return normalized;
}

std::string
formatFingerprint(gnutls_x509_crt_t certificate, gnutls_digest_algorithm_t digest)
{
    std::array<unsigned char, 64> raw {};
    size_t rawSize = raw.size();
    const auto ret = gnutls_x509_crt_get_fingerprint(certificate, digest, raw.data(), &rawSize);
    if (ret != GNUTLS_E_SUCCESS)
        throw std::runtime_error(gnutls_strerror(ret));

    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string formatted;
    formatted.reserve(rawSize * 3);
    for (size_t i = 0; i < rawSize; ++i) {
        if (i != 0)
            formatted.push_back(':');
        formatted.push_back(HEX[raw[i] >> 4]);
        formatted.push_back(HEX[raw[i] & 0x0F]);
    }
    return formatted;
}

int
verifyRemoteFingerprint(gnutls_session_t session, std::string_view expectedHash, std::string_view expectedFingerprint)
{
    try {
        const auto digest = parseDigest(expectedHash);
        if (digest == GNUTLS_DIG_UNKNOWN)
            return GNUTLS_E_CERTIFICATE_ERROR;

        unsigned int remoteCount = 0;
        const auto* remote = gnutls_certificate_get_peers(session, &remoteCount);
        if (!remote || remoteCount == 0)
            return GNUTLS_E_CERTIFICATE_ERROR;

        std::vector<std::pair<uint8_t*, uint8_t*>> chain;
        chain.reserve(remoteCount);
        for (unsigned int i = 0; i < remoteCount; ++i)
            chain.emplace_back(remote[i].data, remote[i].data + remote[i].size);

        dht::crypto::Certificate certificate {chain};
        const auto actual = formatFingerprint(certificate.cert, digest);
        return normalizeFingerprint(actual) == normalizeFingerprint(expectedFingerprint) ? GNUTLS_E_SUCCESS
                                                                                         : GNUTLS_E_CERTIFICATE_ERROR;
    } catch (const std::exception& e) {
        JAMI_ERROR("DTLS-SRTP fingerprint verification failed: {}", e.what());
    } catch (...) {
        JAMI_ERROR("DTLS-SRTP fingerprint verification failed: unknown exception");
    }
    return GNUTLS_E_CERTIFICATE_ERROR;
}

std::string
buildKeyInfo(const std::vector<uint8_t>& key, const std::vector<uint8_t>& salt)
{
    std::vector<uint8_t> data;
    data.reserve(key.size() + salt.size());
    data.insert(data.end(), key.begin(), key.end());
    data.insert(data.end(), salt.begin(), salt.end());
    return base64::encode(data);
}

const std::shared_future<dhtnet::tls::DhParams>&
mediaDhParams()
{
    // DTLS-SRTP never uses a finite-field Diffie-Hellman key exchange: we always
    // negotiate with certificate credentials and the DTLS priority string puts
    // ECDHE first, with %SERVER_PRECEDENCE letting the server pick. Since GnuTLS
    // only consults these parameters on the server side, they are dead weight.
    //
    // Handing dhtnet an empty (but ready) future matters: TlsSession blocks in
    // initCredentials() on dh_params.get() before it processes the first
    // ClientHello, so generating a fresh 3072-bit group here would keep the
    // passive peer silent for as long as the generation takes. On a phone that
    // routinely outlasts the handshake timeout, and the caller just sees the
    // handshake time out with no packet ever coming back.
    static const auto future = [] {
        std::promise<dhtnet::tls::DhParams> promise;
        promise.set_value({});
        return promise.get_future().share();
    }();
    return future;
}

std::shared_ptr<dht::log::Logger>
mediaDtlsLogger()
{
    static const auto logger = Logger::dhtLogger("media.dtls");
    return logger;
}

dhtnet::tls::CertificateStore&
mediaDtlsCertStore()
{
    static auto store = std::make_unique<dhtnet::tls::CertificateStore>(std::filesystem::temp_directory_path()
                                                                            / "jami-media-dtls",
                                                                        mediaDtlsLogger());
    return *store;
}

} // namespace

namespace {

bool
caseInsensitiveEqual(std::string_view lhs, std::string_view rhs)
{
    return lhs.size() == rhs.size()
           && std::equal(lhs.begin(), lhs.end(), rhs.begin(), [](unsigned char a, unsigned char b) {
                  return std::tolower(a) == std::tolower(b);
              });
}

} // namespace

bool
DtlsSrtpSession::matches(DtlsSetup setup,
                         std::string_view fingerprintHash,
                         std::string_view fingerprint) const
{
    return localSetup == setup && caseInsensitiveEqual(remoteFingerprintHash, fingerprintHash)
           && caseInsensitiveEqual(remoteFingerprint, fingerprint);
}

dht::crypto::Identity
generateDtlsSrtpIdentity()
{
    return dht::crypto::generateEcIdentity("SRTP", {}, false);
}

std::string
getDtlsFingerprint(const dht::crypto::Certificate& certificate, std::string_view hash)
{
    const auto digest = parseDigest(hash);
    if (digest == GNUTLS_DIG_UNKNOWN)
        throw std::runtime_error("Unsupported DTLS fingerprint hash");
    return formatFingerprint(certificate.cert, digest);
}

size_t
getDtlsFingerprintHashSize(std::string_view hash)
{
    const auto digest = parseDigest(hash);
    return digest == GNUTLS_DIG_UNKNOWN ? 0 : gnutls_hash_get_len(digest);
}

bool
isDtlsPacket(const uint8_t* buf, size_t len)
{
    return len > 0 && buf[0] >= 20 && buf[0] <= 63;
}

DtlsSrtpNegotiation
negotiateDtlsSrtp(dhtnet::IceSocket& rtpSocket,
                  DtlsSetup localSetup,
                  std::string_view remoteFingerprintHash,
                  std::string_view remoteFingerprint,
                  const std::shared_ptr<dht::crypto::Certificate>& localCertificate,
                  const std::shared_ptr<dht::crypto::PrivateKey>& localPrivateKey,
                  const std::shared_ptr<std::atomic_bool>& abort)
{
    if (!localCertificate || !localPrivateKey)
        throw std::runtime_error("Missing DTLS-SRTP local identity");
    if (remoteFingerprint.empty())
        throw std::runtime_error("Missing DTLS-SRTP remote fingerprint");
    if (localSetup != DtlsSetup::ACTIVE && localSetup != DtlsSetup::PASSIVE)
        throw std::runtime_error("Invalid negotiated DTLS setup role");

    auto association = std::make_unique<IceDtlsAssociation>();
    association->remoteFingerprintHash = remoteFingerprintHash;
    association->remoteFingerprint = remoteFingerprint;

    dhtnet::tls::TlsSession::TlsSessionCallbacks callbacks {
        [association = association.get()](dhtnet::tls::TlsSessionState state) {
            if (state == dhtnet::tls::TlsSessionState::ESTABLISHED || state == dhtnet::tls::TlsSessionState::SHUTDOWN) {
                std::lock_guard lk(association->stateMutex);
                association->finalState = state;
                association->completed = true;
                association->stateCv.notify_one();
            }
        },
        {},
        {},
        [association = association.get()](gnutls_session_t session) {
            return verifyRemoteFingerprint(session, association->remoteFingerprintHash, association->remoteFingerprint);
        },
    };

    dhtnet::tls::TlsParams params {
        {},
        nullptr,
        localCertificate,
        localPrivateKey,
        mediaDhParams(),
        mediaDtlsCertStore(),
        DTLS_SRTP_TIMEOUT,
        nullptr,
        Manager::instance().ioContext(),
        mediaDtlsLogger(),
        std::string(DTLS_SRTP_PROFILES),
    };

    auto transport = std::make_unique<IceSocketDtlsTransport>(rtpSocket, localSetup == DtlsSetup::ACTIVE);
    association->transport = transport.get();
    association->session = std::make_unique<dhtnet::tls::TlsSession>(std::move(transport), params, callbacks, false);
    auto& session = *association->session;

    {
        // Poll instead of waiting for the full timeout in one go, so that a
        // teardown (hangup, ICE restart) can cut the handshake short instead of
        // holding the media session lock for the whole DTLS_SRTP_TIMEOUT.
        static constexpr auto ABORT_POLL_INTERVAL = std::chrono::milliseconds(200);
        const auto deadline = std::chrono::steady_clock::now() + DTLS_SRTP_TIMEOUT;
        std::unique_lock lk(association->stateMutex);
        while (!association->completed) {
            if (abort && abort->load()) {
                lk.unlock();
                session.shutdown();
                throw std::runtime_error("DTLS-SRTP handshake aborted");
            }
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("DTLS-SRTP handshake timed out");
            association->stateCv.wait_for(lk, ABORT_POLL_INTERVAL, [&] { return association->completed; });
        }
        if (association->finalState != dhtnet::tls::TlsSessionState::ESTABLISHED)
            throw std::runtime_error("DTLS-SRTP handshake failed");
    }

    const auto keyMaterial = session.srtpKeyMaterial();
    if (!keyMaterial)
        throw std::runtime_error("DTLS-SRTP key export failed");

    const auto* profileName = gnutls_srtp_get_profile_name(keyMaterial->profile);
    if (!profileName)
        throw std::runtime_error("Unsupported DTLS-SRTP profile");

    const auto localIsClient = session.isInitiator();
    if (localIsClient) {
        return {{profileName,
                 buildKeyInfo(keyMaterial->client_key, keyMaterial->client_salt),
                 buildKeyInfo(keyMaterial->server_key, keyMaterial->server_salt)}};
    }

    association->transport->detach();
    return {{profileName,
             buildKeyInfo(keyMaterial->server_key, keyMaterial->server_salt),
             buildKeyInfo(keyMaterial->client_key, keyMaterial->client_salt)},
            std::move(association)};
}

} // namespace jami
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

#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <array>
#include <condition_variable>
#include <string>

#include <pj/sock_select.h>
#include <pjsip-ua/sip_inv.h>

#include "callmanager_interface.h"
#include "manager.h"
#include "sip/sipaccount.h"
#include "../../test_runner.h"
#include "jami.h"
#include "jami/media_const.h"
#include "call_const.h"
#include "account_const.h"
#include "sip/sipcall.h"
#include "sip/sdp.h"
#include "sip/sipvoiplink.h"

using namespace libjami::Account;
using namespace libjami::Call;

namespace jami {
namespace test {

namespace {

struct LoopbackSipPeer
{
    LoopbackSipPeer()
    {
        CPPUNIT_ASSERT(pj_sock_socket(pj_AF_INET(), pj_SOCK_DGRAM(), 0, &fd) == PJ_SUCCESS);
        auto local = loopback(0);
        CPPUNIT_ASSERT(pj_sock_bind(fd, &local, sizeof(local)) == PJ_SUCCESS);
        int size = sizeof(local);
        CPPUNIT_ASSERT(pj_sock_getsockname(fd, &local, &size) == PJ_SUCCESS);
        port = pj_ntohs(local.sin_port);
    }

    ~LoopbackSipPeer()
    {
        if (fd != PJ_INVALID_SOCKET)
            pj_sock_close(fd);
    }

    static pj_sockaddr_in loopback(uint16_t port)
    {
        char address[] = "127.0.0.1";
        const auto host = pj_str(address);
        pj_sockaddr_in result {};
        CPPUNIT_ASSERT(pj_sockaddr_in_init(&result, &host, port) == PJ_SUCCESS);
        return result;
    }

    void send(std::string_view message)
    {
        auto size = static_cast<pj_ssize_t>(message.size());
        CPPUNIT_ASSERT(pj_sock_sendto(fd, message.data(), &size, 0, &remote, sizeof(remote)) == PJ_SUCCESS);
    }

    std::string receive()
    {
        pj_fd_set_t readable;
        PJ_FD_ZERO(&readable);
        PJ_FD_SET(fd, &readable);
        const pj_time_val timeout {4, 0};
        CPPUNIT_ASSERT_EQUAL(1, pj_sock_select(static_cast<int>(fd) + 1, &readable, nullptr, nullptr, &timeout));
        std::array<char, 4096> packet {};
        auto size = static_cast<pj_ssize_t>(packet.size());
        int addressSize = sizeof(remote);
        CPPUNIT_ASSERT(pj_sock_recvfrom(fd, packet.data(), &size, 0, &remote, &addressSize) == PJ_SUCCESS);
        return {packet.data(), static_cast<size_t>(size)};
    }

    std::string finalResponse()
    {
        for (unsigned i = 0; i < 5; ++i) {
            auto response = receive();
            if (!response.starts_with("SIP/2.0 1"))
                return response;
        }
        CPPUNIT_FAIL("No final SIP response");
        return {};
    }

    pj_sock_t fd {PJ_INVALID_SOCKET};
    pj_sockaddr_in remote {};
    uint16_t port {};
    const unsigned id {++nextId};

private:
    inline static unsigned nextId {};
};

std::string_view
sipHeader(std::string_view message, std::string_view name)
{
    const auto offset = message.find(fmt::format("\r\n{}: ", name));
    CPPUNIT_ASSERT_MESSAGE(std::string(name), offset != std::string_view::npos);
    const auto start = offset + name.size() + 4;
    return message.substr(start, message.find("\r\n", start) - start);
}

void
acknowledgeBye(LoopbackSipPeer& peer, std::string_view bye)
{
    CPPUNIT_ASSERT_MESSAGE(std::string(bye), bye.starts_with("BYE "));
    peer.send(fmt::format("SIP/2.0 200 OK\r\nVia: {}\r\nFrom: {}\r\nTo: {}\r\nCall-ID: {}\r\n"
                          "CSeq: {}\r\nContent-Length: 0\r\n\r\n",
                          sipHeader(bye, "Via"),
                          sipHeader(bye, "From"),
                          sipHeader(bye, "To"),
                          sipHeader(bye, "Call-ID"),
                          sipHeader(bye, "CSeq")));
}

std::string
muxOffer(unsigned version, uint16_t port, bool usable)
{
    return fmt::format("v=0\r\n"
                       "o=- 1 {} IN IP4 127.0.0.1\r\n"
                       "s=-\r\n"
                       "c=IN IP4 127.0.0.1\r\n"
                       "t=0 0\r\n"
                       "m=audio {} RTP/SAVP {}\r\n"
                       "a=rtpmap:{} opus/48000/2\r\n"
                       "a=crypto:1 AES_CM_128_HMAC_SHA1_80 inline:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\r\n"
                       "a=rtcp-mux\r\n{}",
                       version,
                       port,
                       usable ? 104 : 77,
                       usable ? 104 : 77,
                       usable ? "" : "a=rtcp-mux-only\r\n");
}

void
sendPeerRequest(LoopbackSipPeer& peer,
                std::string_view target,
                std::string_view to,
                std::string_view method,
                unsigned cseq,
                std::string_view branch,
                std::string_view body = {})
{
    peer.send(fmt::format("{} {} SIP/2.0\r\n"
                          "Via: SIP/2.0/UDP 127.0.0.1:{};branch=z9hG4bK-{}-{};rport\r\n"
                          "From: <sip:peer@127.0.0.1>;tag=mux-test\r\n"
                          "To: {}\r\nCall-ID: mux-test-{}@localhost\r\n"
                          "CSeq: {} {}\r\nMax-Forwards: 70\r\n"
                          "Contact: <sip:peer@127.0.0.1:{}>\r\n"
                          "{}Content-Length: {}\r\n\r\n{}",
                          method,
                          target,
                          peer.port,
                          peer.id,
                          branch,
                          to,
                          peer.id,
                          cseq,
                          method,
                          peer.port,
                          body.empty() ? "" : "Content-Type: application/sdp\r\n",
                          body.size(),
                          body));
}

} // namespace

struct CallData
{
    struct Signal
    {
        Signal(const std::string& name, const std::string& event = {})
            : name_(std::move(name))
            , event_(std::move(event)) {};

        std::string name_ {};
        std::string event_ {};
    };

    CallData() = default;
    CallData(CallData&& other) = delete;
    CallData(const CallData& other)
    {
        accountId_ = std::move(other.accountId_);
        listeningPort_ = other.listeningPort_;
        userName_ = std::move(other.userName_);
        alias_ = std::move(other.alias_);
        callId_ = std::move(other.callId_);
        signals_ = std::move(other.signals_);
    };

    std::string accountId_ {};
    uint16_t listeningPort_ {0};
    std::string userName_ {};
    std::string alias_ {};
    std::string callId_ {};
    std::vector<Signal> signals_;
    std::condition_variable cv_ {};
    std::mutex mtx_;
};

/**
 * Call tests for SIP accounts.
 */
class SipBasicCallTest : public CppUnit::TestFixture
{
public:
    SipBasicCallTest()
    {
        // Init daemon
        libjami::init(libjami::InitFlag(libjami::LIBJAMI_FLAG_DEBUG | libjami::LIBJAMI_FLAG_CONSOLE_LOG));
        if (not Manager::instance().initialized)
            CPPUNIT_ASSERT(libjami::start("dring-sample.yml"));
    }
    ~SipBasicCallTest() { libjami::fini(); }

    static std::string name() { return "SipBasicCallTest"; }
    void setUp();
    void tearDown();

private:
    // Test cases.
    void tls_cipher_list_with_separators();
    void audio_only_test();
    void audio_video_test();
    void rejectsMuxReinviteWithoutEndingCall();
    void rejectsInvalidInitialMuxOffer();
    void answersInitialOfferlessInvite();
    void acknowledgesUnacceptableLateOfferBeforeBye();
    void acknowledgesUnacceptableAnswerBeforeBye();
    void acknowledgesUnsolicitedMuxAnswerBeforeBye();
    void peer_answer_with_all_media_disabled();
    void hold_resume_test();
    void blind_transfer_test();

    CPPUNIT_TEST_SUITE(SipBasicCallTest);
    CPPUNIT_TEST(tls_cipher_list_with_separators);
    CPPUNIT_TEST(audio_only_test);
    CPPUNIT_TEST(audio_video_test);
    CPPUNIT_TEST(rejectsMuxReinviteWithoutEndingCall);
    CPPUNIT_TEST(rejectsInvalidInitialMuxOffer);
    CPPUNIT_TEST(answersInitialOfferlessInvite);
    CPPUNIT_TEST(acknowledgesUnacceptableLateOfferBeforeBye);
    CPPUNIT_TEST(acknowledgesUnacceptableAnswerBeforeBye);
    CPPUNIT_TEST(acknowledgesUnsolicitedMuxAnswerBeforeBye);
    // Test when the peer answers with all the media disabled (RTP port = 0)
    CPPUNIT_TEST(peer_answer_with_all_media_disabled);
    CPPUNIT_TEST(hold_resume_test);
    CPPUNIT_TEST(blind_transfer_test);
    CPPUNIT_TEST_SUITE_END();

    // Event/Signal handlers
    static void onCallStateChange(const std::string& accountId,
                                  const std::string& callId,
                                  const std::string& state,
                                  CallData& callData);
    static void onIncomingCall(const std::string& accountId,
                               const std::string& callId,
                               const std::vector<libjami::MediaMap> mediaList,
                               CallData& callData);
    static void onMediaNegotiationStatus(const std::string& callId, const std::string& event, CallData& callData);

    // Helpers
    void checkInitialInvite(bool offerless);
    void rejectsUnacceptableInviteSdp(bool lateOffer, bool unsolicitedMux = false);
    bool addTestAccount(const std::string& alias, uint16_t port);
    void audio_video_call(std::vector<MediaAttribute> offer,
                          std::vector<MediaAttribute> answer,
                          bool expectedToSucceed = true,
                          bool validateMedia = true);
    void configureTest();
    std::string getAccountId(const std::string& callId);
    std::string getUserAlias(const std::string& accountId);
    CallData& getCallData(const std::string& account);
    // Wait for a signal from the callbacks. Some signals also report the event that
    // triggered the signal a like the StateChange signal.
    static bool waitForSignal(CallData& callData, const std::string& signal, const std::string& expectedEvent = {});

    std::map<std::string, CallData> callDataMap_;
    std::set<std::string> testAccounts_;
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(SipBasicCallTest, SipBasicCallTest::name());

bool
SipBasicCallTest::addTestAccount(const std::string& alias, uint16_t port)
{
    CallData callData;
    callData.alias_ = alias;
    callData.userName_ = alias;
    callData.listeningPort_ = port;
    std::map<std::string, std::string> details = libjami::getAccountTemplate("SIP");
    details[ConfProperties::TYPE] = "SIP";
    details[ConfProperties::USERNAME] = alias;
    details[ConfProperties::DISPLAYNAME] = alias;
    details[ConfProperties::ALIAS] = alias;
    details[ConfProperties::LOCAL_PORT] = std::to_string(port);
    details[ConfProperties::BIND_ADDRESS] = "127.0.0.1";
    details[ConfProperties::PUBLISHED_SAMEAS_LOCAL] = "true";
    details[ConfProperties::UPNP_ENABLED] = "false";
    callData.accountId_ = Manager::instance().addAccount(details);
    testAccounts_.insert(callData.accountId_);
    callDataMap_.emplace(alias, std::move(callData));
    return (not callDataMap_[alias].accountId_.empty());
}

void
SipBasicCallTest::setUp()
{
    JAMI_LOG("Initialize accounts ...");

    CPPUNIT_ASSERT(addTestAccount("ALICE", 5080));
    CPPUNIT_ASSERT(addTestAccount("BOB", 5082));
    CPPUNIT_ASSERT(addTestAccount("CARLA", 5084));
}

void
SipBasicCallTest::tearDown()
{
    JAMI_LOG("Remove created accounts...");

    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    std::mutex mtx;
    std::unique_lock lk {mtx};
    std::condition_variable cv;
    std::atomic_bool accountsRemoved {false};
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::AccountsChanged>([&]() {
        auto currAccounts = Manager::instance().getAccountList();
        for (auto iter = testAccounts_.begin(); iter != testAccounts_.end();) {
            auto item = std::find(currAccounts.begin(), currAccounts.end(), *iter);
            if (item == currAccounts.end()) {
                JAMI_LOG("Removing account {}", (*iter));
                iter = testAccounts_.erase(iter);
            } else {
                iter++;
            }
        }

        if (testAccounts_.empty()) {
            accountsRemoved = true;
            JAMI_LOG("All accounts removed...");
            cv.notify_one();
        }
    }));

    libjami::registerSignalHandlers(confHandlers);

    Manager::instance().removeAccount(callDataMap_["ALICE"].accountId_, true);
    Manager::instance().removeAccount(callDataMap_["BOB"].accountId_, true);
    Manager::instance().removeAccount(callDataMap_["CARLA"].accountId_, true);

    CPPUNIT_ASSERT(cv.wait_for(lk, std::chrono::seconds(30), [&] { return accountsRemoved.load(); }));

    libjami::unregisterSignalHandlers();
}

std::string
SipBasicCallTest::getAccountId(const std::string& callId)
{
    auto call = Manager::instance().getCallFromCallID(callId);

    if (not call) {
        JAMI_WARNING("Call [{}] does not exist anymore!", callId);
        return {};
    }

    auto const& account = call->getAccount().lock();

    if (account) {
        return account->getAccountID();
    }

    JAMI_WARNING("Account owning the call [{}] does not exist anymore!", callId);
    return {};
}

std::string
SipBasicCallTest::getUserAlias(const std::string& accountId)
{
    if (accountId.empty()) {
        JAMI_WARNING("No account ID is empty");
        return {};
    }

    auto ret = std::find_if(callDataMap_.begin(), callDataMap_.end(), [accountId](auto const& item) {
        return item.second.accountId_ == accountId;
    });

    if (ret != callDataMap_.end())
        return ret->first;

    JAMI_WARNING("No matching test account {}", accountId);
    return {};
}

void
SipBasicCallTest::onIncomingCall(const std::string& accountId,
                                 const std::string& callId,
                                 const std::vector<libjami::MediaMap> mediaList,
                                 CallData& callData)
{
    CPPUNIT_ASSERT_EQUAL(callData.accountId_, accountId);

    JAMI_LOG("Signal [{}] - user [{}] - call [{}] - media count [{}]",
             libjami::CallSignal::IncomingCall::name,
             callData.alias_,
             callId,
             mediaList.size());

    if (not Manager::instance().getCallFromCallID(callId)) {
        JAMI_WARNING("Call with ID [{}] does not exist!", callId);
        callData.callId_ = {};
        return;
    }

    std::unique_lock lock {callData.mtx_};
    callData.callId_ = callId;
    callData.signals_.emplace_back(CallData::Signal(libjami::CallSignal::IncomingCall::name));

    callData.cv_.notify_one();
}

void
SipBasicCallTest::onCallStateChange(const std::string& accountId,
                                    const std::string& callId,
                                    const std::string& state,
                                    CallData& callData)
{
    JAMI_LOG("Signal [{}] - user [{}] - call [{}] - state [{}]",
             libjami::CallSignal::StateChange::name,
             callData.alias_,
             callId,
             state);

    CPPUNIT_ASSERT(accountId == callData.accountId_);

    {
        std::unique_lock lock {callData.mtx_};
        callData.signals_.emplace_back(CallData::Signal(libjami::CallSignal::StateChange::name, state));
    }
    // NOTE. Only states that we are interested on will notify the CV. If this
    // unit test is modified to process other states, they must be added here.
    if (state == "CURRENT" or state == "OVER" or state == "HUNGUP" or state == "RINGING") {
        callData.cv_.notify_one();
    }
}

void
SipBasicCallTest::onMediaNegotiationStatus(const std::string& callId, const std::string& event, CallData& callData)
{
    auto call = Manager::instance().getCallFromCallID(callId);
    if (not call) {
        JAMI_WARNING("Call with ID [{}] does not exist!", callId);
        return;
    }

    auto account = call->getAccount().lock();
    if (not account) {
        JAMI_WARNING("Account owning the call [{}] does not exist!", callId);
        return;
    }

    JAMI_LOG("Signal [{}] - user [{}] - call [{}] - state [{}]",
             libjami::CallSignal::MediaNegotiationStatus::name,
             account->getAccountDetails()[ConfProperties::ALIAS],
             call->getCallId(),
             event);

    if (account->getAccountID() != callData.accountId_)
        return;

    {
        std::unique_lock lock {callData.mtx_};
        callData.signals_.emplace_back(CallData::Signal(libjami::CallSignal::MediaNegotiationStatus::name, event));
    }

    callData.cv_.notify_one();
}

bool
SipBasicCallTest::waitForSignal(CallData& callData, const std::string& expectedSignal, const std::string& expectedEvent)
{
    const std::chrono::seconds TIME_OUT {10};
    std::unique_lock lock {callData.mtx_};

    // Combined signal + event (if any).
    std::string sigEvent(expectedSignal);
    if (not expectedEvent.empty())
        sigEvent += "::" + expectedEvent;

    JAMI_LOG("[{}] is waiting for [{}] signal/event", callData.alias_, sigEvent);

    auto res = callData.cv_.wait_for(lock, TIME_OUT, [&] {
        // Search for the expected signal in list of received signals.
        bool pred = false;
        for (auto it = callData.signals_.begin(); it != callData.signals_.end(); it++) {
            // The predicate is true if the signal names match, and if the
            // expectedEvent is not empty, the events must also match.
            if (it->name_ == expectedSignal and (expectedEvent.empty() or it->event_ == expectedEvent)) {
                pred = true;
                // Done with this signal.
                callData.signals_.erase(it);
                break;
            }
        }

        return pred;
    });

    if (not res) {
        JAMI_ERROR("[{}] waiting for signal/event [{}] timed-out!", callData.alias_, sigEvent);

        JAMI_LOG("[{}] currently has the following signals:", callData.alias_);

        for (auto const& sig : callData.signals_) {
            JAMI_LOG("\tSignal [{}{}]", sig.name_, (sig.event_.empty() ? "" : ("::" + sig.event_)));
        }
    }

    return res;
}

void
SipBasicCallTest::configureTest()
{
    {
        CPPUNIT_ASSERT(not callDataMap_["ALICE"].accountId_.empty());
        auto const& account = Manager::instance().getAccount<SIPAccount>(callDataMap_["ALICE"].accountId_);
        account->setLocalPort(callDataMap_["ALICE"].listeningPort_);
    }

    {
        CPPUNIT_ASSERT(not callDataMap_["BOB"].accountId_.empty());
        auto const& account = Manager::instance().getAccount<SIPAccount>(callDataMap_["BOB"].accountId_);
        account->setLocalPort(callDataMap_["BOB"].listeningPort_);
    }

    {
        CPPUNIT_ASSERT(not callDataMap_["CARLA"].accountId_.empty());
        auto const& account = Manager::instance().getAccount<SIPAccount>(callDataMap_["CARLA"].accountId_);
        account->setLocalPort(callDataMap_["CARLA"].listeningPort_);
    }

    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> signalHandlers;

    // Insert needed signal handlers.
    signalHandlers.insert(libjami::exportable_callback<libjami::CallSignal::IncomingCall>(
        [&](const std::string& accountId,
            const std::string& callId,
            const std::string&,
            const std::vector<libjami::MediaMap> mediaList) {
            auto alias = getUserAlias(accountId);
            if (not alias.empty()) {
                onIncomingCall(accountId, callId, mediaList, callDataMap_[alias]);
            }
        }));

    signalHandlers.insert(libjami::exportable_callback<libjami::CallSignal::StateChange>(
        [&](const std::string& accountId, const std::string& callId, const std::string& state, signed) {
            auto alias = getUserAlias(accountId);
            if (not alias.empty())
                onCallStateChange(accountId, callId, state, callDataMap_[alias]);
        }));

    signalHandlers.insert(libjami::exportable_callback<libjami::CallSignal::MediaNegotiationStatus>(
        [&](const std::string& callId,
            const std::string& event,
            const std::vector<std::map<std::string, std::string>>& /* mediaList */) {
            auto alias = getUserAlias(getAccountId(callId));
            if (not alias.empty())
                onMediaNegotiationStatus(callId, event, callDataMap_[alias]);
        }));

    libjami::registerSignalHandlers(signalHandlers);
}

void
SipBasicCallTest::rejectsMuxReinviteWithoutEndingCall()
{
    configureTest();
    auto& bob = callDataMap_.at("BOB");
    LoopbackSipPeer peer;
    peer.remote = LoopbackSipPeer::loopback(bob.listeningPort_);
    const auto target = fmt::format("sip:{}@127.0.0.1:{}", bob.userName_, bob.listeningPort_);
    auto to = fmt::format("<{}>", target);
    const auto send =
        [&](std::string_view method, unsigned sequence, std::string_view branch, std::string_view body = {}) {
            sendPeerRequest(peer, target, to, method, sequence, branch, body);
        };

    send("INVITE", 1, "initial", muxOffer(1, peer.port, true));
    CPPUNIT_ASSERT(waitForSignal(bob, libjami::CallSignal::IncomingCall::name));
    CPPUNIT_ASSERT(libjami::accept(bob.accountId_, bob.callId_));
    const auto initial = peer.finalResponse();
    CPPUNIT_ASSERT_MESSAGE(initial, initial.starts_with("SIP/2.0 200 "));
    to = sipHeader(initial, "To");
    send("ACK", 1, "ack-initial");
    CPPUNIT_ASSERT(waitForSignal(bob, libjami::CallSignal::StateChange::name, StateEvent::CURRENT));

    send("INVITE", 2, "invalid", muxOffer(2, peer.port, false));
    const auto rejection = peer.finalResponse();
    CPPUNIT_ASSERT_MESSAGE(rejection, rejection.starts_with("SIP/2.0 488 "));
    send("ACK", 2, "invalid");

    LoopbackSipPeer icePeer;
    const auto iceOffer = muxOffer(3, icePeer.port, true)
                          + fmt::format("a=ice-ufrag:peer\r\n"
                                        "a=ice-pwd:loopbackpeericepassword\r\n"
                                        "a=candidate:1 1 UDP 2130706431 127.0.0.1 {} typ host\r\n",
                                        icePeer.port);
    send("INVITE", 3, "add-ice", iceOffer);
    const auto subsequent = peer.finalResponse();
    CPPUNIT_ASSERT_MESSAGE(subsequent, subsequent.starts_with("SIP/2.0 200 "));
    const auto hasIce = subsequent.find("\r\na=ice-ufrag:") != std::string::npos;
    send("ACK", 3, "ack-add-ice");

    auto separateRtcpOffer = muxOffer(4, peer.port, true);
    separateRtcpOffer.erase(separateRtcpOffer.find("a=rtcp-mux\r\n"));
    send("INVITE", 4, "remove-ice", separateRtcpOffer);
    const auto withoutIce = peer.finalResponse();
    CPPUNIT_ASSERT_MESSAGE(withoutIce, withoutIce.starts_with("SIP/2.0 200 "));
    send("ACK", 4, "ack-remove-ice");
    CPPUNIT_ASSERT(libjami::hangUp(bob.accountId_, bob.callId_));
    acknowledgeBye(peer, peer.receive());
    CPPUNIT_ASSERT(waitForSignal(bob, libjami::CallSignal::StateChange::name, StateEvent::OVER));
    CPPUNIT_ASSERT_MESSAGE(subsequent, hasIce);
    CPPUNIT_ASSERT_MESSAGE(withoutIce, withoutIce.find("\r\na=ice-ufrag:") == std::string::npos);
    CPPUNIT_ASSERT_MESSAGE(withoutIce, withoutIce.find("\r\na=rtcp-mux") == std::string::npos);
    CPPUNIT_ASSERT_MESSAGE(withoutIce, withoutIce.find("\r\na=rtcp:") != std::string::npos);
}

void
SipBasicCallTest::rejectsInvalidInitialMuxOffer()
{
    checkInitialInvite(false);
}

void
SipBasicCallTest::answersInitialOfferlessInvite()
{
    checkInitialInvite(true);
}

void
SipBasicCallTest::checkInitialInvite(bool offerless)
{
    configureTest();
    auto& bob = callDataMap_.at("BOB");
    LoopbackSipPeer peer;
    peer.remote = LoopbackSipPeer::loopback(bob.listeningPort_);
    const auto target = fmt::format("sip:{}@127.0.0.1:{}", bob.userName_, bob.listeningPort_);
    sendPeerRequest(peer,
                    target,
                    fmt::format("<{}>", target),
                    "INVITE",
                    1,
                    "initial",
                    offerless ? std::string {} : muxOffer(1, peer.port, false));
    CPPUNIT_ASSERT(waitForSignal(bob, libjami::CallSignal::IncomingCall::name));
    CPPUNIT_ASSERT(libjami::accept(bob.accountId_, bob.callId_));
    const auto response = peer.finalResponse();
    const auto to = sipHeader(response, "To");
    if (!offerless) {
        CPPUNIT_ASSERT_MESSAGE(response, response.starts_with("SIP/2.0 488 "));
        sendPeerRequest(peer, target, to, "ACK", 1, "initial");
        CPPUNIT_ASSERT(waitForSignal(bob, libjami::CallSignal::StateChange::name, StateEvent::OVER));
        return;
    }

    CPPUNIT_ASSERT_MESSAGE(response, response.starts_with("SIP/2.0 200 "));
    CPPUNIT_ASSERT_EQUAL(std::string_view("application/sdp"), sipHeader(response, "Content-Type"));
    const auto body = response.find("\r\n\r\n");
    CPPUNIT_ASSERT(body != std::string::npos);
    Sdp answer("offerless-peer");
    CPPUNIT_ASSERT(answer.setReceivedOfferFromExternalSdp(response.substr(body + 4)));
    const auto account = Manager::instance().getAccount<SIPAccount>(bob.accountId_);
    CPPUNIT_ASSERT(account);
    answer.setPublishedIP("127.0.0.1", pj_AF_INET());
    answer.setLocalPublishedAudioPorts(peer.port, 0);
    answer.setLocalMediaCapabilities(MEDIA_AUDIO, account->getActiveAccountCodecInfoList(MEDIA_AUDIO));
    answer.enableRtcpMux(true);
    MediaAttribute audio(MEDIA_AUDIO);
    audio.enabled_ = true;
    audio.secure_ = true;
    audio.label_ = "audio_0";
    CPPUNIT_ASSERT(answer.processIncomingOffer({audio}));
    CPPUNIT_ASSERT(answer.startNegotiation());
    sendPeerRequest(peer, target, to, "ACK", 1, "ack-initial", Sdp::toString(answer.getActiveLocalSdpSession()));
    CPPUNIT_ASSERT(waitForSignal(bob, libjami::CallSignal::StateChange::name, StateEvent::CURRENT));
    CPPUNIT_ASSERT(libjami::hangUp(bob.accountId_, bob.callId_));
    acknowledgeBye(peer, peer.receive());
    CPPUNIT_ASSERT(waitForSignal(bob, libjami::CallSignal::StateChange::name, StateEvent::OVER));
}

void
SipBasicCallTest::acknowledgesUnacceptableLateOfferBeforeBye()
{
    rejectsUnacceptableInviteSdp(true);
}

void
SipBasicCallTest::acknowledgesUnacceptableAnswerBeforeBye()
{
    rejectsUnacceptableInviteSdp(false);
}

void
SipBasicCallTest::acknowledgesUnsolicitedMuxAnswerBeforeBye()
{
    rejectsUnacceptableInviteSdp(false, true);
}

void
SipBasicCallTest::rejectsUnacceptableInviteSdp(bool lateOffer, bool unsolicitedMux)
{
    configureTest();
    auto& manager = Manager::instance();
    auto& alice = callDataMap_.at("ALICE");
    const auto account = manager.getAccount<SIPAccount>(alice.accountId_);
    CPPUNIT_ASSERT(account);
    LoopbackSipPeer peer;
    const auto target = fmt::format("sip:peer@127.0.0.1:{}", peer.port);
    auto call = manager.callFactory.newSipCall(account, Call::CallType::OUTGOING, {});
    CPPUNIT_ASSERT(call);
    call->setPeerNumber(target);
    call->setSipTransport(account->getTransport(), account->getContactHeader());
    call->getSDP().setPublishedIP("127.0.0.1", pj_AF_INET());
    alice.callId_ = call->getCallId();
    auto fromText = fmt::format("<sip:ALICE@127.0.0.1:{}>", alice.listeningPort_);
    auto from = pj_str(fromText.data());
    auto targetText = target;
    auto to = pj_str(targetText.data());
    pjsip_dialog* dialog = nullptr;
    pjsip_inv_session* session = nullptr;
    pjmedia_sdp_session* local = nullptr;
    if (!lateOffer) {
        auto offer = muxOffer(1, alice.listeningPort_, true);
        if (unsolicitedMux)
            offer.erase(offer.find("a=rtcp-mux\r\n"));
        CPPUNIT_ASSERT(call->getSDP().createOfferFromExternalSdp(offer));
        local = call->getSDP().getLocalSdpSession();
    }
    CPPUNIT_ASSERT(account->CreateClientDialogAndInvite(&from, &from, &to, nullptr, local, &dialog, &session));
    session->mod_data[manager.sipVoIPLink().getModId()] = call.get();
    call->setInviteSession(session);
    pjsip_tx_data* invite = nullptr;
    CPPUNIT_ASSERT(pjsip_inv_invite(session, &invite) == PJ_SUCCESS);
    CPPUNIT_ASSERT(pjsip_inv_send_msg(session, invite) == PJ_SUCCESS);
    CPPUNIT_ASSERT(call->setState(Call::CallState::ACTIVE, Call::ConnectionState::PROGRESSING));

    const auto request = peer.receive();
    CPPUNIT_ASSERT_MESSAGE(request, request.starts_with("INVITE "));
    CPPUNIT_ASSERT_EQUAL(lateOffer, request.find("application/sdp") == std::string::npos);
    auto sdp = muxOffer(1, peer.port, !lateOffer);
    if (!lateOffer && !unsolicitedMux)
        sdp.replace(sdp.find("opus"), sizeof("opus") - 1, "unsupported");
    constexpr std::string_view defaultTiming = "t=0 0\r\n";
    constexpr std::string_view lateOfferTiming = "t=4100000000 4100003600\r\n";
    if (lateOffer)
        sdp.replace(sdp.find(defaultTiming), defaultTiming.size(), lateOfferTiming);
    peer.send(fmt::format("SIP/2.0 200 OK\r\nVia: {}\r\nFrom: {}\r\nTo: {};tag=late-offer\r\n"
                          "Call-ID: {}\r\nCSeq: {}\r\nContact: <{}>\r\n"
                          "Content-Type: application/sdp\r\nContent-Length: {}\r\n\r\n{}",
                          sipHeader(request, "Via"),
                          sipHeader(request, "From"),
                          sipHeader(request, "To"),
                          sipHeader(request, "Call-ID"),
                          sipHeader(request, "CSeq"),
                          target,
                          sdp.size(),
                          sdp));
    auto ack = peer.receive();
    for (unsigned i = 0; i < 3 && ack.starts_with("INVITE "); ++i)
        ack = peer.receive();
    CPPUNIT_ASSERT_MESSAGE(ack, ack.starts_with("ACK "));
    if (lateOffer) {
        CPPUNIT_ASSERT_MESSAGE(ack, ack.find("\r\nm=audio 0 RTP/SAVP 77\r\n") != std::string::npos);
        CPPUNIT_ASSERT_MESSAGE(ack, ack.find(lateOfferTiming) != std::string::npos);
    } else {
        CPPUNIT_ASSERT_MESSAGE(ack, ack.find("application/sdp") == std::string::npos);
    }
    acknowledgeBye(peer, peer.receive());
    CPPUNIT_ASSERT(waitForSignal(alice, libjami::CallSignal::StateChange::name, StateEvent::OVER));
    CPPUNIT_ASSERT(waitForSignal(alice, libjami::CallSignal::StateChange::name, StateEvent::FAILURE));
}

void
SipBasicCallTest::audio_video_call(std::vector<MediaAttribute> offer,
                                   std::vector<MediaAttribute> answer,
                                   bool expectedToSucceed,
                                   bool validateMedia)
{
    configureTest();

    JAMI_LOG("=== Start a call and validate ===");

    std::string bobUri = callDataMap_["BOB"].userName_
                         + "@127.0.0.1:" + std::to_string(callDataMap_["BOB"].listeningPort_);

    callDataMap_["ALICE"].callId_ = libjami::placeCallWithMedia(callDataMap_["ALICE"].accountId_,
                                                                bobUri,
                                                                MediaAttribute::mediaAttributesToMediaMaps(offer));

    CPPUNIT_ASSERT(not callDataMap_["ALICE"].callId_.empty());

    JAMI_LOG("ALICE [{}] started a call with BOB [{}] and wait for answer",
             callDataMap_["ALICE"].accountId_,
             callDataMap_["BOB"].accountId_);

    // Give it some time to ring
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Wait for call to be processed.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"], libjami::CallSignal::StateChange::name, StateEvent::RINGING));

    // Wait for incoming call signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"], libjami::CallSignal::IncomingCall::name));

    // Answer the call.
    libjami::acceptWithMedia(callDataMap_["BOB"].accountId_,
                             callDataMap_["BOB"].callId_,
                             MediaAttribute::mediaAttributesToMediaMaps(answer));

    if (expectedToSucceed) {
        // Wait for media negotiation complete signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"],
                                     libjami::CallSignal::MediaNegotiationStatus::name,
                                     libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));

        // Wait for the StateChange signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"], libjami::CallSignal::StateChange::name, StateEvent::CURRENT));

        JAMI_LOG("BOB answered the call [{}]", callDataMap_["BOB"].callId_);

        // Wait for media negotiation complete signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"],
                                     libjami::CallSignal::MediaNegotiationStatus::name,
                                     libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));
        // Validate Alice's media
        if (validateMedia) {
            auto call = Manager::instance().getCallFromCallID(callDataMap_["ALICE"].callId_);
            auto activeMediaList = call->getMediaAttributeList();
            CPPUNIT_ASSERT_EQUAL(offer.size(), activeMediaList.size());
            // Audio
            CPPUNIT_ASSERT_EQUAL(MediaType::MEDIA_AUDIO, activeMediaList[0].type_);
            CPPUNIT_ASSERT_EQUAL(offer[0].enabled_, activeMediaList[0].enabled_);

            // Video
            if (offer.size() > 1) {
                CPPUNIT_ASSERT_EQUAL(MediaType::MEDIA_VIDEO, activeMediaList[1].type_);
                CPPUNIT_ASSERT_EQUAL(offer[1].enabled_, activeMediaList[1].enabled_);
            }
        }

        // Validate Bob's media
        if (validateMedia) {
            auto call = Manager::instance().getCallFromCallID(callDataMap_["BOB"].callId_);
            auto activeMediaList = call->getMediaAttributeList();
            CPPUNIT_ASSERT_EQUAL(answer.size(), activeMediaList.size());
            // Audio
            CPPUNIT_ASSERT_EQUAL(MediaType::MEDIA_AUDIO, activeMediaList[0].type_);
            CPPUNIT_ASSERT_EQUAL(answer[0].enabled_, activeMediaList[0].enabled_);

            // Video
            if (offer.size() > 1) {
                CPPUNIT_ASSERT_EQUAL(MediaType::MEDIA_VIDEO, activeMediaList[1].type_);
                CPPUNIT_ASSERT_EQUAL(answer[1].enabled_, activeMediaList[1].enabled_);
            }
        }

        // Give some time to media to start and flow
        std::this_thread::sleep_for(std::chrono::seconds(3));

        // Bob hang-up.
        JAMI_LOG("Hang up BOB's call and wait for ALICE to hang up");
        libjami::hangUp(callDataMap_["BOB"].accountId_, callDataMap_["BOB"].callId_);
    } else {
        // The media negotiation for the call is expected to fail, so we
        // should receive the signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"], libjami::CallSignal::StateChange::name, StateEvent::FAILURE));
    }

    // The hang-up signal will be emitted on caller's side (Alice) in both
    // success failure scenarios.

    CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"], libjami::CallSignal::StateChange::name, StateEvent::HUNGUP));

    JAMI_LOG("Call terminated on both sides");
}

void
SipBasicCallTest::tls_cipher_list_with_separators()
{
    const auto& supported = SIPAccount::getSupportedTlsCiphers();
    CPPUNIT_ASSERT(not supported.empty());
    const auto& cipher = supported.front();
    CPPUNIT_ASSERT(not cipher.empty());

    auto const account = Manager::instance().getAccount<SIPAccount>(callDataMap_["ALICE"].accountId_);
    CPPUNIT_ASSERT(account);
    auto details = account->getAccountDetails();
    details[ConfProperties::TLS::ENABLED] = "true";
    auto& ciphers = details[ConfProperties::TLS::CIPHERS];
    ciphers.clear();
    // The names fit within the limit, but their separators do not.
    for (size_t i = 0; i < 1000 / cipher.size(); ++i)
        ciphers += cipher + ' ';
    account->setAccountDetails(details);

    const auto* tls = account->getTlsSetting();
    CPPUNIT_ASSERT(tls->ciphers_num > 0);
    const auto length = tls->ciphers_num * cipher.size() + tls->ciphers_num - 1;
    CPPUNIT_ASSERT(length <= 1000);
    CPPUNIT_ASSERT(length + cipher.size() + 1 > 1000);
}

void
SipBasicCallTest::audio_only_test()
{
    // Test with video enabled on Alice's side and disabled
    // on Bob's side.

    JAMI_LOG("=== Begin test {} ===", __FUNCTION__);

    auto const aliceAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["ALICE"].accountId_);
    auto const bobAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["BOB"].accountId_);

    std::vector<MediaAttribute> offer;
    std::vector<MediaAttribute> answer;

    MediaAttribute audio(MediaType::MEDIA_AUDIO);
    MediaAttribute video(MediaType::MEDIA_VIDEO);

    // Configure Alice
    audio.enabled_ = true;
    audio.label_ = "audio_0";
    offer.emplace_back(audio);

    video.enabled_ = true;
    video.label_ = "video_0";
    aliceAcc->enableVideo(true);
    offer.emplace_back(video);

    // Configure Bob
    audio.enabled_ = true;
    audio.label_ = "audio_0";
    answer.emplace_back(audio);

    video.enabled_ = false;
    video.label_ = "video_0";
    bobAcc->enableVideo(false);
    answer.emplace_back(video);

    // Run the scenario
    audio_video_call(offer, answer);
}

void
SipBasicCallTest::audio_video_test()
{
    JAMI_LOG("=== Begin test {} ===", __FUNCTION__);

    auto const aliceAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["ALICE"].accountId_);
    auto const bobAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["BOB"].accountId_);

    std::vector<MediaAttribute> offer;
    std::vector<MediaAttribute> answer;

    MediaAttribute audio(MediaType::MEDIA_AUDIO);
    MediaAttribute video(MediaType::MEDIA_VIDEO);

    // Configure Alice
    audio.enabled_ = true;
    audio.label_ = "audio_0";
    offer.emplace_back(audio);

    video.enabled_ = true;
    video.label_ = "video_0";
    aliceAcc->enableVideo(true);
    offer.emplace_back(video);

    // Configure Bob
    audio.enabled_ = true;
    audio.label_ = "audio_0";
    answer.emplace_back(audio);

    video.enabled_ = true;
    video.label_ = "video_0";
    bobAcc->enableVideo(true);
    answer.emplace_back(video);

    // Run the scenario
    audio_video_call(offer, answer);
}

void
SipBasicCallTest::peer_answer_with_all_media_disabled()
{
    JAMI_LOG("=== Begin test {} ===", __FUNCTION__);

    auto const bobAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["BOB"].accountId_);

    std::vector<MediaAttribute> offer;
    std::vector<MediaAttribute> answer;

    MediaAttribute video(MediaType::MEDIA_VIDEO);

    // Configure Alice
    video.enabled_ = true;
    video.label_ = "video_0";
    video.secure_ = false;
    offer.emplace_back(video);

    // Configure Bob
    video.enabled_ = false;
    video.label_ = "video_0";
    video.secure_ = false;
    bobAcc->enableVideo(false);
    answer.emplace_back(video);

    // Run the scenario
    audio_video_call(offer, answer, false, false);
}

void
SipBasicCallTest::hold_resume_test()
{
    JAMI_LOG("=== Begin test {} ===", __FUNCTION__);

    auto const aliceAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["ALICE"].accountId_);
    auto const bobAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["BOB"].accountId_);

    std::vector<MediaAttribute> offer;
    std::vector<MediaAttribute> answer;

    MediaAttribute audio(MediaType::MEDIA_AUDIO);
    MediaAttribute video(MediaType::MEDIA_VIDEO);

    audio.enabled_ = true;
    audio.label_ = "audio_0";
    video.enabled_ = true;
    video.label_ = "video_0";

    // Alice's media
    offer.emplace_back(audio);
    offer.emplace_back(video);

    // Bob's media
    answer.emplace_back(audio);
    answer.emplace_back(video);

    {
        configureTest();

        JAMI_LOG("=== Start a call and validate ===");

        std::string bobUri = callDataMap_["BOB"].userName_
                             + "@127.0.0.1:" + std::to_string(callDataMap_["BOB"].listeningPort_);

        callDataMap_["ALICE"].callId_ = libjami::placeCallWithMedia(callDataMap_["ALICE"].accountId_,
                                                                    bobUri,
                                                                    MediaAttribute::mediaAttributesToMediaMaps(offer));

        CPPUNIT_ASSERT(not callDataMap_["ALICE"].callId_.empty());

        JAMI_LOG("ALICE [{}] started a call with BOB [{}] and wait for answer",
                 callDataMap_["ALICE"].accountId_,
                 callDataMap_["BOB"].accountId_);

        // Give it some time to ring
        std::this_thread::sleep_for(std::chrono::seconds(2));

        // Wait for call to be processed.
        CPPUNIT_ASSERT(
            waitForSignal(callDataMap_["ALICE"], libjami::CallSignal::StateChange::name, StateEvent::RINGING));

        // Wait for incoming call signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"], libjami::CallSignal::IncomingCall::name));

        // Answer the call.
        libjami::acceptWithMedia(callDataMap_["BOB"].accountId_,
                                 callDataMap_["BOB"].callId_,
                                 MediaAttribute::mediaAttributesToMediaMaps(answer));

        // Wait for media negotiation complete signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"],
                                     libjami::CallSignal::MediaNegotiationStatus::name,
                                     libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));

        // Wait for the StateChange signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"], libjami::CallSignal::StateChange::name, StateEvent::CURRENT));

        JAMI_LOG("BOB answered the call [{}]", callDataMap_["BOB"].callId_);

        // Wait for media negotiation complete signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"],
                                     libjami::CallSignal::MediaNegotiationStatus::name,
                                     libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));

        // Validate Alice's side of media direction
        {
            auto call = std::static_pointer_cast<SIPCall>(
                Manager::instance().getCallFromCallID(callDataMap_["ALICE"].callId_));
            auto& sdp = call->getSDP();
            auto mediaStreams = sdp.getMediaSlots();
            for (auto const& media : mediaStreams) {
                CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.first.direction_);
                CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.second.direction_);
            }
        }

        // Validate Bob's side of media direction
        {
            auto call = std::static_pointer_cast<SIPCall>(
                Manager::instance().getCallFromCallID(callDataMap_["BOB"].callId_));
            auto& sdp = call->getSDP();
            auto mediaStreams = sdp.getMediaSlots();
            for (auto const& media : mediaStreams) {
                CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.first.direction_);
                CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.second.direction_);
            }
        }

        // Give some time to media to start and flow
        std::this_thread::sleep_for(std::chrono::seconds(2));

        // Hold/Resume the call
        JAMI_LOG("Hold Alice's call");
        libjami::hold(callDataMap_["ALICE"].accountId_, callDataMap_["ALICE"].callId_);
        // Wait for the StateChange signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"], libjami::CallSignal::StateChange::name, StateEvent::HOLD));

        // Wait for media negotiation complete signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"],
                                     libjami::CallSignal::MediaNegotiationStatus::name,
                                     libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));
        {
            // Validate hold state.
            auto call = Manager::instance().getCallFromCallID(callDataMap_["ALICE"].callId_);
            auto activeMediaList = call->getMediaAttributeList();
            for (const auto& mediaAttr : activeMediaList) {
                CPPUNIT_ASSERT(mediaAttr.hold_);
            }
        }

        // Validate Alice's side of media direction
        {
            auto call = std::static_pointer_cast<SIPCall>(
                Manager::instance().getCallFromCallID(callDataMap_["ALICE"].callId_));
            auto& sdp = call->getSDP();
            auto mediaStreams = sdp.getMediaSlots();
            for (auto const& media : mediaStreams) {
                if (media.first.type == MediaType::MEDIA_AUDIO) {
                    CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.first.direction_);
                    CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.second.direction_);
                } else {
                    CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDONLY, media.first.direction_);
                    CPPUNIT_ASSERT_EQUAL(MediaDirection::RECVONLY, media.second.direction_);
                }
            }
        }

        // Validate Bob's side of media direction
        {
            auto call = std::static_pointer_cast<SIPCall>(
                Manager::instance().getCallFromCallID(callDataMap_["BOB"].callId_));
            auto& sdp = call->getSDP();
            auto mediaStreams = sdp.getMediaSlots();
            for (auto const& media : mediaStreams) {
                if (media.first.type == MediaType::MEDIA_AUDIO) {
                    CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.first.direction_);
                    CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.second.direction_);
                } else {
                    CPPUNIT_ASSERT_EQUAL(MediaDirection::RECVONLY, media.first.direction_);
                    CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDONLY, media.second.direction_);
                }
            }
        }

        std::this_thread::sleep_for(std::chrono::seconds(2));

        JAMI_LOG("Resume Alice's call");
        libjami::resume(callDataMap_["ALICE"].accountId_, callDataMap_["ALICE"].callId_);

        // Wait for the StateChange signal.
        CPPUNIT_ASSERT(
            waitForSignal(callDataMap_["ALICE"], libjami::CallSignal::StateChange::name, StateEvent::CURRENT));

        // Wait for media negotiation complete signal.
        CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"],
                                     libjami::CallSignal::MediaNegotiationStatus::name,
                                     libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));
        std::this_thread::sleep_for(std::chrono::seconds(2));

        {
            // Validate hold state.
            auto call = Manager::instance().getCallFromCallID(callDataMap_["ALICE"].callId_);
            auto activeMediaList = call->getMediaAttributeList();
            for (const auto& mediaAttr : activeMediaList) {
                CPPUNIT_ASSERT(not mediaAttr.hold_);
            }
        }

        // Bob hang-up.
        JAMI_LOG("Hang up BOB's call and wait for ALICE to hang up");
        libjami::hangUp(callDataMap_["BOB"].accountId_, callDataMap_["BOB"].callId_);

        // The hang-up signal will be emitted on caller's side (Alice) in both
        // success and failure scenarios.

        CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"], libjami::CallSignal::StateChange::name, StateEvent::HUNGUP));

        JAMI_LOG("Call terminated on both sides");
    }
}

void
SipBasicCallTest::blind_transfer_test()
{
    // Test a "blind" (a.k.a. unattended) transfer as described in
    // https://datatracker.ietf.org/doc/html/rfc5589

    /** Call transfer scenario:
     *
     * Alice and Bob are in an active call
     * Alice performs a call transfer (SIP REFER method) to Carla
     * Bob automatically accepts the transfer request
     * Alice ends the call with Bob
     * Bob send a new call invite to Carla
     * Carla accepts the call
     * Carl ends the call
     *
     * Here is a simplified version of a call flow from
     * rfc5589
     *
     *
       Alice                     Bob                      Carla
         |      REFER             |                        |
         |----------------------->|                        |
         |      202 Accepted      |                        |
         |<-----------------------|                        |
         |      BYE               |                        |
         |<-----------------------|                        |
         |      200 OK            |                        |
         |----------------------->|                        |
         |                        |     INVITE             |
         |                        |----------------------->|
         |                        |     200 OK             |
         |                        |<-----------------------|
     */

    JAMI_LOG("=== Begin test {} ===", __FUNCTION__);

    auto const aliceAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["ALICE"].accountId_);
    auto const bobAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["BOB"].accountId_);
    auto const carlaAcc = Manager::instance().getAccount<SIPAccount>(callDataMap_["CARLA"].accountId_);

    aliceAcc->enableIceForMedia(false);
    bobAcc->enableIceForMedia(false);
    carlaAcc->enableIceForMedia(false);

    std::vector<MediaAttribute> offer;
    std::vector<MediaAttribute> answer;

    MediaAttribute audio(MediaType::MEDIA_AUDIO);
    MediaAttribute video(MediaType::MEDIA_VIDEO);

    audio.enabled_ = true;
    audio.label_ = "audio_0";

    // Alice's media
    offer.emplace_back(audio);

    // Bob's media
    answer.emplace_back(audio);

    configureTest();

    JAMI_LOG("=== Start a call and validate ===");

    std::string bobUri = callDataMap_["BOB"].userName_
                         + "@127.0.0.1:" + std::to_string(callDataMap_["BOB"].listeningPort_);

    callDataMap_["ALICE"].callId_ = libjami::placeCallWithMedia(callDataMap_["ALICE"].accountId_,
                                                                bobUri,
                                                                MediaAttribute::mediaAttributesToMediaMaps(offer));

    CPPUNIT_ASSERT(not callDataMap_["ALICE"].callId_.empty());

    JAMI_LOG("ALICE [{}] started a call with BOB [{}] and wait for answer",
             callDataMap_["ALICE"].accountId_,
             callDataMap_["BOB"].accountId_);

    // Give it some time to ring
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Wait for call to be processed.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"], libjami::CallSignal::StateChange::name, StateEvent::RINGING));

    // Wait for incoming call signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"], libjami::CallSignal::IncomingCall::name));

    // Answer the call.
    libjami::acceptWithMedia(callDataMap_["BOB"].accountId_,
                             callDataMap_["BOB"].callId_,
                             MediaAttribute::mediaAttributesToMediaMaps(answer));

    // Wait for media negotiation complete signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"],
                                 libjami::CallSignal::MediaNegotiationStatus::name,
                                 libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));

    // Wait for the StateChange signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"], libjami::CallSignal::StateChange::name, StateEvent::CURRENT));

    JAMI_LOG("BOB answered the call [{}]", callDataMap_["BOB"].callId_);

    // Wait for media negotiation complete signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"],
                                 libjami::CallSignal::MediaNegotiationStatus::name,
                                 libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));

    // Give some time to media to start and flow
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Transfer the call to Carla
    std::string carlaUri = carlaAcc->getUsername()
                           + "@127.0.0.1:" + std::to_string(callDataMap_["CARLA"].listeningPort_);

    libjami::transfer(callDataMap_["ALICE"].accountId_, callDataMap_["ALICE"].callId_,
                      carlaUri); // TODO. Check trim

    // Expect Alice's call to end.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["ALICE"], libjami::CallSignal::StateChange::name, StateEvent::HUNGUP));

    // Wait for the new call to be processed.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"], libjami::CallSignal::StateChange::name, StateEvent::RINGING));

    // Wait for incoming call signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["CARLA"], libjami::CallSignal::IncomingCall::name));

    // Let it ring
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Carla answers the call.
    libjami::acceptWithMedia(callDataMap_["CARLA"].accountId_,
                             callDataMap_["CARLA"].callId_,
                             MediaAttribute::mediaAttributesToMediaMaps(answer));

    // Wait for media negotiation complete signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["CARLA"],
                                 libjami::CallSignal::MediaNegotiationStatus::name,
                                 libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));

    // Wait for the StateChange signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["CARLA"], libjami::CallSignal::StateChange::name, StateEvent::CURRENT));

    JAMI_LOG("CARLA answered the call [{}]", callDataMap_["BOB"].callId_);

    // Wait for media negotiation complete signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"],
                                 libjami::CallSignal::MediaNegotiationStatus::name,
                                 libjami::Media::MediaNegotiationStatusEvents::NEGOTIATION_SUCCESS));
    // Wait for the StateChange signal.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["BOB"], libjami::CallSignal::StateChange::name, StateEvent::CURRENT));

    // Validate Carla's side of media direction
    {
        auto call = std::static_pointer_cast<SIPCall>(
            Manager::instance().getCallFromCallID(callDataMap_["CARLA"].callId_));
        auto& sdp = call->getSDP();
        auto mediaStreams = sdp.getMediaSlots();
        for (auto const& media : mediaStreams) {
            CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.first.direction_);
            CPPUNIT_ASSERT_EQUAL(MediaDirection::SENDRECV, media.second.direction_);
        }
    }

    // NOTE:
    // For now, we dont validate Bob's media because currently
    // test does not update BOB's call ID (callDataMap_["BOB"].callId_
    // still point to the first call).
    // It seems there is no easy way to get the ID of the new call
    // made by Bob to Carla.

    // Give some time to media to start and flow
    std::this_thread::sleep_for(std::chrono::seconds(2));

    // Bob hang-up.
    JAMI_LOG("Hang up CARLA's call and wait for CARLA to hang up");
    libjami::hangUp(callDataMap_["CARLA"].accountId_, callDataMap_["CARLA"].callId_);

    // Expect end call on Carla's side.
    CPPUNIT_ASSERT(waitForSignal(callDataMap_["CARLA"], libjami::CallSignal::StateChange::name, StateEvent::HUNGUP));

    JAMI_LOG("Calls normally ended on both sides");
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::SipBasicCallTest::name())

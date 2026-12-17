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

#include <condition_variable>
#include <future>
#include <string>
#include <fstream>
#include <streambuf>
#include <git2.h>
#include <filesystem>
#include <msgpack.hpp>

#include "manager.h"
#include "jamidht/conversation.h"
#include "jamidht/conversation_module.h"
#include "jamidht/conversationrepository.h"
#include "jamidht/jamiaccount.h"
#include "../../test_runner.h"
#include "jami.h"
#include "base64.h"
#include "fileutils.h"
#include "account_const.h"
#include "common.h"

using namespace std::string_literals;
using namespace std::literals::chrono_literals;
using namespace libjami::Account;

namespace jami {
namespace test {

struct UserData
{
    std::string conversationId;
    bool removed {false};
    bool requestReceived {false};
    bool requestRemoved {false};
    bool registered {false};
    bool stopped {false};
    bool deviceAnnounced {false};
    bool contactAdded {false};
    bool contactRemoved {false};
    std::string profilePath;
    std::string payloadTrustRequest;
    std::string trustRequestFrom;
    std::string trustRequestConvId;
    std::vector<libjami::SwarmMessage> messages;
    std::vector<libjami::SwarmMessage> messagesUpdated;
};

class ConversationRequestTest : public CppUnit::TestFixture
{
public:
    ~ConversationRequestTest() { libjami::fini(); }
    static std::string name() { return "ConversationRequest"; }
    void setUp();
    void tearDown();

    void testAcceptTrustRemoveConvReq();
    void acceptConvReqAlsoAddContact();
    void testGetRequests();
    void testSilentGroupInvitation();
    void testDeclineRequest();
    void testSyncDeclinedRequestTwiceDoesNotRetrigger();
    void testSyncDeclinedRequestPreservesNewerTrustRequest();
    void testSyncLeftFeedInvitation();
    void testSyncConversationInfosBeforeClone();
    void testAddContact();
    void testIncomingTrustRequestArgumentOrder();
    void testDeclineConversationRequestRemoveTrustRequest();
    void testMalformedTrustRequest();
    void testRequestWithInvalidConversationId();
    void testAddContactDeleteAndReAdd();
    void testRemoveContact();
    void testRemoveContactMultiDevice();
    void testRemoveSelfDoesntRemoveConversation();
    void testRemoveConversationUpdateContactDetails();
    void testBanContact();
    void testBanContactRestartAccount();
    void testBanContactRemoveTrustRequest();
    void testAddOfflineContactThenConnect();
    void testDeclineTrustRequestDoNotGenerateAnother();
    void testRemoveContactRemoveSyncing();
    void testRemoveConversationRemoveSyncing();
    void testCacheRequestFromClient();
    void testNeedsSyncingWithForCloning();
    void testRemoveContactRemoveTrustRequest();
    void testAddConversationNoPresenceThenConnects();
    void testRequestBigPayload();
    void testBothRemoveReadd();
    void doNotLooseMetadata();
    std::string aliceId;
    UserData aliceData;
    std::string bobId;
    UserData bobData;
    std::string bob2Id;
    UserData bob2Data;
    std::string carlaId;
    UserData carlaData;

    std::mutex mtx;
    std::condition_variable cv;

    void connectSignals();

private:
    CPPUNIT_TEST_SUITE(ConversationRequestTest);
    CPPUNIT_TEST(testAcceptTrustRemoveConvReq);
    CPPUNIT_TEST(acceptConvReqAlsoAddContact);
    CPPUNIT_TEST(testGetRequests);
    CPPUNIT_TEST(testSilentGroupInvitation);
    CPPUNIT_TEST(testDeclineRequest);
    CPPUNIT_TEST(testSyncDeclinedRequestTwiceDoesNotRetrigger);
    CPPUNIT_TEST(testSyncDeclinedRequestPreservesNewerTrustRequest);
    CPPUNIT_TEST(testSyncLeftFeedInvitation);
    CPPUNIT_TEST(testSyncConversationInfosBeforeClone);
    CPPUNIT_TEST(testAddContact);
    CPPUNIT_TEST(testIncomingTrustRequestArgumentOrder);
    CPPUNIT_TEST(testDeclineConversationRequestRemoveTrustRequest);
    CPPUNIT_TEST(testMalformedTrustRequest);
    CPPUNIT_TEST(testRequestWithInvalidConversationId);
    CPPUNIT_TEST(testAddContactDeleteAndReAdd);
    CPPUNIT_TEST(testRemoveContact);
    CPPUNIT_TEST(testRemoveContactMultiDevice);
    CPPUNIT_TEST(testRemoveSelfDoesntRemoveConversation);
    CPPUNIT_TEST(testRemoveConversationUpdateContactDetails);
    CPPUNIT_TEST(testBanContact);
    CPPUNIT_TEST(testBanContactRestartAccount);
    CPPUNIT_TEST(testBanContactRemoveTrustRequest);
    CPPUNIT_TEST(testAddOfflineContactThenConnect);
    CPPUNIT_TEST(testDeclineTrustRequestDoNotGenerateAnother);
    CPPUNIT_TEST(testRemoveContactRemoveSyncing);
    CPPUNIT_TEST(testRemoveConversationRemoveSyncing);
    CPPUNIT_TEST(testCacheRequestFromClient);
    CPPUNIT_TEST(testNeedsSyncingWithForCloning);
    CPPUNIT_TEST(testRemoveContactRemoveTrustRequest);
    CPPUNIT_TEST(testAddConversationNoPresenceThenConnects);
    CPPUNIT_TEST(testRequestBigPayload);
    CPPUNIT_TEST(testBothRemoveReadd);
    CPPUNIT_TEST(doNotLooseMetadata);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(ConversationRequestTest, ConversationRequestTest::name());

void
ConversationRequestTest::setUp()
{
    // Init daemon
    libjami::init(libjami::InitFlag(libjami::LIBJAMI_FLAG_DEBUG | libjami::LIBJAMI_FLAG_CONSOLE_LOG));
    if (not Manager::instance().initialized)
        CPPUNIT_ASSERT(libjami::start("jami-sample.yml"));

    auto actors = load_actors("actors/alice-bob-carla.yml");
    aliceId = actors["alice"];
    bobId = actors["bob"];
    carlaId = actors["carla"];
    aliceData = {};
    bobData = {};
    bob2Data = {};
    carlaData = {};

    Manager::instance().sendRegister(carlaId, false);
    wait_for_announcement_of({aliceId, bobId});
}
void
ConversationRequestTest::connectSignals()
{
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::VolatileDetailsChanged>(
        [&](const std::string& accountId, const std::map<std::string, std::string>&) {
            std::lock_guard lk {mtx};
            if (accountId == aliceId) {
                auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
                auto details = aliceAccount->getVolatileAccountDetails();
                auto daemonStatus = details[libjami::Account::ConfProperties::Registration::STATUS];
                if (daemonStatus == "REGISTERED") {
                    aliceData.registered = true;
                } else if (daemonStatus == "UNREGISTERED") {
                    aliceData.stopped = true;
                }
                auto deviceAnnounced = details[libjami::Account::VolatileProperties::DEVICE_ANNOUNCED];
                aliceData.deviceAnnounced = deviceAnnounced == "true";
            } else if (accountId == bobId) {
                auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
                auto details = bobAccount->getVolatileAccountDetails();
                auto daemonStatus = details[libjami::Account::ConfProperties::Registration::STATUS];
                if (daemonStatus == "REGISTERED") {
                    bobData.registered = true;
                } else if (daemonStatus == "UNREGISTERED") {
                    bobData.stopped = true;
                }
                auto deviceAnnounced = details[libjami::Account::VolatileProperties::DEVICE_ANNOUNCED];
                bobData.deviceAnnounced = deviceAnnounced == "true";
            } else if (accountId == bob2Id) {
                auto bob2Account = Manager::instance().getAccount<JamiAccount>(bob2Id);
                auto details = bob2Account->getVolatileAccountDetails();
                auto daemonStatus = details[libjami::Account::ConfProperties::Registration::STATUS];
                if (daemonStatus == "REGISTERED") {
                    bob2Data.registered = true;
                } else if (daemonStatus == "UNREGISTERED") {
                    bob2Data.stopped = true;
                }
                auto deviceAnnounced = details[libjami::Account::VolatileProperties::DEVICE_ANNOUNCED];
                bob2Data.deviceAnnounced = deviceAnnounced == "true";
            } else if (accountId == carlaId) {
                auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
                auto details = carlaAccount->getVolatileAccountDetails();
                auto daemonStatus = details[libjami::Account::ConfProperties::Registration::STATUS];
                if (daemonStatus == "REGISTERED") {
                    carlaData.registered = true;
                } else if (daemonStatus == "UNREGISTERED") {
                    carlaData.stopped = true;
                }
                auto deviceAnnounced = details[libjami::Account::VolatileProperties::DEVICE_ANNOUNCED];
                carlaData.deviceAnnounced = deviceAnnounced == "true";
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationReady>(
        [&](const std::string& accountId, const std::string& conversationId) {
            std::lock_guard lk {mtx};
            if (accountId == aliceId) {
                aliceData.conversationId = conversationId;
            } else if (accountId == bobId) {
                bobData.conversationId = conversationId;
            } else if (accountId == bob2Id) {
                bob2Data.conversationId = conversationId;
            } else if (accountId == carlaId) {
                carlaData.conversationId = conversationId;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::IncomingTrustRequest>(
        [&](const std::string& account_id,
            const std::string& conversationId,
            const std::string& from,
            const std::vector<uint8_t>& payload,
            time_t /*received*/) {
            std::lock_guard lk {mtx};
            auto payloadStr = std::string(payload.data(), payload.data() + payload.size());
            if (account_id == aliceId) {
                aliceData.payloadTrustRequest = payloadStr;
                aliceData.trustRequestFrom = from;
                aliceData.trustRequestConvId = conversationId;
            } else if (account_id == bobId) {
                bobData.payloadTrustRequest = payloadStr;
                bobData.trustRequestFrom = from;
                bobData.trustRequestConvId = conversationId;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationRequestReceived>(
        [&](const std::string& accountId,
            const std::string& /* conversationId */,
            std::map<std::string, std::string> /*metadatas*/) {
            std::lock_guard lk {mtx};
            if (accountId == aliceId) {
                aliceData.requestReceived = true;
            } else if (accountId == bobId) {
                bobData.requestReceived = true;
            } else if (accountId == bob2Id) {
                bob2Data.requestReceived = true;
            } else if (accountId == carlaId) {
                carlaData.requestReceived = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationRequestDeclined>(
        [&](const std::string& accountId, const std::string&) {
            std::lock_guard lk {mtx};
            if (accountId == bobId) {
                bobData.requestRemoved = true;
            } else if (accountId == bob2Id) {
                bob2Data.requestRemoved = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageReceived>(
        [&](const std::string& accountId, const std::string& /* conversationId */, libjami::SwarmMessage message) {
            std::lock_guard lk {mtx};
            if (accountId == aliceId) {
                aliceData.messages.emplace_back(message);
            } else if (accountId == bobId) {
                bobData.messages.emplace_back(message);
            } else if (accountId == carlaId) {
                carlaData.messages.emplace_back(message);
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageUpdated>(
        [&](const std::string& accountId, const std::string& /* conversationId */, libjami::SwarmMessage message) {
            std::lock_guard lk {mtx};
            if (accountId == aliceId) {
                aliceData.messagesUpdated.emplace_back(message);
            } else if (accountId == bobId) {
                bobData.messagesUpdated.emplace_back(message);
            } else if (accountId == carlaId) {
                carlaData.messagesUpdated.emplace_back(message);
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationRemoved>(
        [&](const std::string& accountId, const std::string&) {
            std::lock_guard lk {mtx};
            if (accountId == aliceId)
                aliceData.removed = true;
            else if (accountId == bobId)
                bobData.removed = true;
            else if (accountId == bob2Id)
                bob2Data.removed = true;
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::ContactAdded>(
        [&](const std::string& accountId, const std::string&, bool) {
            std::lock_guard lk {mtx};
            if (accountId == bobId) {
                bobData.contactAdded = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::ContactRemoved>(
        [&](const std::string& accountId, const std::string&, bool) {
            std::lock_guard lk {mtx};
            if (accountId == bobId) {
                bobData.contactRemoved = true;
            } else if (accountId == bob2Id) {
                bob2Data.contactRemoved = true;
            }
            cv.notify_one();
        }));

    libjami::registerSignalHandlers(confHandlers);
}

void
ConversationRequestTest::tearDown()
{
    auto bobArchive = std::filesystem::current_path() / "bob.gz";
    std::filesystem::remove(bobArchive);

    if (bob2Id.empty()) {
        wait_for_removal_of({aliceId, bobId, carlaId});
    } else {
        wait_for_removal_of({aliceId, bobId, carlaId, bob2Id});
    }
}

void
ConversationRequestTest::testAcceptTrustRemoveConvReq()
{
    connectSignals();
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    CPPUNIT_ASSERT(bobAccount->getTrustRequests().size() == 1);
    libjami::acceptConversationRequest(bobId, aliceData.conversationId);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    }
    CPPUNIT_ASSERT(bobAccount->getTrustRequests().size() == 0);
}

void
ConversationRequestTest::acceptConvReqAlsoAddContact()
{
    connectSignals();
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
        bobData.requestReceived = false;
    }

    bobAccount->addContact(aliceUri);
    bobAccount->sendTrustRequest(aliceUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
            auto aliceContact = aliceAccount->getContactInfo(bobUri);
            auto bobContact = bobAccount->getContactInfo(aliceUri);
            return aliceContact && aliceContact->confirmed && bobContact && bobContact->confirmed
                   && !bobAccount->convModule()->getOneToOneConversation(aliceUri).empty();
        }));
    }
    auto convId2 = libjami::startConversation(aliceId);
    libjami::addConversationMember(aliceId, convId2, bobUri);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    libjami::acceptConversationRequest(bobId, convId2);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    }
    std::this_thread::sleep_for(5s);
    CPPUNIT_ASSERT(bobAccount->getTrustRequests().size() == 0);
}

void
ConversationRequestTest::testGetRequests()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    auto requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT(requests.size() == 1);
    CPPUNIT_ASSERT(requests.front()["id"] == convId);
}

void
ConversationRequestTest::testSilentGroupInvitation()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri, true);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    const auto requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT_EQUAL(std::size_t(1), requests.size());
    CPPUNIT_ASSERT_EQUAL(convId, requests.front().at("id"));
    CPPUNIT_ASSERT_EQUAL(std::string("true"), requests.front().at("silent"));
    const auto outgoing = ConversationModule::convInfos(aliceId).at(convId);
    CPPUNIT_ASSERT(outgoing.silentInvites.contains(bobUri));

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto module = aliceAccount->convModule();
    SyncMsg snapshot;
    auto& synced = snapshot.c[convId];
    synced = outgoing;
    const auto sent = outgoing.invited.at(bobUri);
    synced.setInvitation(bobUri, sent);
    module->onSyncData(snapshot, aliceAccount->getUsername(), {});
    CPPUNIT_ASSERT(ConversationModule::convInfos(aliceId).at(convId).silentInvites.contains(bobUri));

    synced.setInvitation(bobUri, sent + 1ms);
    module->onSyncData(snapshot, aliceAccount->getUsername(), {});
    const auto newer = ConversationModule::convInfos(aliceId).at(convId);
    CPPUNIT_ASSERT(newer.invited.at(bobUri) == sent + 1ms);
    CPPUNIT_ASSERT(!newer.silentInvites.contains(bobUri));

    libjami::acceptConversationRequest(bobId, convId);
    std::unique_lock lk {mtx};
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.conversationId == convId; }));
}

void
ConversationRequestTest::testDeclineRequest()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    libjami::declineConversationRequest(bobId, convId);
    // Decline request
    auto requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT(requests.size() == 0);
}

void
ConversationRequestTest::testSyncDeclinedRequestTwiceDoesNotRetrigger()
{
    // Receiving the same declined conversation request from another device
    // multiple times must be a no-op after the first time, otherwise two
    // devices keep re-detecting a "change" and re-syncing it to each other,
    // ping-ponging declined requests forever.
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();

    // Count declined signals for bob (overrides the handler from connectSignals())
    int declinedCount = 0;
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationRequestDeclined>(
        [&](const std::string& accountId, const std::string&) {
            std::lock_guard lk {mtx};
            if (accountId == bobId)
                ++declinedCount;
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);

    // Simulate sync data from another of bob's devices carrying an already
    // declined conversation request.
    ConversationRequest req;
    req.conversationId = "0000000000000000000000000000000000000000";
    req.from = aliceUri;
    req.received = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
    req.declined = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
    SyncMsg msg;
    msg.cr[req.conversationId] = req;

    auto fakeDeviceId = "7e7c131d49795db3c9e8b864029826bc8e5fbf9d36082093999bdc5741e2898e"s;
    auto syncTrustRequest = [&] {
        DeviceSync sync;
        sync.date = nowMs().time_since_epoch().count();
        sync.trust_requests.emplace(dht::InfoHash(aliceUri),
                                    TrustRequest {{}, req.conversationId, req.received, {}, req.received});
        bobAccount->accountManager()->onSyncData(std::move(sync), DeviceId(fakeDeviceId));
        CPPUNIT_ASSERT_EQUAL(size_t {1}, bobAccount->getTrustRequests().size());
    };
    syncTrustRequest();
    bobAccount->convModule()->onSyncData(msg, bobUri, fakeDeviceId);
    CPPUNIT_ASSERT_EQUAL(1, declinedCount);
    CPPUNIT_ASSERT(bobAccount->getTrustRequests().empty());

    // Re-receiving the exact same declined request must not re-detect a change
    syncTrustRequest();
    bobAccount->convModule()->onSyncData(msg, bobUri, fakeDeviceId);
    CPPUNIT_ASSERT_EQUAL(1, declinedCount);
    CPPUNIT_ASSERT(bobAccount->getTrustRequests().empty());

    auto file = fileutils::loadFile("incomingTrustRequests", bobAccount->getPath());
    std::map<dht::InfoHash, TrustRequest> persistedRequests;
    msgpack::unpack(reinterpret_cast<const char*>(file.data()), file.size()).get().convert(persistedRequests);
    CPPUNIT_ASSERT(persistedRequests.empty());
}

void
ConversationRequestTest::testSyncDeclinedRequestPreservesNewerTrustRequest()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();
    auto accountManager = bobAccount->accountManager();
    auto fakeDeviceId = "7e7c131d49795db3c9e8b864029826bc8e5fbf9d36082093999bdc5741e2898e"s;

    ConversationRequest declined;
    declined.conversationId = "0000000000000000000000000000000000000000";
    declined.from = aliceUri;
    declined.received = nowMs();
    declined.declined = declined.received;
    SyncMsg msg;
    msg.cr[declined.conversationId] = declined;
    bobAccount->convModule()->onSyncData(msg, bobUri, fakeDeviceId);

    for (const auto& request : {
             TrustRequest {{}, "1111111111111111111111111111111111111111", declined.received, {}, declined.received},
             TrustRequest {{}, declined.conversationId, declined.received + 1s, {}, declined.received + 1s},
             TrustRequest {{}, declined.conversationId, declined.received + 1s, {}, {}},
         }) {
        DeviceSync sync;
        sync.date = nowMs().time_since_epoch().count();
        sync.trust_requests.emplace(dht::InfoHash(aliceUri), request);
        accountManager->onSyncData(std::move(sync), DeviceId(fakeDeviceId));
        CPPUNIT_ASSERT_EQUAL(size_t {1}, bobAccount->getTrustRequests().size());
        CPPUNIT_ASSERT(!accountManager->discardTrustRequest(aliceUri, declined.conversationId, declined.declined));

        bobAccount->convModule()->onSyncData(msg, bobUri, fakeDeviceId);
        auto requests = bobAccount->getTrustRequests();
        CPPUNIT_ASSERT_EQUAL(size_t {1}, requests.size());
        CPPUNIT_ASSERT_EQUAL(request.conversationId,
                             requests.front().at(libjami::Account::TrustRequest::CONVERSATIONID));
        CPPUNIT_ASSERT(accountManager->discardTrustRequest(aliceUri));
    }
}

void
ConversationRequestTest::testSyncLeftFeedInvitation()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto module = bobAccount->convModule();
    const auto bobUri = bobAccount->getUsername();
    const auto aliceUri = aliceAccount->getUsername();
    const auto now = nowMs();
    ConvInfo left("1111111111111111111111111111111111111111"s);
    left.created = now - 2s;
    left.removed = now - 1s;
    left.erased = left.removed;
    left.mode = ConversationMode::FEED;
    left.members = {aliceUri, bobUri};
    ConversationRequest invitation;
    invitation.conversationId = left.id;
    invitation.from = aliceUri;
    invitation.received = left.removed;
    invitation.metadatas = {{"mode", std::to_string(int(ConversationMode::FEED))}, {"title", "Test feed"}};
    SyncMsg msg;
    msg.c[left.id] = left;
    msg.cr[left.id] = invitation;

    const auto additions = std::make_shared<std::atomic_int>(0);
    libjami::registerSignalHandlers(
        {libjami::exportable_callback<libjami::ConversationSignal::ConversationAdded>(
            [additions, bobId = bobId, convId = left.id](const std::string& accountId, const std::string& id) {
                if (accountId == bobId && id == convId)
                    ++*additions;
            })});
    module->onSyncData(msg, bobUri, "");
    CPPUNIT_ASSERT_EQUAL(size_t {1}, libjami::getConversationRequests(bobId).size());
    CPPUNIT_ASSERT_EQUAL(0, additions->load());
    module->onSyncData(msg, bobUri, "");
    CPPUNIT_ASSERT_EQUAL(size_t {1}, libjami::getConversationRequests(bobId).size());
    auto stale = msg;
    stale.cr[left.id].received = left.created - 1s;
    module->onSyncData(stale, bobUri, "");
    CPPUNIT_ASSERT_EQUAL(size_t {1}, libjami::getConversationRequests(bobId).size());
    stale.cr.clear();
    stale.c[left.id].removed = {};
    module->onSyncData(stale, bobUri, "");
    CPPUNIT_ASSERT_EQUAL(size_t {1}, libjami::getConversationRequests(bobId).size());
    module->loadConversations();
    CPPUNIT_ASSERT_EQUAL(size_t {1}, libjami::getConversationRequests(bobId).size());
    module->declineConversationRequest(left.id);
    module->onSyncData(msg, bobUri, "");
    CPPUNIT_ASSERT(libjami::getConversationRequests(bobId).empty());

    auto active = left;
    active.created = now + 1ms;
    SyncMsg accepted;
    accepted.c[left.id] = active;
    module->onSyncData(accepted, bobUri, "");
    CPPUNIT_ASSERT_EQUAL(1, additions->load());
    const auto infos = libjami::conversationInfos(bobId, left.id);
    CPPUNIT_ASSERT_EQUAL("true"s, infos.at("syncing"));
    CPPUNIT_ASSERT_EQUAL(std::to_string(toSecondsSinceEpoch(invitation.received)), infos.at("created"));
    CPPUNIT_ASSERT(infos.contains("createdMs"));
    CPPUNIT_ASSERT_EQUAL(std::to_string(toMillisecondsSinceEpoch(active.created)), infos.at("createdMs"));
    module->onSyncData(accepted, bobUri, "");
    module->onSyncData(msg, bobUri, "");
    CPPUNIT_ASSERT_EQUAL(1, additions->load());
    CPPUNIT_ASSERT(libjami::getConversationRequests(bobId).empty());
}

void
ConversationRequestTest::testSyncConversationInfosBeforeClone()
{
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto module = bobAccount->convModule();
    const auto bobUri = bobAccount->getUsername();
    const auto deviceId = "7e7c131d49795db3c9e8b864029826bc8e5fbf9d36082093999bdc5741e2898e"s;
    ConvInfo info("1111111111111111111111111111111111111111"s);
    info.created = nowMs();
    info.mode = ConversationMode::FEED;
    info.members = {bobUri};

    auto metadataOnAdd = std::make_shared<std::promise<std::map<std::string, std::string>>>();
    auto added = metadataOnAdd->get_future();
    libjami::registerSignalHandlers({libjami::exportable_callback<libjami::ConversationSignal::ConversationAdded>(
        [metadataOnAdd, bobId = bobId, convId = info.id](const std::string& accountId, const std::string& id) {
            if (accountId == bobId && id == convId)
                metadataOnAdd->set_value(libjami::conversationInfos(accountId, id));
        })});
    SyncMsg msg;
    msg.c[info.id] = info;
    module->onSyncData(msg, bobUri, deviceId);

    CPPUNIT_ASSERT(added.wait_for(0s) == std::future_status::ready);
    CPPUNIT_ASSERT(!module->getConversation(info.id));
    const auto infos = added.get();
    CPPUNIT_ASSERT_EQUAL(std::to_string(static_cast<int>(info.mode)), infos.at(ConversationMapKeys::MODE));
    CPPUNIT_ASSERT_EQUAL("true"s, infos.at("syncing"));
    CPPUNIT_ASSERT(infos.contains("createdMs"));
    CPPUNIT_ASSERT_EQUAL(std::to_string(toMillisecondsSinceEpoch(info.created)), infos.at("createdMs"));

    msg.c[info.id].removed = info.created + 1ms;
    module->onSyncData(msg, bobUri, deviceId);
    CPPUNIT_ASSERT(libjami::conversationInfos(bobId, info.id).empty());
}

void
ConversationRequestTest::testAddContact()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 5s, [&]() { return !aliceData.conversationId.empty(); }));
    }
    ConversationRepository repo(aliceAccount, aliceData.conversationId);
    // Mode must be one to one
    CPPUNIT_ASSERT(repo.mode() == ConversationMode::ONE_TO_ONE);
    // Assert that repository exists
    auto repoPath = fileutils::get_data_dir() / aliceId / "conversations" / aliceData.conversationId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(repoPath));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
            return !bobData.conversationId.empty() && aliceMsgSize + 1 == aliceData.messages.size();
        }));
    }
    auto clonedPath = fileutils::get_data_dir() / bobId / "conversations" / aliceData.conversationId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(clonedPath));
    auto bobMember = clonedPath / "members" / (bobUri + ".crt");
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(bobMember));
}

void
ConversationRequestTest::testIncomingTrustRequestArgumentOrder()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(
            cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived && !aliceData.conversationId.empty(); }));
    }

    // The 2nd argument is the conversation id and the 3rd is the peer URI, not the
    // opposite. Both are std::string, so only an explicit assertion can catch a swap.
    CPPUNIT_ASSERT_EQUAL(aliceUri, bobData.trustRequestFrom);
    CPPUNIT_ASSERT_EQUAL(aliceData.conversationId, bobData.trustRequestConvId);
    CPPUNIT_ASSERT(bobData.trustRequestFrom != bobData.trustRequestConvId);

    // The URI reported by the signal must be directly usable to accept the request.
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(bobData.trustRequestFrom));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    }
    CPPUNIT_ASSERT_EQUAL(aliceData.conversationId, bobData.conversationId);
}

void
ConversationRequestTest::testDeclineConversationRequestRemoveTrustRequest()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    // Decline request
    auto requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT(requests.size() == 1);
    auto trustRequests = libjami::getTrustRequests(bobId);
    CPPUNIT_ASSERT(trustRequests.size() == 1);
    libjami::declineConversationRequest(bobId, aliceData.conversationId);
    requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT(requests.size() == 0);
    trustRequests = libjami::getTrustRequests(bobId);
    CPPUNIT_ASSERT(trustRequests.size() == 0);
}

void
ConversationRequestTest::testMalformedTrustRequest()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    // Decline request
    auto requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT(requests.size() == 1);
    auto trustRequests = libjami::getTrustRequests(bobId);
    CPPUNIT_ASSERT(trustRequests.size() == 1);
    // This will let the trust request (not libjami::declineConversationRequest)
    bobAccount->convModule()->declineConversationRequest(aliceData.conversationId);
    requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT(requests.size() == 0);
    trustRequests = libjami::getTrustRequests(bobId);
    CPPUNIT_ASSERT(trustRequests.size() == 1);
    // Reload conversation will fix the state (the trustRequest is removed in another thread)
    bobAccount->convModule()->loadConversations();
    requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT(requests.size() == 0);

    auto start = std::chrono::steady_clock::now();

    auto requestDeclined = false;
    do {
        trustRequests = libjami::getTrustRequests(bobId);
        requestDeclined = trustRequests.size() == 0;
        if (!requestDeclined)
            std::this_thread::sleep_for(1s);
    } while (not requestDeclined
             and std::chrono::steady_clock::now() - start < std::chrono::seconds(WAIT_FOR_REMOVAL_TIMEOUT));

    CPPUNIT_ASSERT(requestDeclined);
}

void
ConversationRequestTest::testRequestWithInvalidConversationId()
{
    connectSignals();

    CPPUNIT_ASSERT(ConversationRepository::isValidConversationId("0123456789abcdef0123456789abcdef01234567"));
    CPPUNIT_ASSERT(!ConversationRepository::isValidConversationId(""));
    CPPUNIT_ASSERT(!ConversationRepository::isValidConversationId("0123456789abcdef0123456789abcdef0123456"));
    CPPUNIT_ASSERT(!ConversationRepository::isValidConversationId("0123456789ABCDEF0123456789ABCDEF01234567"));
    CPPUNIT_ASSERT(!ConversationRepository::isValidConversationId("../../../../../../tmp/jami-evil-directory"));

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();

    // Alice is a confirmed contact of Bob: a one-to-one request from her would be cloned
    // without any user interaction, so the id must be refused before reaching the disk.
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    }

    auto evilPath = std::filesystem::temp_directory_path() / "jami-evil-directory";
    auto convsPath = fileutils::get_data_dir() / bobId / "conversations";
    auto depth = std::distance(convsPath.begin(), convsPath.end());
    std::string evilId;
    for (decltype(depth) i = 0; i < depth; ++i)
        evilId += "../";
    evilId += evilPath.relative_path().string();
    std::error_code ec;
    std::filesystem::create_directories(evilPath, ec);
    auto witness = evilPath / "witness";
    std::ofstream(witness) << "keep me";

    auto nbConvs = libjami::getConversations(bobId).size();
    auto nbRequests = libjami::getConversationRequests(bobId).size();
    for (const auto& id : {evilId, std::string("../") + bobData.conversationId, std::string("")}) {
        for (auto mode : {"0", "1"}) {
            ConversationRequest req;
            req.conversationId = id;
            req.from = aliceUri;
            req.metadatas["mode"] = mode;
            req.received = nowMs();
            bobAccount->convModule()->onConversationRequest(aliceUri, req.toJson());
            bobAccount->convModule()->onTrustRequest(aliceUri, id, {}, req.received, req.received);
            bobAccount->convModule()->fetchNewCommits(aliceUri, std::string(aliceAccount->currentDeviceId()), id, "");
        }
    }
    std::this_thread::sleep_for(2s);

    CPPUNIT_ASSERT_EQUAL(nbConvs, libjami::getConversations(bobId).size());
    CPPUNIT_ASSERT_EQUAL(nbRequests, libjami::getConversationRequests(bobId).size());
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(witness));
    CPPUNIT_ASSERT(!std::filesystem::exists(evilPath.string() + ".bak.tmp"));
    CPPUNIT_ASSERT(!std::filesystem::exists(evilPath.string() + ".clone.tmp"));
    for (const auto& [id, info] : ConversationModule::convInfos(bobId))
        CPPUNIT_ASSERT(ConversationRepository::isValidConversationId(id));
    std::filesystem::remove_all(evilPath, ec);
}

void
ConversationRequestTest::testAddContactDeleteAndReAdd()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
            return !bobData.conversationId.empty() && aliceMsgSize + 1 == aliceData.messages.size();
        }));
    }
    const auto conversationId = aliceAccount->convModule()->getOneToOneConversation(bobUri);
    CPPUNIT_ASSERT(!conversationId.empty());
    CPPUNIT_ASSERT(conversationId == bobAccount->convModule()->getOneToOneConversation(aliceUri));

    // removeContact
    aliceAccount->removeContact(bobUri, false);
    std::this_thread::sleep_for(5s); // wait a bit that connections are closed

    // re-add
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    const auto newConversationId = aliceAccount->convModule()->getOneToOneConversation(bobUri);
    CPPUNIT_ASSERT(!newConversationId.empty() && newConversationId != conversationId);
    // Bob should automatically accept the trust request for the new conversation.
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
            return bobAccount->convModule()->getOneToOneConversation(aliceUri) == newConversationId;
        }));
    }
}

void
ConversationRequestTest::testRemoveContact()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    // Check created files
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    }

    bobAccount->removeContact(aliceUri, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.removed; }));
    }
    auto details = bobAccount->getContactDetails(aliceUri);
    CPPUNIT_ASSERT(details.find("removed") != details.end() && details["removed"] != "0");

    aliceAccount->removeContact(bobUri, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 20s, [&]() { return aliceData.removed; }));
    }

    std::this_thread::sleep_for(5s); // There is no signal, but daemon should then erase the repository

    auto repoPath = fileutils::get_data_dir() / aliceId / "conversations" / aliceData.conversationId;
    CPPUNIT_ASSERT(!std::filesystem::is_directory(repoPath));

    repoPath = fileutils::get_data_dir() / bobId / "conversations" / bobData.conversationId;
    CPPUNIT_ASSERT(!std::filesystem::is_directory(repoPath));
}

void
ConversationRequestTest::testRemoveContactMultiDevice()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    // Add second device for Bob
    auto bobArchive = std::filesystem::current_path() / "bob.gz";
    std::filesystem::remove(bobArchive);
    bobAccount->exportArchive(bobArchive);

    std::map<std::string, std::string> details = libjami::getAccountTemplate("RING");
    details[ConfProperties::TYPE] = "RING";
    details[ConfProperties::DISPLAYNAME] = "BOB2";
    details[ConfProperties::ALIAS] = "BOB2";
    details[ConfProperties::UPNP_ENABLED] = "true";
    details[ConfProperties::ARCHIVE_PASSWORD] = "";
    details[ConfProperties::ARCHIVE_PATH] = bobArchive;

    bob2Id = Manager::instance().addAccount(details);

    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bob2Data.deviceAnnounced; }));
    }
    // First, Alice adds Bob
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived && bob2Data.requestReceived; }));
    }

    // Bob1 decline via removeContact, both device should remove the request
    bobAccount->removeContact(aliceUri, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestRemoved && bob2Data.requestRemoved; }));
    }
}

void
ConversationRequestTest::testRemoveSelfDoesntRemoveConversation()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    // Check created files
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    }
    aliceAccount->removeContact(aliceUri, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(!cv.wait_for(lk, 10s, [&]() { return aliceData.removed; }));
    }
    auto repoPath = fileutils::get_data_dir() / aliceId / "conversations" / aliceData.conversationId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(repoPath));
}

void
ConversationRequestTest::testRemoveConversationUpdateContactDetails()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    // Check created files
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    }
    auto oldConvId = bobData.conversationId;
    auto contacts = bobAccount->accountManager()->getContacts();
    const auto peer = dht::InfoHash(aliceUri);
    const auto added = nowMs() - 24h;
    contacts.at(peer).added = added;
    bobAccount->accountManager()->getInfo()->contacts->setContacts(contacts);
    CPPUNIT_ASSERT(libjami::removeConversation(bobId, oldConvId));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.removed; }));
    }

    auto details = bobAccount->getContactDetails(aliceUri);
    CPPUNIT_ASSERT(details[libjami::Account::TrustRequest::CONVERSATIONID] != oldConvId);
    CPPUNIT_ASSERT(bobAccount->getContactInfo(aliceUri)->added == added);
    CPPUNIT_ASSERT(bobAccount->getContactInfo(aliceUri)->isActive());
}

void
ConversationRequestTest::testBanContact()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    // Check created files
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    }
    bobAccount->removeContact(aliceUri, true);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(!cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 2 == aliceData.messages.size(); }));
    }
    auto repoPath = fileutils::get_data_dir() / bobId / "conversations" / bobData.conversationId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(repoPath));
}

void
ConversationRequestTest::testBanContactRestartAccount()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    bool conversationReady = false, requestReceived = false, memberMessageGenerated = false;
    std::string convId = "";
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::IncomingTrustRequest>(
        [&](const std::string& account_id,
            const std::string& /*conversationId*/,
            const std::string& /*from*/,
            const std::vector<uint8_t>& /*payload*/,
            time_t /*received*/) {
            std::lock_guard lk {mtx};
            if (account_id == bobId)
                requestReceived = true;
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationReady>(
        [&](const std::string& accountId, const std::string& conversationId) {
            std::lock_guard lk {mtx};
            if (accountId == aliceId) {
                convId = conversationId;
            } else if (accountId == bobId) {
                conversationReady = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageReceived>(
        [&](const std::string& accountId, const std::string& conversationId, const libjami::SwarmMessage& message) {
            std::lock_guard lk {mtx};
            if (accountId == aliceId && conversationId == convId && message.type == CommitType::MEMBER) {
                memberMessageGenerated = true;
            }
            cv.notify_one();
        }));
    bool contactRemoved = false;
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::ContactRemoved>(
        [&](const std::string& accountId, const std::string& uri, bool) {
            std::lock_guard lk {mtx};
            if (accountId == bobId && uri == aliceUri) {
                contactRemoved = true;
            }
            cv.notify_one();
        }));
    auto aliceConnected = false;
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::VolatileDetailsChanged>(
        [&](const std::string&, const std::map<std::string, std::string>&) {
            auto details = aliceAccount->getVolatileAccountDetails();
            auto daemonStatus = details[libjami::Account::ConfProperties::Registration::STATUS];
            std::lock_guard lk {mtx};
            if (daemonStatus == "REGISTERED") {
                aliceConnected = true;
            } else if (daemonStatus == "UNREGISTERED") {
                aliceConnected = false;
            }
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 5s, [&]() { return !convId.empty(); }));
    }
    // Check created files
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return requestReceived; }));
    }
    memberMessageGenerated = false;
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return memberMessageGenerated; }));
    }

    memberMessageGenerated = false;
    bobAccount->removeContact(aliceUri, true);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return contactRemoved; }));
    }

    aliceConnected = true;
    Manager::instance().sendRegister(aliceId, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !aliceConnected; }));
    }

    // Connect alice, it will trigger the bootstrap
    auto statusBootstrap = Conversation::BootstrapStatus::SUCCESS;
    // alice is banned so bootstrap MUST fail
    aliceAccount->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        statusBootstrap = status;
        cv.notify_one();
    });
    Manager::instance().sendRegister(aliceId, true);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return statusBootstrap == Conversation::BootstrapStatus::FAILED; }));
    }
}

void
ConversationRequestTest::testBanContactRemoveTrustRequest()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    // Check created files
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    bobAccount->removeContact(aliceUri, true);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 5s, [&]() { return bobData.requestRemoved; }));
    }
    auto requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT(requests.size() == 0);
}

void
ConversationRequestTest::testAddOfflineContactThenConnect()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);

    aliceAccount->addContact(carlaUri);
    aliceAccount->sendTrustRequest(carlaUri, {});
    std::this_thread::sleep_for(5s); // Wait 5 secs for the put to happen
    Manager::instance().sendRegister(carlaId, true);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, std::chrono::seconds(60), [&]() { return carlaData.requestReceived; }));
    }
    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(carlaAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.messages.size() == aliceMsgSize + 1; }));
    }
}

void
ConversationRequestTest::testDeclineTrustRequestDoNotGenerateAnother()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    aliceAccount->trackBuddyPresence(bobUri, true);

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    CPPUNIT_ASSERT(bobAccount->discardTrustRequest(aliceUri));
    std::this_thread::sleep_for(10s); // Wait a bit
    Manager::instance().sendRegister(bobId, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.stopped; }));
    }
    // Trigger on peer online
    bobData.deviceAnnounced = false;
    bobData.requestReceived = false;
    Manager::instance().sendRegister(bobId, true);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.deviceAnnounced; }));
        CPPUNIT_ASSERT(!cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
}

void
ConversationRequestTest::testRemoveContactRemoveSyncing()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    Manager::instance().sendRegister(aliceId, false); // This avoid to sync immediately
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.contactAdded; }));
    }

    CPPUNIT_ASSERT(libjami::getConversations(bobId).size() == 1);
    bobAccount->removeContact(aliceUri, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.contactRemoved; }));
    }

    CPPUNIT_ASSERT(libjami::getConversations(bobId).size() == 0);
}

void
ConversationRequestTest::testRemoveConversationRemoveSyncing()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    Manager::instance().sendRegister(aliceId, false); // This avoid to sync immediately
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.contactAdded; }));
    }
    // At this point the conversation should be there and syncing.

    CPPUNIT_ASSERT(libjami::getConversations(bobId).size() == 1);
    auto oldConvId = aliceData.conversationId;
    CPPUNIT_ASSERT(libjami::removeConversation(bobId, aliceData.conversationId));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.conversationId != oldConvId; }));
    }
}

void
ConversationRequestTest::testCacheRequestFromClient()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    aliceAccount->addContact(bobUri);
    std::vector<uint8_t> payload = {0x64, 0x64, 0x64};
    aliceAccount->sendTrustRequest(bobUri,
                                   payload); // Random payload, just care with the file
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    auto cachedPath = fileutils::get_cache_dir() / aliceId / "requests" / bobUri;
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(cachedPath));
    CPPUNIT_ASSERT(fileutils::loadFile(cachedPath) == payload);

    CPPUNIT_ASSERT(bobAccount->getTrustRequests().size() == 1);
    libjami::acceptConversationRequest(bobId, aliceData.conversationId);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    }
    // cachedPath is removed on confirmation (from the DHT), so this can take a few secs to come
    auto removed = false;
    for (int i = 0; i <= 10; ++i) {
        if (!std::filesystem::is_regular_file(cachedPath)) {
            removed = true;
            break;
        }
        std::this_thread::sleep_for(1s);
    }
    CPPUNIT_ASSERT(removed);
}

void
ConversationRequestTest::testNeedsSyncingWithForCloning()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    auto aliceDevice = std::string(aliceAccount->currentDeviceId());

    CPPUNIT_ASSERT(!bobAccount->convModule()->needsSyncingWith(aliceUri));
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    Manager::instance().sendRegister(aliceId, false); // This avoid to sync immediately
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.contactAdded; }));
    }
    // At this point the conversation should be there and syncing.

    CPPUNIT_ASSERT(libjami::getConversations(bobId).size() == 1);
    CPPUNIT_ASSERT(bobAccount->convModule()->needsSyncingWith(aliceUri));
}

void
ConversationRequestTest::testRemoveContactRemoveTrustRequest()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    // Add second device for Bob
    auto bobArchive = std::filesystem::current_path().string() + "/bob.gz";
    std::remove(bobArchive.c_str());
    bobAccount->exportArchive(bobArchive);

    std::map<std::string, std::string> details = libjami::getAccountTemplate("RING");
    details[ConfProperties::TYPE] = "RING";
    details[ConfProperties::DISPLAYNAME] = "BOB2";
    details[ConfProperties::ALIAS] = "BOB2";
    details[ConfProperties::UPNP_ENABLED] = "true";
    details[ConfProperties::ARCHIVE_PASSWORD] = "";
    details[ConfProperties::ARCHIVE_PATH] = bobArchive;

    bob2Id = Manager::instance().addAccount(details);

    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bob2Data.deviceAnnounced; }));
    }
    auto bob2Account = Manager::instance().getAccount<JamiAccount>(bob2Id);

    // First, Alice adds Bob
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived && bob2Data.requestReceived; }));
    }

    // Bob1 accepts, both device should get it
    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
            return !bobData.conversationId.empty() && !bob2Data.conversationId.empty()
                   && aliceMsgSize + 1 == aliceData.messages.size();
        }));
    };

    // Bob2 remove Alice ; Bob1 should not have any trust requests
    bob2Account->removeContact(aliceUri, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.contactRemoved && bob2Data.contactRemoved; }));
    }
    std::this_thread::sleep_for(10s); // Wait a bit to ensure that everything is update (via synced)
    CPPUNIT_ASSERT(bobAccount->getTrustRequests().size() == 0);
    CPPUNIT_ASSERT(bob2Account->getTrustRequests().size() == 0);
}

void
ConversationRequestTest::testAddConversationNoPresenceThenConnects()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);
    carlaAccount->publishPresence(false);

    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    std::string convId = "";
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationReady>(
        [&](const std::string& accountId, const std::string& conversationId) {
            std::lock_guard lk {mtx};
            if (accountId == aliceId) {
                convId = conversationId;
            }
            cv.notify_one();
        }));
    auto carlaConnected = false;
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::VolatileDetailsChanged>(
        [&](const std::string&, const std::map<std::string, std::string>&) {
            std::lock_guard lk {mtx};
            auto details = carlaAccount->getVolatileAccountDetails();
            auto daemonStatus = details[libjami::Account::ConfProperties::Registration::STATUS];
            if (daemonStatus == "REGISTERED") {
                carlaConnected = true;
            } else if (daemonStatus == "UNREGISTERED") {
                carlaConnected = false;
            }
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);
    aliceAccount->addContact(carlaUri);
    std::this_thread::sleep_for(5s); // Wait 5 secs for the put to happen
    Manager::instance().sendRegister(carlaId, true);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaConnected; }));
    }
    carlaAccount->addContact(aliceUri);
    std::this_thread::sleep_for(5s); // Wait 5 secs for the put to happen
    carlaAccount->publishPresence(true);

    Manager::instance().sendRegister(carlaId, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !carlaConnected; }));
    }
    convId.clear();
    Manager::instance().sendRegister(carlaId, true);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaConnected; }));
    }
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !convId.empty(); }));
    }

    auto carlaDetails = carlaAccount->getContactDetails(aliceUri);
    auto aliceDetails = aliceAccount->getContactDetails(carlaUri);
    CPPUNIT_ASSERT(carlaDetails["conversationId"] == aliceDetails["conversationId"]
                   && aliceDetails["conversationId"] == convId);
}

void
ConversationRequestTest::testRequestBigPayload()
{
    connectSignals();
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    aliceAccount->addContact(bobUri);

    auto data = std::string(64000, 'A');
    std::vector<uint8_t> payload(data.begin(), data.end());
    aliceAccount->sendTrustRequest(bobUri, payload);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    CPPUNIT_ASSERT(bobAccount->getTrustRequests().size() == 1);
    libjami::acceptConversationRequest(bobId, aliceData.conversationId);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    }
    CPPUNIT_ASSERT(bobAccount->getTrustRequests().size() == 0);
}

void
ConversationRequestTest::testBothRemoveReadd()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    }
    const auto conversationId = aliceAccount->convModule()->getOneToOneConversation(bobUri);
    CPPUNIT_ASSERT(!conversationId.empty());
    CPPUNIT_ASSERT(conversationId == bobAccount->convModule()->getOneToOneConversation(aliceUri));

    // removeContact
    aliceAccount->removeContact(bobUri, false);
    bobAccount->removeContact(aliceUri, false);
    std::this_thread::sleep_for(5s); // wait a bit that connections are closed

    // re-add
    bobData.conversationId.clear();
    bobData.requestReceived = false;
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    }
    const auto newConversationId = aliceAccount->convModule()->getOneToOneConversation(bobUri);
    CPPUNIT_ASSERT(!newConversationId.empty());
    CPPUNIT_ASSERT(newConversationId != conversationId);
    CPPUNIT_ASSERT(newConversationId == bobAccount->convModule()->getOneToOneConversation(aliceUri));
}

void
ConversationRequestTest::doNotLooseMetadata()
{
    add_confirmed_contact(bobId, aliceId);
    std::cout << "\nRunning test: " << __func__ << std::endl;
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    libjami::startConversation(aliceId);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.conversationId != ""; }));
    }

    auto aliceMsgSize = aliceData.messages.size();
    aliceAccount->convModule()->updateConversationInfos(aliceData.conversationId, {{"title", "My awesome swarm"}});
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    }

    libjami::addConversationMember(aliceId, aliceData.conversationId, bobUri);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    }

    Manager::instance().sendRegister(aliceId, false);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.stopped; }));
    }

    libjami::acceptConversationRequest(bobId, aliceData.conversationId);
    {
        std::unique_lock lk {mtx};
        CPPUNIT_ASSERT(!cv.wait_for(lk, 10s, [&]() { return bobData.conversationId != ""; }));
    }

    // Force reset
    bobAccount->convModule()->loadConversations();
    auto infos = libjami::conversationInfos(bobId, aliceData.conversationId);
    CPPUNIT_ASSERT(infos["syncing"] == "true");
    CPPUNIT_ASSERT(infos["title"] == "My awesome swarm");
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::ConversationRequestTest::name())

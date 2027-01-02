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

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <future>
#include <string>
#include <fstream>
#include <streambuf>
#include <git2.h>
#include <filesystem>
#include <msgpack.hpp>

#include "../../test_runner.h"
#include "account_const.h"
#include "archiver.h"
#include "base64.h"
#include "common.h"
#include "conversation/conversationcommon.h"
#include "fileutils.h"
#include "jami.h"
#include "jamidht/commit_message.h"
#include "manager.h"
#include <dhtnet/certstore.h>

using namespace std::string_literals;
using namespace std::literals::chrono_literals;
using namespace libjami::Account;

namespace jami {
namespace test {

struct UserData
{
    std::string conversationId;
    bool requestReceived {false};
    bool registered {false};
    bool stopped {false};
    bool deviceAnnounced {false};
    std::vector<libjami::SwarmMessage> messages;
    std::vector<std::string> permissions;
};

class ConversationFetchSentTest : public CppUnit::TestFixture
{
public:
    ~ConversationFetchSentTest() { libjami::fini(); }
    static std::string name() { return "Conversation"; }
    void setUp();
    void tearDown();
    std::string createFakeConversation(std::shared_ptr<JamiAccount> account, const std::string& fakeCert = "");

    std::string aliceId;
    UserData aliceData;
    std::string alice2Id;
    UserData alice2Data;
    std::string bobId;
    UserData bobData;
    std::string bob2Id;
    UserData bob2Data;
    std::string carlaId;
    UserData carlaData;

    std::mutex mtx;
    std::condition_variable cv;

    template<typename Rep, typename Period, typename Predicate>
    bool waitFor(const std::chrono::duration<Rep, Period>& timeout, Predicate&& predicate)
    {
        std::unique_lock lk {mtx};
        return cv.wait_for(lk, timeout, std::forward<Predicate>(predicate));
    }

    void connectSignals();

private:
    void testSyncFetch();
    void testSyncAfterDisconnection();
    void testDisplayedOnLoad();
    void testSwarmLoadedPermissions();
    void testCallHistoryQueuedDuringFetch();
    void testFailedFetchIsRetried();

    CPPUNIT_TEST_SUITE(ConversationFetchSentTest);
    CPPUNIT_TEST(testSyncFetch);
    CPPUNIT_TEST(testSyncAfterDisconnection);
    CPPUNIT_TEST(testDisplayedOnLoad);
    CPPUNIT_TEST(testCallHistoryQueuedDuringFetch);
    CPPUNIT_TEST(testFailedFetchIsRetried);
    CPPUNIT_TEST(testSwarmLoadedPermissions);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(ConversationFetchSentTest, ConversationFetchSentTest::name());

void
ConversationFetchSentTest::setUp()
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
    alice2Data = {};
    bobData = {};
    bob2Data = {};
    carlaData = {};

    Manager::instance().sendRegister(carlaId, false);
    wait_for_announcement_of({aliceId, bobId});
}

void
ConversationFetchSentTest::connectSignals()
{
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::VolatileDetailsChanged>(
        [&](const std::string& accountId, const std::map<std::string, std::string>&) {
            std::lock_guard guard {mtx};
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
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmLoaded>(
        [&](uint32_t,
            const std::string& accountId,
            const std::string& /* conversationId */,
            std::vector<libjami::SwarmMessage> messages,
            const std::vector<std::string>& permissions) {
            std::lock_guard guard {mtx};
            if (accountId == aliceId) {
                aliceData.messages.insert(aliceData.messages.end(), messages.begin(), messages.end());
                aliceData.permissions = permissions;
            } else if (accountId == bobId) {
                bobData.messages.insert(bobData.messages.end(), messages.begin(), messages.end());
            } else if (accountId == bob2Id) {
                bob2Data.messages.insert(bob2Data.messages.end(), messages.begin(), messages.end());
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationReady>(
        [&](const std::string& accountId, const std::string& conversationId) {
            std::lock_guard guard {mtx};
            if (accountId == aliceId) {
                aliceData.conversationId = conversationId;
            } else if (accountId == alice2Id) {
                alice2Data.conversationId = conversationId;
            } else if (accountId == bobId) {
                bobData.conversationId = conversationId;
            } else if (accountId == bob2Id) {
                bob2Data.conversationId = conversationId;
            } else if (accountId == carlaId) {
                carlaData.conversationId = conversationId;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationRequestReceived>(
        [&](const std::string& accountId,
            const std::string& /* conversationId */,
            std::map<std::string, std::string> /*metadatas*/) {
            std::lock_guard guard {mtx};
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
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageReceived>(
        [&](const std::string& accountId, const std::string& /* conversationId */, libjami::SwarmMessage message) {
            std::lock_guard guard {mtx};
            if (accountId == aliceId) {
                aliceData.messages.emplace_back(message);
            } else if (accountId == bobId) {
                bobData.messages.emplace_back(message);
            } else if (accountId == bob2Id) {
                bob2Data.messages.emplace_back(message);
            } else if (accountId == carlaId) {
                carlaData.messages.emplace_back(message);
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::AccountMessageStatusChanged>(
        [&](const std::string& accountId,
            const std::string& /*conversationId*/,
            const std::string& peer,
            const std::string& msgId,
            int status) {
            std::lock_guard guard {mtx};
            auto placeMessage = [&](auto& data) {
                for (auto& dataMsg : data.messages) {
                    if (dataMsg.id == msgId) {
                        dataMsg.status[peer] = status;
                        return;
                    }
                }
            };
            if (accountId == aliceId) {
                placeMessage(aliceData);
            } else if (accountId == bobId) {
                placeMessage(bobData);
            } else if (accountId == bob2Id) {
                placeMessage(bob2Data);
            }
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);
}

void
ConversationFetchSentTest::tearDown()
{
    auto bobArchive = std::filesystem::current_path().string() + "/bob.gz";
    std::remove(bobArchive.c_str());
    auto aliceArchive = std::filesystem::current_path().string() + "/alice.gz";
    std::remove(aliceArchive.c_str());
    if (!alice2Id.empty()) {
        wait_for_removal_of(alice2Id);
    }

    if (bob2Id.empty()) {
        wait_for_removal_of({aliceId, bobId, carlaId});
    } else {
        wait_for_removal_of({aliceId, bobId, carlaId, bob2Id});
    }
}

void
ConversationFetchSentTest::testSyncAfterDisconnection()
{
    std::cout << "\nRunning test: " << __func__ << std::endl;
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    // Bob creates a second device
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

    // Disconnect bob2, to create a valid conv betwen Alice and Bob1
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return bob2Data.deviceAnnounced; }));

    // Create conversation between alice and bob
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return bobData.requestReceived; }));
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return !bobData.conversationId.empty() && !bob2Data.conversationId.empty(); }));

    std::this_thread::sleep_for(5s); // Wait for all join messages to be received

    // bob send 4 messages
    auto aliceMsgSize = aliceData.messages.size(), bob2MsgSize = bob2Data.messages.size(),
         bobMsgSize = bobData.messages.size();
    libjami::sendMessage(bobId, bobData.conversationId, "1"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 1 && bobData.messages.size() == bobMsgSize + 1
               && bob2Data.messages.size() == bob2MsgSize + 1;
    }));
    auto msgId1 = aliceData.messages.rbegin()->id;
    auto getMsgStatus = [&](const auto& data, const auto& id, const auto& peer) {
        for (const auto& msg : data.messages) {
            if (msg.id == id && msg.status.find(peer) != msg.status.end()) {
                return static_cast<libjami::Account::MessageStates>(msg.status.at(peer));
            }
        }
        return libjami::Account::MessageStates::UNKNOWN;
    };
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId1, aliceUri) == libjami::Account::MessageStates::SENT
               && getMsgStatus(bob2Data, msgId1, aliceUri) == libjami::Account::MessageStates::SENT;
    }));
    libjami::sendMessage(bobId, bobData.conversationId, "2"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 2 && bobData.messages.size() == bobMsgSize + 2
               && bob2Data.messages.size() == bob2MsgSize + 2;
    }));
    auto msgId2 = aliceData.messages.rbegin()->id;
    // Because bob2Data.status is here only on update, but msgReceived can be good directly at first
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId2, aliceUri) == libjami::Account::MessageStates::SENT
               && getMsgStatus(bob2Data, msgId2, aliceUri) == libjami::Account::MessageStates::SENT;
    }));
    libjami::sendMessage(bobId, bobData.conversationId, "3"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 3 && bobData.messages.size() == bobMsgSize + 3
               && bob2Data.messages.size() == bob2MsgSize + 3;
    }));
    auto msgId3 = aliceData.messages.rbegin()->id;
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId3, aliceUri) == libjami::Account::MessageStates::SENT
               && getMsgStatus(bob2Data, msgId3, aliceUri) == libjami::Account::MessageStates::SENT;
    }));
    libjami::sendMessage(bobId, bobData.conversationId, "4"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 4 && bobData.messages.size() == bobMsgSize + 4
               && bob2Data.messages.size() == bob2MsgSize + 4;
    }));
    auto msgId4 = aliceData.messages.rbegin()->id;
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId4, aliceUri) == libjami::Account::MessageStates::SENT
               && getMsgStatus(bob2Data, msgId4, aliceUri) == libjami::Account::MessageStates::SENT;
    }));

    // Bob is disabled. Bob2 will get the infos
    Manager::instance().sendRegister(bobId, false);
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return bobData.stopped; }));

    // Second message is set to displayed by alice
    aliceAccount->setMessageDisplayed("swarm:" + aliceData.conversationId, msgId2, 3);
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bob2Data, msgId1, aliceUri) == libjami::Account::MessageStates::DISPLAYED
               && getMsgStatus(bob2Data, msgId2, aliceUri) == libjami::Account::MessageStates::DISPLAYED;
    }));
    CPPUNIT_ASSERT(getMsgStatus(bobData, msgId1, aliceUri) != libjami::Account::MessageStates::DISPLAYED);

    // Alice is disabled so she will not sync
    Manager::instance().sendRegister(aliceId, false);
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return aliceData.stopped; }));

    // Bob is enabled again, should sync infos with bob2
    Manager::instance().sendRegister(bobId, true);
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId1, aliceUri) == libjami::Account::MessageStates::DISPLAYED
               && getMsgStatus(bobData, msgId2, aliceUri) == libjami::Account::MessageStates::DISPLAYED;
    }));
}

void
ConversationFetchSentTest::testSyncFetch()
{
    std::cout << "\nRunning test: " << __func__ << std::endl;
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    // Bob creates a second device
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

    // Disconnect bob2, to create a valid conv betwen Alice and Bob1
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return bob2Data.deviceAnnounced; }));

    // Create conversation between alice and bob
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return bobData.requestReceived; }));
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return !bobData.conversationId.empty() && !bob2Data.conversationId.empty(); }));

    std::this_thread::sleep_for(5s); // Wait for all join messages to be received

    // bob send 4 messages
    auto aliceMsgSize = aliceData.messages.size(), bob2MsgSize = bob2Data.messages.size(),
         bobMsgSize = bobData.messages.size();
    libjami::sendMessage(bobId, bobData.conversationId, "1"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 1 && bobData.messages.size() == bobMsgSize + 1
               && bob2Data.messages.size() == bob2MsgSize + 1;
    }));
    auto msgId1 = aliceData.messages.rbegin()->id;
    auto getMsgStatus = [&](const auto& data, const auto& id, const auto& peer) {
        for (const auto& msg : data.messages) {
            if (msg.id == id && msg.status.find(peer) != msg.status.end()) {
                return static_cast<libjami::Account::MessageStates>(msg.status.at(peer));
            }
        }
        return libjami::Account::MessageStates::UNKNOWN;
    };
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId1, aliceUri) == libjami::Account::MessageStates::SENT
               && getMsgStatus(bob2Data, msgId1, aliceUri) == libjami::Account::MessageStates::SENT;
    }));
    libjami::sendMessage(bobId, bobData.conversationId, "2"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 2 && bobData.messages.size() == bobMsgSize + 2
               && bob2Data.messages.size() == bob2MsgSize + 2;
    }));
    auto msgId2 = aliceData.messages.rbegin()->id;
    // Because bob2Data.status is here only on update, but msgReceived can be good directly at first
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId2, aliceUri) == libjami::Account::MessageStates::SENT
               && getMsgStatus(bob2Data, msgId2, aliceUri) == libjami::Account::MessageStates::SENT;
    }));
    libjami::sendMessage(bobId, bobData.conversationId, "3"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 3 && bobData.messages.size() == bobMsgSize + 3
               && bob2Data.messages.size() == bob2MsgSize + 3;
    }));
    auto msgId3 = aliceData.messages.rbegin()->id;
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId3, aliceUri) == libjami::Account::MessageStates::SENT
               && getMsgStatus(bob2Data, msgId3, aliceUri) == libjami::Account::MessageStates::SENT;
    }));
    libjami::sendMessage(bobId, bobData.conversationId, "4"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 4 && bobData.messages.size() == bobMsgSize + 4
               && bob2Data.messages.size() == bob2MsgSize + 4;
    }));
    auto msgId4 = aliceData.messages.rbegin()->id;
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId4, aliceUri) == libjami::Account::MessageStates::SENT
               && getMsgStatus(bob2Data, msgId4, aliceUri) == libjami::Account::MessageStates::SENT;
    }));

    // Second message is set to displayed by alice
    aliceAccount->setMessageDisplayed("swarm:" + aliceData.conversationId, msgId2, 3);
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId1, aliceUri) == libjami::Account::MessageStates::DISPLAYED
               && getMsgStatus(bob2Data, msgId1, aliceUri) == libjami::Account::MessageStates::DISPLAYED
               && getMsgStatus(bobData, msgId2, aliceUri) == libjami::Account::MessageStates::DISPLAYED
               && getMsgStatus(bob2Data, msgId2, aliceUri) == libjami::Account::MessageStates::DISPLAYED;
    }));
    // Other messages are still set to received
    CPPUNIT_ASSERT(getMsgStatus(bobData, msgId3, aliceUri) == libjami::Account::MessageStates::SENT
                   && getMsgStatus(bob2Data, msgId3, aliceUri) == libjami::Account::MessageStates::SENT
                   && getMsgStatus(bobData, msgId4, aliceUri) == libjami::Account::MessageStates::SENT
                   && getMsgStatus(bob2Data, msgId4, aliceUri) == libjami::Account::MessageStates::SENT);

    // Get conversation members should show the same information
    auto membersInfos = libjami::getConversationMembers(bobId, bobData.conversationId);
    CPPUNIT_ASSERT(std::find_if(membersInfos.begin(),
                                membersInfos.end(),
                                [&](auto infos) { return infos["uri"] == aliceUri && infos["lastDisplayed"] == msgId2; })
                   != membersInfos.end());

    // Alice is disabled
    Manager::instance().sendRegister(aliceId, false); // This avoid to sync immediately
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return aliceData.stopped; }));

    // Bob send 2 more messages
    bob2MsgSize = bob2Data.messages.size();
    libjami::sendMessage(bobId, bobData.conversationId, "5"s, "");
    libjami::sendMessage(bobId, bobData.conversationId, "6"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return bob2Data.messages.size() == bob2MsgSize + 2; }));
    auto msgId5 = bobData.messages.rbegin()->id;
    auto msgId6 = (bobData.messages.rbegin() + 1)->id;
    // No update
    CPPUNIT_ASSERT(!waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId5, aliceUri) == libjami::Account::MessageStates::SENT
               && getMsgStatus(bobData, msgId6, aliceUri) == libjami::Account::MessageStates::SENT;
    }));
    // SwarmMessage will not get any status because nobody got the message
    CPPUNIT_ASSERT(getMsgStatus(bobData, msgId5, aliceUri) == libjami::Account::MessageStates::UNKNOWN);
    CPPUNIT_ASSERT(getMsgStatus(bobData, msgId6, aliceUri) == libjami::Account::MessageStates::UNKNOWN);
}

void
ConversationFetchSentTest::testDisplayedOnLoad()
{
    std::cout << "\nRunning test: " << __func__ << std::endl;
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();

    // Create conversation between alice and bob
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return bobData.requestReceived; }));
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return !bobData.conversationId.empty(); }));

    std::this_thread::sleep_for(5s); // Wait for all join messages to be received

    // bob send 2 messages
    auto aliceMsgSize = aliceData.messages.size(), bobMsgSize = bobData.messages.size();
    libjami::sendMessage(bobId, bobData.conversationId, "1"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 1 && bobData.messages.size() == bobMsgSize + 1;
    }));
    auto msgId1 = aliceData.messages.rbegin()->id;
    auto getMsgStatus = [&](const auto& data, const auto& id, const auto& peer) {
        for (const auto& msg : data.messages) {
            if (msg.id == id && msg.status.find(peer) != msg.status.end()) {
                return static_cast<libjami::Account::MessageStates>(msg.status.at(peer));
            }
        }
        return libjami::Account::MessageStates::UNKNOWN;
    };
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId1, aliceUri) == libjami::Account::MessageStates::SENT;
    }));
    libjami::sendMessage(bobId, bobData.conversationId, "2"s, "");
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return aliceData.messages.size() == aliceMsgSize + 2 && bobData.messages.size() == bobMsgSize + 2;
    }));
    auto msgId2 = aliceData.messages.rbegin()->id;

    // Second message is set to displayed by alice
    aliceAccount->setMessageDisplayed("swarm:" + aliceData.conversationId, msgId2, 3);
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId1, aliceUri) == libjami::Account::MessageStates::DISPLAYED
               && getMsgStatus(bobData, msgId2, aliceUri) == libjami::Account::MessageStates::DISPLAYED;
    }));

    bobAccount->convModule()->loadConversations(); // Reset data
    bobData.messages.clear();
    // Load messages, messages should be displayed
    CPPUNIT_ASSERT(getMsgStatus(bobData, msgId1, aliceUri) != libjami::Account::MessageStates::DISPLAYED);
    libjami::loadConversation(bobId, bobData.conversationId, "", 0);
    CPPUNIT_ASSERT(waitFor(30s, [&]() {
        return getMsgStatus(bobData, msgId1, aliceUri) == libjami::Account::MessageStates::DISPLAYED
               && getMsgStatus(bobData, msgId2, aliceUri) == libjami::Account::MessageStates::DISPLAYED;
    }));
}

void
ConversationFetchSentTest::testCallHistoryQueuedDuringFetch()
{
    std::cout << "\nRunning test: " << __func__ << std::endl;
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();
    auto bobDevice = std::string(bobAccount->currentDeviceId());

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return bobData.requestReceived; }));
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return !aliceData.conversationId.empty() && !bobData.conversationId.empty(); }));

    std::this_thread::sleep_for(5s);
    aliceData.messages.clear();
    bobData.messages.clear();

    const auto conversationId = bobData.conversationId;
    auto firstCommitPromise = std::make_shared<std::promise<std::string>>();
    auto firstCommit = firstCommitPromise->get_future();
    bobAccount->convModule()->createCommit(conversationId,
                                           CommitMessage::outgoingCallEnd(aliceUri, 1000),
                                           false,
                                           {},
                                           [firstCommitPromise](bool ok, const std::string& commitId) {
                                               firstCommitPromise->set_value(ok ? commitId : std::string {});
                                           });
    CPPUNIT_ASSERT(firstCommit.wait_for(30s) == std::future_status::ready);
    auto firstCommitId = firstCommit.get();
    CPPUNIT_ASSERT(!firstCommitId.empty());

    auto pauseNextFetch = std::make_shared<std::atomic_bool>(true);
    auto fetchPausedPromise = std::make_shared<std::promise<void>>();
    auto fetchPaused = fetchPausedPromise->get_future();
    auto releaseFetchPromise = std::make_shared<std::promise<void>>();
    auto releaseFetch = releaseFetchPromise->get_future().share();
    auto fetchResumedPromise = std::make_shared<std::promise<void>>();
    auto fetchResumed = fetchResumedPromise->get_future();
    auto fetchReleased = std::make_shared<std::atomic_bool>(false);
    auto unblockFetch = [releaseFetchPromise, fetchReleased] {
        if (!fetchReleased->exchange(true))
            releaseFetchPromise->set_value();
    };
    aliceAccount->convModule()->onFetchCompleted(
        [conversationId,
         firstCommitId,
         pauseNextFetch,
         fetchPausedPromise,
         releaseFetch,
         fetchResumedPromise](const std::string& fetchedConversationId, const std::string& fetchedCommitId, bool) {
            if (fetchedConversationId != conversationId || fetchedCommitId != firstCommitId
                || !pauseNextFetch->exchange(false))
                return;
            fetchPausedPromise->set_value();
            releaseFetch.wait();
            fetchResumedPromise->set_value();
        });

    aliceAccount->convModule()->fetchNewCommits(bobUri, bobDevice, conversationId, firstCommitId);
    auto fetchIsPaused = fetchPaused.wait_for(30s) == std::future_status::ready;
    if (!fetchIsPaused)
        unblockFetch();
    CPPUNIT_ASSERT(fetchIsPaused);

    auto secondCommitPromise = std::make_shared<std::promise<std::string>>();
    auto secondCommit = secondCommitPromise->get_future();
    bobAccount->convModule()->createCommit(conversationId,
                                           CommitMessage::outgoingCallEnd(aliceUri, 43000),
                                           false,
                                           {},
                                           [secondCommitPromise](bool ok, const std::string& commitId) {
                                               secondCommitPromise->set_value(ok ? commitId : std::string {});
                                           });

    auto secondCommitReady = secondCommit.wait_for(30s) == std::future_status::ready;
    if (!secondCommitReady)
        unblockFetch();
    CPPUNIT_ASSERT(secondCommitReady);
    auto secondCommitId = secondCommit.get();
    if (secondCommitId.empty())
        unblockFetch();
    CPPUNIT_ASSERT(!secondCommitId.empty());
    auto secondCommitAlreadyFetched
        = aliceAccount->convModule()->getConversation(conversationId)->hasCommit(secondCommitId);
    if (secondCommitAlreadyFetched)
        unblockFetch();
    CPPUNIT_ASSERT(!secondCommitAlreadyFetched);

    aliceAccount->convModule()->fetchNewCommits(bobUri, bobDevice, conversationId, secondCommitId);
    unblockFetch();
    CPPUNIT_ASSERT(fetchResumed.wait_for(30s) == std::future_status::ready);
    aliceAccount->convModule()->onFetchCompleted({});

    CPPUNIT_ASSERT(waitFor(10s, [&]() {
        return std::count_if(aliceData.messages.begin(),
                             aliceData.messages.end(),
                             [&](const auto& message) { return message.id == secondCommitId; })
               == 1;
    }));

    const auto received = std::find_if(aliceData.messages.begin(), aliceData.messages.end(), [&](const auto& message) {
        return message.id == secondCommitId;
    });
    CPPUNIT_ASSERT(received != aliceData.messages.end());
    CPPUNIT_ASSERT_EQUAL(std::string(CommitType::CALL_HISTORY), received->type);
    CPPUNIT_ASSERT_EQUAL(std::string("43000"), received->body.at(CommitKey::DURATION));
    CPPUNIT_ASSERT(aliceAccount->convModule()->getConversation(conversationId)->hasCommit(secondCommitId));

    auto getMsgStatus = [&](const auto& data, const auto& id, const auto& peer) {
        for (const auto& msg : data.messages) {
            if (msg.id == id && msg.status.find(peer) != msg.status.end())
                return static_cast<libjami::Account::MessageStates>(msg.status.at(peer));
        }
        return libjami::Account::MessageStates::UNKNOWN;
    };
    CPPUNIT_ASSERT(waitFor(10s, [&]() {
        return getMsgStatus(bobData, secondCommitId, aliceUri) == libjami::Account::MessageStates::SENT;
    }));
}

void
ConversationFetchSentTest::testFailedFetchIsRetried()
{
    std::cout << "\nRunning test: " << __func__ << std::endl;
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();
    auto bobDevice = std::string(bobAccount->currentDeviceId());

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return bobData.requestReceived; }));
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return !aliceData.conversationId.empty() && !bobData.conversationId.empty(); }));
    std::this_thread::sleep_for(5s);

    // Bob writes a message without announcing it, so that the only fetch is the one below.
    const auto conversationId = bobData.conversationId;
    auto commitPromise = std::make_shared<std::promise<std::string>>();
    auto commit = commitPromise->get_future();
    bobAccount->convModule()->createCommit(conversationId,
                                           CommitMessage::outgoingCallEnd(aliceUri, 1000),
                                           false,
                                           {},
                                           [commitPromise](bool ok, const std::string& commitId) {
                                               commitPromise->set_value(ok ? commitId : std::string {});
                                           });
    CPPUNIT_ASSERT(commit.wait_for(30s) == std::future_status::ready);
    const auto commitId = commit.get();
    CPPUNIT_ASSERT(!commitId.empty());

    // Make Bob unable to serve the repository until the first fetch has failed.
    const auto repo = fileutils::get_data_dir() / bobId / "conversations" / conversationId;
    auto hidden = repo;
    hidden += ".hidden";
    std::filesystem::rename(repo, hidden);
    auto restored = std::make_shared<std::atomic_bool>(false);
    auto firstResultPromise = std::make_shared<std::promise<bool>>();
    auto firstResult = firstResultPromise->get_future();
    auto retriedPromise = std::make_shared<std::promise<void>>();
    auto retried = retriedPromise->get_future();
    auto succeeded = std::make_shared<std::atomic_bool>(false);
    aliceAccount->convModule()->onFetchCompleted(
        [=](const std::string& fetchedConversationId, const std::string& fetchedCommitId, bool ok) {
            if (fetchedConversationId != conversationId || fetchedCommitId != commitId)
                return;
            if (restored->exchange(true)) {
                if (ok && !succeeded->exchange(true))
                    retriedPromise->set_value();
                return;
            }
            std::filesystem::rename(hidden, repo);
            firstResultPromise->set_value(ok);
        });

    aliceAccount->convModule()->fetchNewCommits(bobUri, bobDevice, conversationId, commitId);
    const auto failed = firstResult.wait_for(30s) == std::future_status::ready;
    if (!failed && !restored->exchange(true))
        std::filesystem::rename(hidden, repo);
    CPPUNIT_ASSERT(failed);
    CPPUNIT_ASSERT(!firstResult.get());

    // Nothing else announces the commit: only a retry can bring it.
    CPPUNIT_ASSERT(waitFor(20s, [&]() {
        return std::any_of(aliceData.messages.begin(), aliceData.messages.end(), [&](const auto& message) {
            return message.id == commitId;
        });
    }));
    CPPUNIT_ASSERT(retried.wait_for(30s) == std::future_status::ready);
    aliceAccount->convModule()->onFetchCompleted({});
}

void
ConversationFetchSentTest::testSwarmLoadedPermissions()
{
    std::cout << "\nRunning test: " << __func__ << std::endl;
    connectSignals();

    auto convId = libjami::startConversation(aliceId);
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return aliceData.conversationId == convId; }));

    libjami::loadConversation(aliceId, convId, "", 0);
    CPPUNIT_ASSERT(waitFor(30s, [&]() { return !aliceData.permissions.empty(); }));

    // Alice created the group, so she is its admin
    const auto& permissions = aliceData.permissions;
    CPPUNIT_ASSERT(std::find(permissions.begin(), permissions.end(), "text") != permissions.end());
    CPPUNIT_ASSERT(std::find(permissions.begin(), permissions.end(), "updateProfile") != permissions.end());
    CPPUNIT_ASSERT(std::find(permissions.begin(), permissions.end(), "call") == permissions.end());
    CPPUNIT_ASSERT(permissions == libjami::getConversationPermissions(aliceId, convId));
    CPPUNIT_ASSERT(libjami::getConversationPermissions(aliceId, "unknown").empty());
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::ConversationFetchSentTest::name())

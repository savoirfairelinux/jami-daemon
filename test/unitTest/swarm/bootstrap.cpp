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
#include <msgpack.hpp>
#include <filesystem>
#include <future>

#include "../../test_runner.h"
#include "account_const.h"
#include "common.h"
#include "conversation_interface.h"
#include "fileutils.h"
#include "jami.h"
#include "jamidht/conversation.h"
#include "jamidht/jamiaccount.h"
#include "jamidht/swarm/swarm_channel_handler.h"
#include "manager.h"

using namespace std::string_literals;
using namespace std::literals::chrono_literals;
using namespace libjami::Account;

namespace jami {

struct ConvInfoTest
{
    std::string accountId;
    std::string convId;
    bool requestReceived = false;
    bool conversationReady = false;
    std::vector<std::map<std::string, std::string>> messages;
    Conversation::BootstrapStatus bootstrap {Conversation::BootstrapStatus::FAILED};
};

namespace test {

class BootstrapTest : public CppUnit::TestFixture
{
public:
    ~BootstrapTest() { libjami::fini(); }
    static std::string name() { return "Bootstrap"; }
    void setUp();
    void tearDown();

    ConvInfoTest aliceData;
    ConvInfoTest bobData;
    ConvInfoTest bob2Data;
    ConvInfoTest carlaData;

    std::mutex mtx;
    std::condition_variable cv;

private:
    void connectSignals();

    void testBootstrapOk();
    void testBootstrapFailed();
    void testBootstrapNeverNewDevice();
    void testBootstrapCompat();
    void testBootstrapAfterReactivation();
    void testSwarmMaintenancePushPolicy();
    void testKeepTrackingOnlyPeer();

    CPPUNIT_TEST_SUITE(BootstrapTest);
    CPPUNIT_TEST(testBootstrapOk);
    CPPUNIT_TEST(testBootstrapFailed);
    CPPUNIT_TEST(testBootstrapNeverNewDevice);
    CPPUNIT_TEST(testBootstrapCompat);
    CPPUNIT_TEST(testBootstrapAfterReactivation);
    CPPUNIT_TEST(testSwarmMaintenancePushPolicy);
    CPPUNIT_TEST(testKeepTrackingOnlyPeer);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(BootstrapTest, BootstrapTest::name());

void
BootstrapTest::setUp()
{
    aliceData = {};
    bobData = {};
    bob2Data = {};
    carlaData = {};

    // Init daemon
    libjami::init(libjami::InitFlag(libjami::LIBJAMI_FLAG_DEBUG | libjami::LIBJAMI_FLAG_CONSOLE_LOG));
    if (not Manager::instance().initialized)
        CPPUNIT_ASSERT(libjami::start("jami-sample.yml"));

    auto actors = load_actors("actors/alice-bob-carla.yml");
    aliceData.accountId = actors["alice"];
    bobData.accountId = actors["bob"];
    carlaData.accountId = actors["carla"];

    Manager::instance().sendRegister(carlaData.accountId, false);
    wait_for_announcement_of({aliceData.accountId, bobData.accountId});
    add_confirmed_contact(bobData.accountId, aliceData.accountId);
    connectSignals();
}

void
BootstrapTest::tearDown()
{
    libjami::unregisterSignalHandlers();
    auto bobArchive = std::filesystem::current_path().string() + "/bob.gz";
    std::remove(bobArchive.c_str());

    if (bob2Data.accountId.empty()) {
        wait_for_removal_of({aliceData.accountId, bobData.accountId, carlaData.accountId});
    } else {
        wait_for_removal_of({aliceData.accountId, bobData.accountId, carlaData.accountId, bob2Data.accountId});
    }
}

void
BootstrapTest::connectSignals()
{
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationReady>(
        [&](const std::string& accountId, const std::string& convId) {
            if (accountId == aliceData.accountId) {
                aliceData.convId = convId;
                aliceData.conversationReady = true;
            } else if (accountId == bobData.accountId) {
                bobData.convId = convId;
                bobData.conversationReady = true;
            } else if (accountId == bob2Data.accountId) {
                bob2Data.convId = convId;
                bob2Data.conversationReady = true;
            } else if (accountId == carlaData.accountId) {
                carlaData.convId = convId;
                carlaData.conversationReady = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationRequestReceived>(
        [&](const std::string& accountId,
            const std::string& /* conversationId */,
            std::map<std::string, std::string> /*metadatas*/) {
            if (accountId == aliceData.accountId) {
                aliceData.requestReceived = true;
            } else if (accountId == bobData.accountId) {
                bobData.requestReceived = true;
            } else if (accountId == bob2Data.accountId) {
                bob2Data.requestReceived = true;
            } else if (accountId == carlaData.accountId) {
                carlaData.requestReceived = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageReceived>(
        [&](const std::string& accountId, const std::string& /*conversationId*/, const libjami::SwarmMessage& message) {
            if (accountId == aliceData.accountId) {
                aliceData.messages.emplace_back(message.body);
            } else if (accountId == bobData.accountId) {
                bobData.messages.emplace_back(message.body);
            } else if (accountId == bob2Data.accountId) {
                bob2Data.messages.emplace_back(message.body);
            } else if (accountId == carlaData.accountId) {
                carlaData.messages.emplace_back(message.body);
            }
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);

    // Link callback for convModule()
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceData.accountId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobData.accountId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaData.accountId);

    aliceAccount->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        aliceData.bootstrap = status;
        cv.notify_one();
    });
    bobAccount->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        bobData.bootstrap = status;
        cv.notify_one();
    });
    carlaAccount->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        carlaData.bootstrap = status;
        cv.notify_one();
    });
}

void
BootstrapTest::testBootstrapOk()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceData.accountId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobData.accountId);
    auto bobUri = bobAccount->getUsername();

    aliceAccount->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        aliceData.bootstrap = status;
        cv.notify_one();
    });

    std::unique_lock lk {mtx};
    auto convId = libjami::startConversation(aliceData.accountId);

    libjami::addConversationMember(aliceData.accountId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobData.accountId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.conversationReady && aliceData.messages.size() == aliceMsgSize + 1
               && aliceData.bootstrap == Conversation::BootstrapStatus::SUCCESS
               && bobData.bootstrap == Conversation::BootstrapStatus::SUCCESS;
    }));
}

void
BootstrapTest::testBootstrapFailed()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceData.accountId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobData.accountId);
    auto bobUri = bobAccount->getUsername();

    aliceAccount->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        aliceData.bootstrap = status;
        cv.notify_one();
    });

    std::unique_lock lk {mtx};
    auto convId = libjami::startConversation(aliceData.accountId);

    libjami::addConversationMember(aliceData.accountId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobData.accountId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.conversationReady && aliceData.messages.size() == aliceMsgSize + 1
               && aliceData.bootstrap == Conversation::BootstrapStatus::SUCCESS
               && bobData.bootstrap == Conversation::BootstrapStatus::SUCCESS;
    }));

    // Now bob goes offline, it should disconnect alice
    Manager::instance().sendRegister(bobData.accountId, false);
    // Alice will try to maintain before failing (so will take 30secs to fail)
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return aliceData.bootstrap == Conversation::BootstrapStatus::FAILED; }));
}

void
BootstrapTest::testBootstrapNeverNewDevice()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceData.accountId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobData.accountId);
    auto bobUri = bobAccount->getUsername();

    aliceAccount->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        aliceData.bootstrap = status;
        cv.notify_one();
    });

    std::unique_lock lk {mtx};
    auto convId = libjami::startConversation(aliceData.accountId);

    libjami::addConversationMember(aliceData.accountId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobData.accountId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.conversationReady && aliceData.messages.size() == aliceMsgSize + 1
               && aliceData.bootstrap == Conversation::BootstrapStatus::SUCCESS
               && bobData.bootstrap == Conversation::BootstrapStatus::SUCCESS;
    }));

    // Alice offline
    Manager::instance().sendRegister(aliceData.accountId, false);
    // Bob will try to maintain before failing (so will take 30secs to fail)
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return bobData.bootstrap == Conversation::BootstrapStatus::FAILED; }));

    // Create bob2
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
    bob2Data.accountId = Manager::instance().addAccount(details);
    auto bob2Account = Manager::instance().getAccount<JamiAccount>(bob2Data.accountId);

    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    bool bob2Connected = false;
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::VolatileDetailsChanged>(
        [&](const std::string&, const std::map<std::string, std::string>&) {
            auto details = bob2Account->getVolatileAccountDetails();
            auto daemonStatus = details[libjami::Account::ConfProperties::Registration::STATUS];
            if (daemonStatus == "REGISTERED")
                bob2Connected = true;
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bob2Connected; }));
    bob2Account->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        bob2Data.bootstrap = status;
        cv.notify_one();
    });

    // Disconnect bob2, to create a valid conv betwen Alice and Bob1
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.bootstrap == Conversation::BootstrapStatus::SUCCESS
               && bob2Data.bootstrap == Conversation::BootstrapStatus::SUCCESS;
    }));

    // Bob offline
    Manager::instance().sendRegister(bobData.accountId, false);
    // Bob2 will try to maintain before failing (so will take 30secs to fail)
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return bob2Data.bootstrap == Conversation::BootstrapStatus::FAILED; }));

    // Alice bootstrap should go to fallback (because bob2 never wrote into the conversation) & Connected
    Manager::instance().sendRegister(aliceData.accountId, true);
    // Wait for announcement, ICE fallback + delay
    CPPUNIT_ASSERT(
        cv.wait_for(lk, 60s, [&]() { return aliceData.bootstrap == Conversation::BootstrapStatus::SUCCESS; }));
}

void
BootstrapTest::testBootstrapCompat()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceData.accountId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobData.accountId);
    auto bobUri = bobAccount->getUsername();

    dynamic_cast<SwarmChannelHandler*>(aliceAccount->channelHandlers()[Uri::Scheme::SWARM].get())->disableSwarmManager
        = true;

    std::unique_lock lk {mtx};
    auto convId = libjami::startConversation(aliceData.accountId);

    libjami::addConversationMember(aliceData.accountId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobData.accountId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.conversationReady && aliceData.messages.size() == aliceMsgSize + 1;
    }));

    auto bobMsgSize = bobData.messages.size();
    libjami::sendMessage(aliceData.accountId, convId, "hi"s, "");
    cv.wait_for(lk, 30s, [&]() {
        return bobData.messages.size() == bobMsgSize + 1 && bobData.bootstrap == Conversation::BootstrapStatus::FAILED;
    });
}

void
BootstrapTest::testBootstrapAfterReactivation()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceData.accountId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobData.accountId);
    auto bobUri = bobAccount->getUsername();

    aliceAccount->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        aliceData.bootstrap = status;
        cv.notify_one();
    });

    std::unique_lock lk {mtx};
    auto convId = libjami::startConversation(aliceData.accountId);

    libjami::addConversationMember(aliceData.accountId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobData.accountId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.conversationReady && aliceData.messages.size() == aliceMsgSize + 1
               && aliceData.bootstrap == Conversation::BootstrapStatus::SUCCESS;
    }));

    // Bob leaves, so Alice's swarm manager loses its only connected node. Hers is
    // never shut down -- she stays active throughout -- and it keeps Bob's device
    // as a known node.
    Manager::instance().sendRegister(bobData.accountId, false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return aliceData.bootstrap == Conversation::BootstrapStatus::FAILED; }));

    Manager::instance().sendRegister(bobData.accountId, true);

    // Alice leaves the foreground and comes back, the way a mobile client does.
    // setAccountActive() leaves established connections alone by default, so her
    // swarm manager is neither shut down nor connected, and Bob's device is not
    // new to it. setKnownNodes() would find nothing to do, and the conversation
    // would stay silent until the process is restarted.
    aliceData.bootstrap = Conversation::BootstrapStatus::FAILED;
    lk.unlock();
    // Both calls are synchronous: doUnregister() joins the DHT before returning,
    // and doRegister() is driven by the reactivation itself.
    Manager::instance().setAccountActive(aliceData.accountId, false, false);
    Manager::instance().setAccountActive(aliceData.accountId, true, false);
    lk.lock();

    CPPUNIT_ASSERT(
        cv.wait_for(lk, 60s, [&]() { return aliceData.bootstrap == Conversation::BootstrapStatus::SUCCESS; }));
}

static void
checkPushPriority(JamiAccount& alice, JamiAccount& bob, const std::string& type, unsigned expected)
{
    // Use the accounts' policy on a private DHT. The priority is on the
    // encrypted envelope stored by the bootstrap node, not the plaintext.
    dht::DhtRunner bootstrap;
    bootstrap.run(0);
    auto localConfig = [&](JamiAccount& account) {
        const auto source = account.connectionManager().getConfig();
        auto config = std::make_shared<dhtnet::ConnectionManager::Config>();
        config->id = source->id;
        config->certStore = source->certStore;
        config->factory = source->factory;
        config->ioContext = source->ioContext;
        config->cachePath = source->cachePath / "push-test";
        config->maintenanceConnectionTypes = source->maintenanceConnectionTypes;
        config->upnpEnabled = false;
        config->dht = std::make_shared<dht::DhtRunner>();
        config->dht->run(0, config->id);
        config->dht->bootstrap("127.0.0.1", std::to_string(bootstrap.getBoundPort(AF_INET)));
        return config;
    };

    dhtnet::ConnectionManager sender(localConfig(alice));
    dhtnet::ConnectionManager receiver(localConfig(bob));
    receiver.onICERequest([](const auto&) { return true; });
    receiver.onChannelRequest([](const auto&, const auto&) { return true; });
    receiver.dhtStarted();
    sender.dhtStarted();

    auto connected = std::make_shared<std::promise<bool>>();
    auto result = connected->get_future();
    sender.connectDevice(bob.identity().second,
                         "swarm://priority",
                         [connected](const auto& socket, const auto&) { connected->set_value(socket != nullptr); },
                         {.connType = type});
    CPPUNIT_ASSERT(result.wait_for(20s) == std::future_status::ready);
    CPPUNIT_ASSERT(result.get());

    const auto values = bootstrap.exportValues();
    auto checkEnvelope = [&](const JamiAccount& peer, const std::string& pushType) {
        const auto key = dht::InfoHash::get("peer:" + std::string(peer.currentDeviceId()));
        std::vector<dht::Value> envelopes;
        for (const auto& [hash, data] : values) {
            if (hash != key)
                continue;
            auto packed = msgpack::unpack(reinterpret_cast<const char*>(data.data()), data.size());
            for (const auto& record : packed.get().as<std::vector<std::vector<msgpack::object>>>())
                envelopes.emplace_back(record.at(1));
        }
        CPPUNIT_ASSERT_EQUAL(size_t(1), envelopes.size());
        CPPUNIT_ASSERT_EQUAL_MESSAGE(type, expected, envelopes.front().priority);
        CPPUNIT_ASSERT_EQUAL(pushType, envelopes.front().pushType);
    };
    checkEnvelope(bob, type);
    checkEnvelope(alice, "");
}

void
BootstrapTest::testSwarmMaintenancePushPolicy()
{
    auto account = Manager::instance().getAccount<JamiAccount>(aliceData.accountId);
    const auto config = account->connectionManager().getConfig();
    CPPUNIT_ASSERT(config->isMaintenanceConnection("swarm-maintenance"));
    for (const auto* type : {"",
                             "audioCall",
                             "videoCall",
                             "application/invite",
                             "application/invite+json",
                             "application/im-gitmessage-id",
                             "application/im-gitmessage-id/conversation",
                             "sync",
                             "swarm-maintenance/unknown"}) {
        CPPUNIT_ASSERT_MESSAGE(type, !config->isMaintenanceConnection(type));
    }

    auto bob = Manager::instance().getAccount<JamiAccount>(bobData.accountId);
    bob->certStore().pinCertificate(account->identity().second);
    account->certStore().pinCertificate(bob->identity().second);
    checkPushPriority(*account, *bob, "swarm-maintenance", 1);
    checkPushPriority(*account, *bob, "application/im-gitmessage-id/conversation", 0);
    checkPushPriority(*account, *bob, "", 0);
}

void
BootstrapTest::testKeepTrackingOnlyPeer()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceData.accountId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobData.accountId);
    auto bobUri = bobAccount->getUsername();

    unsigned aliceFailures = 0;
    aliceAccount->convModule()->onBootstrapStatus([&](std::string /*convId*/, Conversation::BootstrapStatus status) {
        aliceData.bootstrap = status;
        if (status == Conversation::BootstrapStatus::FAILED)
            ++aliceFailures;
        cv.notify_one();
    });

    std::unique_lock lk {mtx};
    auto convId = libjami::startConversation(aliceData.accountId);

    libjami::addConversationMember(aliceData.accountId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobData.accountId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.conversationReady && aliceData.messages.size() == aliceMsgSize + 1
               && aliceData.bootstrap == Conversation::BootstrapStatus::SUCCESS;
    }));

    // Bob leaves. Alice's attempt to reach him fails, which starts tracking
    // his presence. His announcement outlives him on the DHT, so presence
    // reports his device right away, a device the swarm manager already
    // knows: that must still be retried, hence a second failure.
    Manager::instance().sendRegister(bobData.accountId, false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return aliceFailures >= 1; }));
    CPPUNIT_ASSERT(cv.wait_for(lk, 90s, [&]() { return aliceFailures >= 2; }));

    // Every device Alice knows of Bob failed, but he is the only other member:
    // rotating away from him would leave nobody to watch.
    auto conv = aliceAccount->convModule()->getConversation(convId);
    CPPUNIT_ASSERT(conv);
    auto tracked = conv->getTrackedMembers();
    CPPUNIT_ASSERT(std::any_of(tracked.begin(), tracked.end(), [&](const auto& m) { return m.at("uri") == bobUri; }));

    Manager::instance().sendRegister(bobData.accountId, true);
    CPPUNIT_ASSERT(
        cv.wait_for(lk, 60s, [&]() { return aliceData.bootstrap == Conversation::BootstrapStatus::SUCCESS; }));
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::BootstrapTest::name())

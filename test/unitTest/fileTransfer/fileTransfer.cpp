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

#include "fileutils.h"
#include "manager.h"

#include "jamidht/jamiaccount.h"
#include "jamidht/conversation_module.h"
#include "jamidht/conversationrepository.h"
#include "jamidht/commit_message.h"
#include "../../test_runner.h"
#include "jami.h"
#include "data_transfer.h"
#include "jami/datatransfer_interface.h"
#include "account_const.h"
#include "common.h"

#include <dhtnet/connectionmanager.h>

#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <condition_variable>
#include <array>
#include <barrier>
#include <future>
#include <string>
#include <filesystem>
#include <random>

using namespace std::literals::chrono_literals;
using namespace libjami::Account;
using namespace std::literals::chrono_literals;

namespace jami {
namespace test {

struct UserData
{
    std::string conversationId;
    bool removed {false};
    bool requestReceived {false};
    bool registered {false};
    bool stopped {false};
    bool deviceAnnounced {false};
    int code {0};
    std::vector<libjami::SwarmMessage> messages;
    std::vector<libjami::SwarmMessage> messagesUpdated;
};

class FileTransferTest : public CppUnit::TestFixture
{
public:
    FileTransferTest()
    {
        // Init daemon
        libjami::init(libjami::InitFlag(libjami::LIBJAMI_FLAG_DEBUG | libjami::LIBJAMI_FLAG_CONSOLE_LOG));
        if (not Manager::instance().initialized)
            CPPUNIT_ASSERT(libjami::start("jami-sample.yml"));
    }
    ~FileTransferTest() { libjami::fini(); }
    static std::string name() { return "Call"; }
    bool compare(const std::string& fileA, const std::string& fileB) const;
    void setUp();
    void tearDown();

    std::string aliceId;
    UserData aliceData;
    std::string bobId;
    UserData bobData;
    std::string carlaId;
    UserData carlaData;

    std::filesystem::path sendPath {std::filesystem::current_path() / "SEND"};
    std::filesystem::path recvPath {std::filesystem::current_path() / "RECV"};
    std::filesystem::path recv2Path {std::filesystem::current_path() / "RECV2"};

    std::mutex mtx;
    std::unique_lock<std::mutex> lk {mtx};
    std::condition_variable cv;

    void connectSignals(const std::string& expectedConversationId = {});

private:
    void testOutgoingTransferFailureLifecycle();
    void testConversationFileTransfer();
    void testFileTransferInConversation();
    void testVcfFileTransferInConversation();
    void testBadSha3sumOut();
    void testBadSha3sumIn();
    void testAskToMultipleParticipants();
    void testCancelInTransfer();
    void testResumeTransferAfterInterruption();
    void testDontDownloadExistingFile();
    void testConcurrentWaitingRequests();
    void testIndependentWaitingRequests();
    void testRecoverCompletedWaitingRequest();
    void testTransferInfo();
    void testTransferInfoUnavailableConversation();
    void testTransferInfoInvalidPathDoesNotAbort();
    void testRemoveHardLink();
    void testTooLarge();
    void testDeleteFile();
    void testForgedTransferIdIsRefused();

    CPPUNIT_TEST_SUITE(FileTransferTest);
    CPPUNIT_TEST(testOutgoingTransferFailureLifecycle);
    CPPUNIT_TEST(testConversationFileTransfer);
    CPPUNIT_TEST(testFileTransferInConversation);
    CPPUNIT_TEST(testVcfFileTransferInConversation);
    CPPUNIT_TEST(testBadSha3sumOut);
    CPPUNIT_TEST(testBadSha3sumIn);
    CPPUNIT_TEST(testAskToMultipleParticipants);
    CPPUNIT_TEST(testCancelInTransfer);
    CPPUNIT_TEST(testResumeTransferAfterInterruption);
    CPPUNIT_TEST(testDontDownloadExistingFile);
    CPPUNIT_TEST(testConcurrentWaitingRequests);
    CPPUNIT_TEST(testIndependentWaitingRequests);
    CPPUNIT_TEST(testRecoverCompletedWaitingRequest);
    CPPUNIT_TEST(testTransferInfo);
    CPPUNIT_TEST(testTransferInfoUnavailableConversation);
    CPPUNIT_TEST(testTransferInfoInvalidPathDoesNotAbort);
    CPPUNIT_TEST(testRemoveHardLink);
    CPPUNIT_TEST(testTooLarge);
    CPPUNIT_TEST(testDeleteFile);
    CPPUNIT_TEST(testForgedTransferIdIsRefused);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(FileTransferTest, FileTransferTest::name());

bool
FileTransferTest::compare(const std::string& fileA, const std::string& fileB) const
{
    std::ifstream f1(fileA, std::ifstream::binary | std::ifstream::ate);
    std::ifstream f2(fileB, std::ifstream::binary | std::ifstream::ate);

    if (f1.fail() || f2.fail() || f1.tellg() != f2.tellg()) {
        return false;
    }

    f1.seekg(0, std::ifstream::beg);
    f2.seekg(0, std::ifstream::beg);
    return std::equal(std::istreambuf_iterator<char>(f1.rdbuf()),
                      std::istreambuf_iterator<char>(),
                      std::istreambuf_iterator<char>(f2.rdbuf()));
}

void
FileTransferTest::setUp()
{
    auto actors = load_actors_and_wait_for_announcement("actors/alice-bob-carla.yml");
    aliceId = actors["alice"];
    bobId = actors["bob"];
    carlaId = actors["carla"];
    aliceData = {};
    bobData = {};
    carlaData = {};

    add_confirmed_contact(bobId, aliceId);
    add_confirmed_contact(carlaId, aliceId);
}

void
FileTransferTest::tearDown()
{
    for (auto path : {sendPath, recvPath, recv2Path}) {
        std::filesystem::remove(path);
        path += ".tmp";
        std::filesystem::remove(path);
    }
    for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::current_path())) {
        auto name = entry.path().filename().string();
        if (name.starts_with(".jami-") && name.ends_with(".tmp"))
            std::filesystem::remove(entry.path());
    }
    wait_for_removal_of({aliceId, bobId, carlaId});
}

void
FileTransferTest::connectSignals(const std::string& expectedConversationId)
{
    if (!expectedConversationId.empty())
        aliceData.conversationId = expectedConversationId;
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationReady>(
        [&, expectedConversationId](const std::string& accountId, const std::string& conversationId) {
            if (!expectedConversationId.empty() && conversationId != expectedConversationId)
                return;
            if (accountId == aliceId) {
                aliceData.conversationId = conversationId;
            } else if (accountId == bobId) {
                bobData.conversationId = conversationId;
            } else if (accountId == carlaId) {
                carlaData.conversationId = conversationId;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationRequestReceived>(
        [&, expectedConversationId](const std::string& accountId,
                                    const std::string& conversationId,
                                    std::map<std::string, std::string> /*metadatas*/) {
            if (!expectedConversationId.empty() && conversationId != expectedConversationId)
                return;
            if (accountId == aliceId) {
                aliceData.requestReceived = true;
            } else if (accountId == bobId) {
                bobData.requestReceived = true;
            } else if (accountId == carlaId) {
                carlaData.requestReceived = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageReceived>(
        [&, expectedConversationId](const std::string& accountId,
                                    const std::string& conversationId,
                                    libjami::SwarmMessage message) {
            if (!expectedConversationId.empty() && conversationId != expectedConversationId)
                return;
            std::unique_lock<std::mutex> lk {mtx};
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
        [&, expectedConversationId](const std::string& accountId,
                                    const std::string& conversationId,
                                    libjami::SwarmMessage message) {
            if (!expectedConversationId.empty() && conversationId != expectedConversationId)
                return;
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
        [&, expectedConversationId](const std::string& accountId, const std::string& conversationId) {
            if (!expectedConversationId.empty() && conversationId != expectedConversationId)
                return;
            if (accountId == aliceId)
                aliceData.removed = true;
            else if (accountId == bobId)
                bobData.removed = true;
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::DataTransferSignal::DataTransferEvent>(
        [&, expectedConversationId](const std::string& accountId,
                                    const std::string& conversationId,
                                    const std::string&,
                                    const std::string& /*fileId*/,
                                    int code) {
            if (conversationId.empty() || (!expectedConversationId.empty() && conversationId != expectedConversationId))
                return;
            if (accountId == aliceId)
                aliceData.code = code;
            else if (accountId == bobId)
                bobData.code = code;
            else if (accountId == carlaId)
                carlaData.code = code;
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);
}

void
FileTransferTest::testOutgoingTransferFailureLifecycle()
{
    std::vector<std::pair<std::string, int>> events;
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> handlers;
    handlers.insert(libjami::exportable_callback<libjami::DataTransferSignal::OutgoingFileTransferEvent>(
        [&](const std::string&, const std::string&, const std::string&, const std::string& transferId, int code) {
            std::lock_guard guard(mtx);
            events.emplace_back(transferId, code);
            cv.notify_all();
        }));
    libjami::registerSignalHandlers(handlers);
    // Unregister before events goes away, even when an assertion throws.
    struct HandlersGuard
    {
        ~HandlersGuard() { libjami::unregisterSignalHandlers(); }
    } handlersGuard;
    libjami::DataTransferInfo info;
    info.accountId = aliceId;
    info.conversationId = std::string(40, 'a');
    std::ofstream(sendPath) << "data";
    info.path = sendPath.string();
    const auto file = std::string(40, 'b') + "_42.txt";
    {
        // Two failed uploads of the same file still end, exactly once each,
        // and each reports under its own transfer id.
        OutgoingFile first(nullptr, file, std::string(40, 'b'), "1", info);
        OutgoingFile second(nullptr, file, std::string(40, 'b'), "2", info);
        int completions = 0;
        first.onFinished([&](uint32_t) { ++completions; });
        second.onFinished([&](uint32_t) { ++completions; });
        first.process();
        second.process();
        CPPUNIT_ASSERT_EQUAL(2, completions);
    }
    CPPUNIT_ASSERT(cv.wait_for(lk, 5s, [&] { return events.size() >= 4; }));
    CPPUNIT_ASSERT(!cv.wait_for(lk, 500ms, [&] { return events.size() > 4; }));
    for (const auto& id : {"1", "2"}) {
        std::vector<int> codes;
        for (const auto& [transferId, code] : events)
            if (transferId == id)
                codes.emplace_back(code);
        CPPUNIT_ASSERT_EQUAL(size_t(2), codes.size());
        CPPUNIT_ASSERT_EQUAL(int(libjami::DataTransferEventCode::ongoing), codes[0]);
        CPPUNIT_ASSERT_EQUAL(int(libjami::DataTransferEventCode::closed_by_peer), codes[1]);
    }
}

void
FileTransferTest::testConversationFileTransfer()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);

    // Enable carla
    Manager::instance().sendRegister(carlaId, true);
    wait_for_announcement_of(carlaId);

    connectSignals();

    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return bobData.requestReceived && carlaData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    aliceMsgSize = aliceData.messages.size();
    auto bobMsgSize = bobData.messages.size();
    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceMsgSize + 1 == aliceData.messages.size() && bobMsgSize + 1 == bobData.messages.size();
    }));

    // Send file
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'A');
    sendFile.close();

    bobMsgSize = bobData.messages.size();
    auto carlaMsgSize = carlaData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");

    CPPUNIT_ASSERT(cv.wait_for(lk, 45s, [&]() {
        return bobData.messages.size() == bobMsgSize + 1 && carlaData.messages.size() == carlaMsgSize + 1;
    }));
    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];

    libjami::downloadFile(bobId, convId, id, fileId, recvPath);
    libjami::downloadFile(carlaId, convId, id, fileId, recv2Path);

    CPPUNIT_ASSERT(cv.wait_for(lk, 45s, [&]() {
        return carlaData.code == static_cast<int>(libjami::DataTransferEventCode::finished)
               && bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
}

void
FileTransferTest::testFileTransferInConversation()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    connectSignals();

    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Create file to send
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'A');
    sendFile.close();

    auto bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));

    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];
    libjami::downloadFile(bobId, convId, id, fileId, recvPath);

    CPPUNIT_ASSERT(cv.wait_for(lk, 45s, [&]() {
        return aliceData.code == static_cast<int>(libjami::DataTransferEventCode::finished)
               && bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
}

void
FileTransferTest::testVcfFileTransferInConversation()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);
    connectSignals(convId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Create file to send
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'A');
    sendFile.close();

    auto bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));

    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];
    libjami::downloadFile(bobId, convId, id, fileId, recvPath);

    CPPUNIT_ASSERT(cv.wait_for(lk, 45s, [&]() {
        return aliceData.code == static_cast<int>(libjami::DataTransferEventCode::finished)
               && bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
}

void
FileTransferTest::testBadSha3sumOut()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    connectSignals();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Create file to send
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'A');
    sendFile.close();

    auto bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));

    // modifiy file
    sendFile = std::ofstream(sendPath, std::ios::trunc);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'B');
    sendFile.close();

    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];
    libjami::downloadFile(bobId, convId, id, fileId, recvPath);

    CPPUNIT_ASSERT(!cv.wait_for(lk, 45s, [&]() {
        return aliceData.code == static_cast<int>(libjami::DataTransferEventCode::finished)
               || bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
}

void
FileTransferTest::testBadSha3sumIn()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    connectSignals();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Create file to send
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'A');
    sendFile.close();

    aliceAccount->noSha3sumVerification(true);
    auto bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));

    // modifiy file
    sendFile = std::ofstream(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    // Avoid ASAN error on big alloc   sendFile << std::string("B", 64000);
    sendFile << std::string(64000, 'B');
    sendFile.close();

    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];
    libjami::downloadFile(bobId, convId, id, fileId, recvPath);

    // The file transfer will be sent but refused by bob
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(!cv.wait_for(lk, 30s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
}

void
FileTransferTest::testAskToMultipleParticipants()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();
    auto carlaUri = carlaAccount->getUsername();
    connectSignals();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return bobData.requestReceived && carlaData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    aliceMsgSize = aliceData.messages.size();
    auto bobMsgSize = bobData.messages.size();
    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceMsgSize + 1 == aliceData.messages.size() && bobMsgSize + 1 == bobData.messages.size();
    }));

    // Create file to send
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'A');
    sendFile.close();

    bobMsgSize = bobData.messages.size();
    auto carlaMsgSize = carlaData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");

    CPPUNIT_ASSERT(cv.wait_for(lk, 45s, [&]() {
        return bobData.messages.size() == bobMsgSize + 1 && carlaData.messages.size() == carlaMsgSize + 1;
    }));
    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];

    libjami::downloadFile(carlaId, convId, id, fileId, recv2Path);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return carlaData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(dhtnet::fileutils::isFile(recv2Path));

    libjami::downloadFile(bobId, convId, id, fileId, recvPath);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(dhtnet::fileutils::isFile(recvPath));
}

void
FileTransferTest::testCancelInTransfer()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);
    connectSignals(convId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Create file to send
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(640000, 'A');
    sendFile.close();

    auto bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));
    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];

    libjami::downloadFile(bobId, convId, id, fileId, recvPath);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::ongoing);
    }));
    auto transferManager = bobAccount->dataTransfer(convId);
    auto partialPath = transferManager->temporaryPath(fileId, recvPath);

    libjami::cancelDataTransfer(bobId, convId, fileId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::closed_by_peer);
    }));
    CPPUNIT_ASSERT(!dhtnet::fileutils::isFile(recvPath));
    CPPUNIT_ASSERT(std::filesystem::symlink_status(partialPath).type() == std::filesystem::file_type::not_found);
    CPPUNIT_ASSERT(!bobAccount->dataTransfer(convId)->isWaiting(fileId));
}

void
FileTransferTest::testResumeTransferAfterInterruption()
{
    // Create conversation
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    connectSignals();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Create file to send
    constexpr int64_t totalSize = 12800000;
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(totalSize, 'A');
    sendFile.close();

    // Send file info
    auto bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));
    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];

    libjami::downloadFile(bobId, convId, id, fileId, recvPath);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::ongoing);
    }));
    auto bobTransferManager = bobAccount->dataTransfer(convId);
    auto bobTransferPath = bobTransferManager->path(fileId);
    auto partialPath = bobTransferManager->temporaryPath(fileId, recvPath);
    CPPUNIT_ASSERT(std::filesystem::symlink_status(bobTransferPath).type() == std::filesystem::file_type::not_found);

    Manager::instance().sendRegister(aliceId, false);

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::closed_by_host);
    }));

    std::error_code ec;
    auto receivedSize = std::filesystem::file_size(partialPath, ec);
    CPPUNIT_ASSERT(!ec);
    CPPUNIT_ASSERT(receivedSize < totalSize);
    CPPUNIT_ASSERT(0 < receivedSize);
    CPPUNIT_ASSERT(bobAccount->dataTransfer(convId)->isWaiting(fileId));
    CPPUNIT_ASSERT(std::filesystem::symlink_status(bobTransferPath).type() == std::filesystem::file_type::not_found);

    Manager::instance().sendRegister(aliceId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(!bobAccount->dataTransfer(convId)->isWaiting(fileId));
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(bobTransferPath));
}

void
FileTransferTest::testDontDownloadExistingFile()
{
    const std::string commit = "0123456789abcdef0123456789abcdef01234567";
    CPPUNIT_ASSERT_EQUAL(commit + "_1", getFileId(commit, "1", "name.ext/path"));
    CPPUNIT_ASSERT_EQUAL(commit + "_1", getFileId(commit, "1", "name.ext\\path"));

    // Create conversation
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    connectSignals();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Create file to send
    constexpr int64_t totalSize = 128000;
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(totalSize, 'A');
    sendFile.close();

    std::filesystem::copy(sendPath, recvPath);

    // Send file info
    auto bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));
    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];

    // Older daemons fell back to a symlink when Android denied the hard link.
    auto aliceTransferPath = aliceAccount->dataTransfer(convId)->path(fileId);
    CPPUNIT_ASSERT(fileutils::createFileLink(aliceTransferPath, sendPath));
    CPPUNIT_ASSERT(std::filesystem::is_symlink(aliceTransferPath));
    auto originalTarget = std::filesystem::read_symlink(aliceTransferPath);

    CPPUNIT_ASSERT(!libjami::downloadFile(aliceId, convId, id, "unrelated-file-id", recv2Path));
    CPPUNIT_ASSERT(!libjami::downloadFile(aliceId, convId, id, fileId, "relative-destination"));
    // The indexed file is exported to the requested destination without any transfer.
    aliceData.code = 0;
    libjami::downloadFile(aliceId, convId, id, fileId, recv2Path);
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() {
        return aliceData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(!aliceAccount->dataTransfer(convId)->isWaiting(fileId));
    CPPUNIT_ASSERT(std::filesystem::is_symlink(aliceTransferPath));
    CPPUNIT_ASSERT(std::filesystem::read_symlink(aliceTransferPath) == originalTarget);
    CPPUNIT_ASSERT(compare(aliceTransferPath, sendPath));
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(recv2Path));
    CPPUNIT_ASSERT(compare(recv2Path, sendPath));
    std::filesystem::remove(recv2Path);

    auto bobTransferManager = bobAccount->dataTransfer(convId);
    auto bobTransferPath = bobTransferManager->path(fileId);
    CPPUNIT_ASSERT(!std::filesystem::exists(bobTransferPath));
    bobData.code = 0;
    libjami::downloadFile(bobId, convId, id, fileId, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(compare(bobTransferPath, sendPath));
    std::filesystem::remove(bobTransferPath);

    // A destination already holding the file is indexed without any transfer.
    bobData.code = 0;
    libjami::downloadFile(bobId, convId, id, fileId, recvPath);
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(!bobTransferManager->isWaiting(fileId));
    CPPUNIT_ASSERT(std::filesystem::is_symlink(bobTransferPath));
    CPPUNIT_ASSERT(std::filesystem::read_symlink(bobTransferPath) == recvPath);
    std::filesystem::remove(bobTransferPath);

    constexpr auto existingContent = "Do not replace";
    auto partialPath = bobTransferManager->temporaryPath(fileId, recv2Path);
    CPPUNIT_ASSERT(bobTransferManager->waitForTransfer(fileId,
                                                       id,
                                                       bobData.messages.rbegin()->body[CommitKey::SHA3SUM],
                                                       recv2Path,
                                                       totalSize)
                   == TransferManager::WaitResult::waiting);
    std::ofstream partialFile(partialPath);
    CPPUNIT_ASSERT(partialFile.is_open());
    partialFile << existingContent;
    partialFile.close();
    CPPUNIT_ASSERT(bobTransferManager->waitForTransfer(fileId,
                                                       id,
                                                       bobData.messages.rbegin()->body[CommitKey::SHA3SUM],
                                                       recvPath,
                                                       totalSize)
                   == TransferManager::WaitResult::conflict);
    CPPUNIT_ASSERT(bobTransferManager->isWaiting(fileId));
    CPPUNIT_ASSERT(fileutils::loadTextFile(partialPath) == existingContent);
    CPPUNIT_ASSERT(libjami::cancelDataTransfer(bobId, convId, fileId) == libjami::DataTransferError::success);
    CPPUNIT_ASSERT(!bobTransferManager->isWaiting(fileId));
    CPPUNIT_ASSERT(std::filesystem::symlink_status(partialPath).type() == std::filesystem::file_type::not_found);

    std::ofstream existingFile(recv2Path);
    CPPUNIT_ASSERT(existingFile.is_open());
    existingFile << existingContent;
    existingFile.close();

    bobData.code = 0;
    libjami::downloadFile(bobId, convId, id, fileId, recv2Path);
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::invalid_pathname);
    }));
    CPPUNIT_ASSERT(!bobAccount->dataTransfer(convId)->isWaiting(fileId));
    CPPUNIT_ASSERT(fileutils::loadTextFile(recv2Path) == existingContent);
    std::filesystem::remove(recv2Path);

    // A partial file without a waiting request (e.g. after a crash) is resumed, not refused.
    std::filesystem::remove(recvPath);
    auto orphanPartialPath = bobTransferManager->temporaryPath(fileId, recvPath);
    std::ofstream orphanPartial(orphanPartialPath);
    CPPUNIT_ASSERT(orphanPartial.is_open());
    orphanPartial << std::string(1000, 'A');
    orphanPartial.close();
    bobData.code = 0;
    libjami::downloadFile(bobId, convId, id, fileId, recvPath);
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(!bobAccount->dataTransfer(convId)->isWaiting(fileId));
    CPPUNIT_ASSERT(std::filesystem::symlink_status(orphanPartialPath).type() == std::filesystem::file_type::not_found);
    CPPUNIT_ASSERT(std::filesystem::is_symlink(bobTransferPath));
    CPPUNIT_ASSERT(compare(bobTransferPath, recvPath));
    CPPUNIT_ASSERT(compare(recvPath, sendPath));

    std::filesystem::remove(bobTransferPath);
    std::ofstream canonicalFile(bobTransferPath);
    CPPUNIT_ASSERT(canonicalFile.is_open());
    canonicalFile << existingContent;
    canonicalFile.close();

    bobData.code = 0;
    libjami::downloadFile(bobId, convId, id, fileId, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::invalid_pathname);
    }));
    CPPUNIT_ASSERT(!bobAccount->dataTransfer(convId)->isWaiting(fileId));
    CPPUNIT_ASSERT(fileutils::loadTextFile(bobTransferPath) == existingContent);
    CPPUNIT_ASSERT(std::filesystem::file_size(recvPath) == totalSize);
}

void
FileTransferTest::testConcurrentWaitingRequests()
{
    const std::string interactionId = "0123456789abcdef0123456789abcdef01234567";
    const auto fileId = getFileId(interactionId, "1", "");
    std::mt19937_64 random;
    TransferManager transferManager(aliceId, {}, "concurrent-waiting", random);

    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        constexpr std::size_t requestCount = 8;
        std::barrier start(requestCount);
        std::array<std::future<TransferManager::WaitResult>, requestCount> requests;
        for (std::size_t index = 0; index < requestCount; ++index) {
            requests[index] = std::async(std::launch::async, [&, index] {
                start.arrive_and_wait();
                return transferManager.waitForTransfer(fileId,
                                                       interactionId,
                                                       "sha3sum",
                                                       recvPath.string() + std::to_string(index),
                                                       128000);
            });
        }
        std::size_t accepted = 0;
        std::string acceptedPath;
        for (std::size_t index = 0; index < requestCount; ++index) {
            const auto result = requests[index].get();
            if (result == TransferManager::WaitResult::waiting) {
                ++accepted;
                acceptedPath = recvPath.string() + std::to_string(index);
            } else {
                CPPUNIT_ASSERT(result == TransferManager::WaitResult::conflict);
            }
        }
        CPPUNIT_ASSERT_EQUAL(std::size_t(1), accepted);
        const auto waiting = transferManager.waitingRequests();
        CPPUNIT_ASSERT_EQUAL(std::size_t(1), waiting.size());
        CPPUNIT_ASSERT_EQUAL(acceptedPath, waiting.front().path);
        CPPUNIT_ASSERT(transferManager.cancel(fileId));
    }
}

void
FileTransferTest::testIndependentWaitingRequests()
{
    const std::string interactionId = "0123456789abcdef0123456789abcdef01234567";
    const auto blockedFileId = getFileId(interactionId, "1", "");
    const auto independentFileId = getFileId(interactionId, "2", "");
    std::mt19937_64 random;
    TransferManager transferManager(aliceId, {}, "independent-waiting", random);
    std::future<TransferManager::WaitResult> blockedRequest;
    std::future<TransferManager::WaitResult> independentRequest;
    std::unique_lock fileLock(dhtnet::fileutils::getFileLock(transferManager.path(blockedFileId)));

    blockedRequest = std::async(std::launch::async, [&] {
        return transferManager.waitForTransfer(blockedFileId, interactionId, "sha3sum", recvPath, 128000);
    });
    const auto blockedStatus = blockedRequest.wait_for(100ms);
    independentRequest = std::async(std::launch::async, [&] {
        return transferManager.waitForTransfer(independentFileId, interactionId, "sha3sum", recv2Path, 128000);
    });
    const auto independentStatus = independentRequest.wait_for(5s);
    fileLock.unlock();
    const auto blockedResult = blockedRequest.get();
    const auto independentResult = independentRequest.get();

    CPPUNIT_ASSERT(blockedStatus == std::future_status::timeout);
    CPPUNIT_ASSERT(independentStatus == std::future_status::ready);
    CPPUNIT_ASSERT(blockedResult == TransferManager::WaitResult::waiting);
    CPPUNIT_ASSERT(independentResult == TransferManager::WaitResult::waiting);
    CPPUNIT_ASSERT(transferManager.cancel(blockedFileId));
    CPPUNIT_ASSERT(transferManager.cancel(independentFileId));
}

void
FileTransferTest::testRecoverCompletedWaitingRequest()
{
    const std::string interactionId = "0123456789abcdef0123456789abcdef01234567";
    const auto fileId = getFileId(interactionId, "1", "");
    const std::string content(128000, 'A');
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << content;
    sendFile.close();
    const auto sha3sum = fileutils::sha3File(sendPath);
    std::mt19937_64 random;

    for (const auto& requestedPath : {recvPath.string(), std::string()}) {
        std::filesystem::path destination;
        std::filesystem::path canonicalPath;
        {
            TransferManager transferManager(aliceId, {}, "completed-waiting", random);
            canonicalPath = transferManager.path(fileId);
            destination = requestedPath.empty() ? canonicalPath : std::filesystem::path(requestedPath);
            CPPUNIT_ASSERT(transferManager.waitForTransfer(fileId, interactionId, sha3sum, requestedPath, content.size())
                           == TransferManager::WaitResult::waiting);
            CPPUNIT_ASSERT(transferManager.waitForTransfer(fileId, interactionId, sha3sum, requestedPath, content.size())
                           == TransferManager::WaitResult::waiting);
            std::filesystem::copy_file(sendPath, destination);
        }
        {
            TransferManager transferManager(aliceId, {}, "completed-waiting", random);
            CPPUNIT_ASSERT(transferManager.isWaiting(fileId));
            CPPUNIT_ASSERT(transferManager.waitForTransfer(fileId, interactionId, sha3sum, requestedPath, content.size())
                           == TransferManager::WaitResult::complete);
            CPPUNIT_ASSERT(!transferManager.isWaiting(fileId));
            CPPUNIT_ASSERT(compare(sendPath, destination));
            CPPUNIT_ASSERT(compare(sendPath, canonicalPath));
        }
        {
            TransferManager transferManager(aliceId, {}, "completed-waiting", random);
            CPPUNIT_ASSERT(!transferManager.isWaiting(fileId));
        }
        std::filesystem::remove(canonicalPath);
        if (!requestedPath.empty())
            std::filesystem::remove(destination);
    }
}

void
FileTransferTest::testTransferInfo()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    connectSignals();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Create file to send
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(640000, 'A');
    sendFile.close();

    auto bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));
    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];

    int64_t totalSize, bytesProgress;
    std::string path;
    CPPUNIT_ASSERT(libjami::fileTransferInfo(bobId, convId, fileId, path, totalSize, bytesProgress)
                   == libjami::DataTransferError::invalid_argument);
    CPPUNIT_ASSERT(bytesProgress == 0);
    CPPUNIT_ASSERT(!std::filesystem::is_regular_file(path));
    // No check for total as not started

    libjami::downloadFile(bobId, convId, id, fileId, recvPath);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(libjami::fileTransferInfo(bobId, convId, fileId, path, totalSize, bytesProgress)
                   == libjami::DataTransferError::success);
    CPPUNIT_ASSERT(bytesProgress == 640000);
    CPPUNIT_ASSERT(totalSize == 640000);
    CPPUNIT_ASSERT(dhtnet::fileutils::isFile(path));
}

void
FileTransferTest::testTransferInfoUnavailableConversation()
{
    std::string path = "stale";
    int64_t total = -1;
    int64_t progress = -1;
    CPPUNIT_ASSERT(libjami::fileTransferInfo(aliceId, "unknown-conversation", "unknown-file", path, total, progress)
                   == libjami::DataTransferError::invalid_argument);
    CPPUNIT_ASSERT(path.empty());
    CPPUNIT_ASSERT_EQUAL(int64_t(0), total);
    CPPUNIT_ASSERT_EQUAL(int64_t(0), progress);

    path = "stale";
    total = -1;
    progress = -1;
    CPPUNIT_ASSERT(libjami::fileTransferInfo("unknown-account", {}, {}, path, total, progress)
                   == libjami::DataTransferError::invalid_argument);
    CPPUNIT_ASSERT(path.empty());
    CPPUNIT_ASSERT_EQUAL(int64_t(0), total);
    CPPUNIT_ASSERT_EQUAL(int64_t(0), progress);
}

void
FileTransferTest::testTransferInfoInvalidPathDoesNotAbort()
{
    std::mt19937_64 rand;
    TransferManager transferManager(aliceId, {}, "invalid-path-conversation", rand);
    std::string path;
    int64_t totalSize = -1;
    int64_t bytesProgress = -1;

    CPPUNIT_ASSERT(!transferManager.info(std::string(5000, 'A'), path, totalSize, bytesProgress));
    CPPUNIT_ASSERT(bytesProgress == 0);
}

void
FileTransferTest::testRemoveHardLink()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    connectSignals();
    auto convId = libjami::startConversation(aliceId);

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !aliceData.conversationId.empty(); }));

    // Send file
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'A');
    sendFile.close();

    libjami::sendFile(aliceId, convId, sendPath, std::filesystem::absolute("Display name"), "");

    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(cv.wait_for(lk, 45s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    CPPUNIT_ASSERT(libjami::removeConversation(aliceId, convId));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.removed; }));

    auto content = fileutils::loadTextFile(sendPath);
    CPPUNIT_ASSERT(content.find("AAA") != std::string::npos);
}

void
FileTransferTest::testTooLarge()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    connectSignals();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Send file
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'A');
    sendFile.close();

    auto bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));
    auto id = bobData.messages.rbegin()->id;
    auto fileId = bobData.messages.rbegin()->body["fileId"];

    // Add some data for the reception. This will break the final shasum
    auto transferManager = bobAccount->dataTransfer(convId);
    CPPUNIT_ASSERT(
        transferManager->waitForTransfer(fileId, id, bobData.messages.rbegin()->body[CommitKey::SHA3SUM], recvPath, 64000)
        == TransferManager::WaitResult::waiting);
    auto partialPath = transferManager->temporaryPath(fileId, recvPath);
    std::ofstream recvFile(partialPath);
    CPPUNIT_ASSERT(recvFile.is_open());
    recvFile << std::string(1000, 'B');
    recvFile.close();
    libjami::downloadFile(bobId, convId, id, fileId, recvPath);

    CPPUNIT_ASSERT(cv.wait_for(lk, 20s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::closed_by_host);
    }));
    CPPUNIT_ASSERT(!dhtnet::fileutils::isFile(recvPath));
}

void
FileTransferTest::testDeleteFile()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto convId = libjami::startConversation(aliceId);

    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    bool conversationReady = false;
    std::string iid, tid;
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageReceived>(
        [&](const std::string& accountId, const std::string& /* conversationId */, libjami::SwarmMessage message) {
            if (message.type == CommitType::DATA_TRANSFER) {
                if (accountId == aliceId) {
                    iid = message.id;
                    tid = message.body[CommitKey::TID];
                }
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationReady>(
        [&](const std::string& accountId, const std::string& /* conversationId */) {
            if (accountId == bobId) {
                conversationReady = true;
                cv.notify_one();
            }
        }));
    bool messageUpdated = false;
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageUpdated>(
        [&](const std::string& accountId, const std::string& /* conversationId */, libjami::SwarmMessage message) {
            if (accountId == aliceId && message.type == CommitType::DATA_TRANSFER
                && message.body[CommitKey::TID].empty()) {
                messageUpdated = true;
            }
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);

    // Create file to send
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(64000, 'A');
    sendFile.close();

    libjami::sendFile(aliceId, convId, sendPath, "Display name", "");

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !iid.empty(); }));
    auto dataPath = fileutils::get_data_dir() / aliceId / "conversation_data" / convId;
    CPPUNIT_ASSERT(dhtnet::fileutils::isFile(dataPath / fmt::format("{}_{}", iid, tid)));

    // Delete file
    libjami::sendMessage(aliceId, convId, ""s, iid, 1);

    // Verify message is updated
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return messageUpdated; }));
    // Verify file is deleted
    CPPUNIT_ASSERT(!dhtnet::fileutils::isFile(dataPath / fmt::format("{}_{}", iid, tid)));

    // Now test with a file that has an extension
    iid.clear();
    tid.clear();
    messageUpdated = false;

    auto sendPathWithExt = sendPath;
    sendPathWithExt += ".log";
    std::ofstream sendFile2(sendPathWithExt);
    CPPUNIT_ASSERT(sendFile2.is_open());
    sendFile2 << std::string(64000, 'A');
    sendFile2.close();

    // The display name is usually the same as the original file name, but the libjami::sendFile API
    // allows setting it to a custom value. The file extension used internally by the daemon should
    // always match the one of the display name, even if it differs from the original file.
    libjami::sendFile(aliceId, convId, sendPathWithExt, "Display name.txt", "");

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !iid.empty(); }));
    CPPUNIT_ASSERT(dhtnet::fileutils::isFile(dataPath / fmt::format("{}_{}.txt", iid, tid)));

    // Delete file
    libjami::sendMessage(aliceId, convId, ""s, iid, 1);

    // Verify message is updated
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return messageUpdated; }));
    // Verify file is deleted
    CPPUNIT_ASSERT(!dhtnet::fileutils::isFile(dataPath / fmt::format("{}_{}.txt", iid, tid)));

    std::filesystem::remove(sendPathWithExt);
    libjami::unregisterSignalHandlers();
    std::this_thread::sleep_for(5s);
}

void
FileTransferTest::testForgedTransferIdIsRefused()
{
    const std::string commitId = "0123456789abcdef0123456789abcdef01234567";
    CPPUNIT_ASSERT_EQUAL(commitId + "_42", getFileId(commitId, "42", "noext"));
    CPPUNIT_ASSERT_EQUAL(commitId + "_42.txt", getFileId(commitId, "42", "a.txt"));
    CPPUNIT_ASSERT_EQUAL(commitId + "_42", getFileId(commitId, "42", "evil.a:b"));
    // Only the decimal transfer id generated by the sender is accepted
    CPPUNIT_ASSERT(getFileId(commitId, "", "a.txt").empty());
    CPPUNIT_ASSERT(getFileId(commitId, "..\\..\\..\\Startup\\u", "x.exe").empty());
    CPPUNIT_ASSERT(getFileId(commitId, "../../x", "x.exe").empty());
    CPPUNIT_ASSERT(getFileId("not-a-commit", "42", "a.txt").empty());
    CPPUNIT_ASSERT(getFileId("abcdef", "42", "a.txt").empty());
    CPPUNIT_ASSERT(isValidFileId(commitId + "_42"));
    CPPUNIT_ASSERT(isValidFileId(commitId + "_18446744073709551615.tar"));
    CPPUNIT_ASSERT(!isValidFileId(""));
    CPPUNIT_ASSERT(!isValidFileId(commitId));
    CPPUNIT_ASSERT(!isValidFileId(commitId + "_"));
    CPPUNIT_ASSERT(!isValidFileId(commitId + "_42/../x"));
    CPPUNIT_ASSERT(!isValidFileId(commitId + "_42\\..\\x"));
    CPPUNIT_ASSERT(!isValidFileId(commitId + "_..\\..\\x.exe"));
    CPPUNIT_ASSERT(!isValidFileId(commitId + "_42.exe:x"));
    CPPUNIT_ASSERT(!isValidFileId("../" + commitId + "_42"));

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    connectSignals();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Alice announces a transfer whose tid is a path: no file id can be derived from it
    auto bobMsgSize = bobData.messages.size();
    auto forged = CommitMessage::fileSent("x.exe", std::string(64, 'a'), 1, 1000);
    forged.tid = "..\\..\\..\\..\\Startup\\u";
    ConversationRepository repo(aliceAccount, convId);
    auto forgedId = repo.commitMessage(forged.toString());
    CPPUNIT_ASSERT(!forgedId.empty());
    libjami::sendMessage(aliceId, convId, "trigger sync"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 2 == bobData.messages.size(); }));
    std::string announcedFileId;
    for (const auto& m : bobData.messages)
        if (m.id == forgedId)
            if (auto it = m.body.find("fileId"); it != m.body.end())
                announcedFileId = it->second;
    CPPUNIT_ASSERT(announcedFileId.empty());

    // Whatever id a client passes, nothing is written outside the conversation data directory
    auto dataPath = fileutils::get_data_dir() / bobId / "conversation_data" / convId;
    auto aliceDataPath = fileutils::get_data_dir() / aliceId / "conversation_data" / convId;
    auto* cm = aliceAccount->convModule();
    CPPUNIT_ASSERT(std::filesystem::is_directory(aliceDataPath));
    cm->editMessage(convId, {}, forgedId);
    CPPUNIT_ASSERT(std::filesystem::is_directory(aliceDataPath));
    auto before = std::distance(std::filesystem::directory_iterator(dataPath), std::filesystem::directory_iterator {});
    for (const auto& fileId : {std::string(), forgedId + "_" + forged.tid + ".exe", forgedId + "_1.exe"}) {
        libjami::downloadFile(bobId, convId, forgedId, fileId, recvPath);
        libjami::downloadFile(bobId, convId, forgedId, fileId, "");
    }
    CPPUNIT_ASSERT(!cv.wait_for(lk, 5s, [&]() {
        return bobData.code == static_cast<int>(libjami::DataTransferEventCode::finished);
    }));
    CPPUNIT_ASSERT(!std::filesystem::exists(recvPath));
    auto after = std::distance(std::filesystem::directory_iterator(dataPath), std::filesystem::directory_iterator {});
    CPPUNIT_ASSERT_EQUAL(before, after);

    // Serving side: a peer must name the file exactly as the commit does
    std::ofstream sendFile(sendPath);
    CPPUNIT_ASSERT(sendFile.is_open());
    sendFile << std::string(1000, 'A');
    sendFile.close();
    bobMsgSize = bobData.messages.size();
    libjami::sendFile(aliceId, convId, sendPath, "Display name.txt", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));
    auto realFileId = bobData.messages.rbegin()->body["fileId"];
    auto interactionId = bobData.messages.rbegin()->id;
    CPPUNIT_ASSERT(isValidFileId(realFileId));
    CPPUNIT_ASSERT(cm->onFileChannelRequest(convId, bobUri, realFileId, true));
    CPPUNIT_ASSERT(!cm->onFileChannelRequest(convId, bobUri, interactionId + "_1", true));
    CPPUNIT_ASSERT(!cm->onFileChannelRequest(convId, bobUri, realFileId + "/../x", true));
    CPPUNIT_ASSERT(!cm->onFileChannelRequest(convId, bobUri, interactionId + "_..\\..\\profile.vcf", true));
    CPPUNIT_ASSERT(!cm->onFileChannelRequest(convId, bobUri, forgedId + "_1.exe", true));
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::FileTransferTest::name())

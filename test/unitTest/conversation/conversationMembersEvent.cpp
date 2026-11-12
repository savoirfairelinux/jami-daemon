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
#include <condition_variable>
#include <future>
#include <string>
#include <fstream>
#include <streambuf>
#include <git2.h>
#include <filesystem>
#include <msgpack.hpp>

#include "manager.h"
#include "../../test_runner.h"
#include "jami.h"
#include "base64.h"
#include "fileutils.h"
#include "account_const.h"
#include "common.h"
#include "conversation/conversationcommon.h"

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
    bool errorDetected {false};
    bool registered {false};
    bool stopped {false};
    bool deviceAnnounced {false};
    bool contactRemoved {false};
    bool contactAdded {false};
    Conversation::BootstrapStatus bootstrap {Conversation::BootstrapStatus::FAILED};
    std::string payloadTrustRequest;
    std::vector<libjami::SwarmMessage> messages;
    std::vector<libjami::SwarmMessage> messagesUpdated;
    std::map<std::string, int> members;
    std::map<std::string, std::string> profile;
};

namespace {
std::size_t
countCommits(const UserData& data, std::string_view type)
{
    return std::count_if(data.messages.begin(), data.messages.end(), [&](const auto& message) {
        return message.type == type;
    });
}

std::string
roleOf(const std::string& accountId, const std::string& convId, const std::string& uri)
{
    for (const auto& member : libjami::getConversationMembers(accountId, convId))
        if (member.at("uri") == uri)
            return member.at("role");
    return {};
}

bool
hasPermission(const std::string& accountId, const std::string& convId, const std::string& permission)
{
    auto permissions = libjami::getConversationPermissions(accountId, convId);
    return std::find(permissions.begin(), permissions.end(), permission) != permissions.end();
}
} // namespace

class ConversationMembersEventTest : public CppUnit::TestFixture
{
public:
    ~ConversationMembersEventTest() { libjami::fini(); }
    static std::string name() { return "ConversationMembersEventTest"; }
    void setUp();
    void tearDown();
    void generateFakeInvite(std::shared_ptr<JamiAccount> account, const std::string& convId, const std::string& uri);

    void testAddInvalidUri();
    void testRemoveConversationNoMember();
    void testRemoveConversationWithMember();
    void testFeedInviteDoesNotAddMember();
    void testFeedInvitesAllContacts();
    void testFeedInvitesAllContactsSilently();
    void checkFeedInvitesAllContacts(bool silent);
    void testFeedFollowerCanResubscribe();
    void testAddMember();
    void testMemberAddedNoBadFile();
    void testAddOfflineMemberThenConnects();
    void testAddAcceptOfflineThenConnects();
    void testFeedAcceptOfflineThenConnects();
    void testSyncFeedAcceptanceBeforeClone();
    void testGetMembers();
    void testRemoveMember();
    void testRemovedMemberDoesNotReceiveMessageFromAdmin();
    void testRemovedMemberDoesNotReceiveMessageFromPeer();
    void testSwarmMessagesWithCommonContactOffline();
    void testRemoveInvitedMember();
    void testMemberBanNoBadFile();
    void testMemberTryToRemoveAdmin();
    void testBannedMemberCannotSendMessage();
    void testAdminCanReAddMember();
    void testMemberCannotBanOther();
    void testMemberCannotUnBanOther();
    void testCheckAdminFakeAVoteIsDetected();
    void testAdminCannotKickThemselves();
    void testCommitUnauthorizedUser();
    void testForgedDeviceCertificateRejected();
    void testForgedMemberJoinRejected();
    void testMemberJoinsNoBadFile();
    void testMemberAddedNoCertificate();
    void testMemberJoinsInviteRemoved();
    void testFailAddMemberInOneToOne();
    void testOneToOneFetchWithNewMemberRefused();
    void testConversationMemberEvent();
    void testGetConversationsMembersWhileSyncing();
    void testGetConversationMembersWithSelfOneOne();
    void testRemoveRequestBannedMultiDevices();
    void testBanUnbanMultiDevice();
    void testBanUnbanGotFirstConv();
    void testBanHostWhileHosting();
    void testAddContactTwice();
    void testBanFromNewDevice();
    void testPromoteMember();
    void testBanNeedsMajorityWithTwoAdmins();
    void testDemoteWithThreeAdmins();
    void testStepDown();
    void testCannotDemoteLastAdmin();
    void testMemberCannotPromote();
    void testSetApprovalThreshold();
    void testConcurrentApprovalChangesMerge();
    void testFakeRoleChangeIsDetected();
    void testFakeApprovalChangeIsDetected();

    /**
     * Alice creates a group with Bob and Carla as members, all three online
     * @return the conversation id
     */
    std::string startGroupWithBobAndCarla();
    /**
     * Alice, the only admin, promotes Bob, and every member sees it
     */
    void promoteBob(const std::string& convId);

    std::string aliceId;
    UserData aliceData;
    std::string bobId;
    UserData bobData;
    std::string bob2Id;
    UserData bob2Data;
    std::string carlaId;
    UserData carlaData;
    std::mutex mtx;
    std::unique_lock<std::mutex> lk {mtx};
    std::condition_variable cv;

    void connectSignals();
    void acceptOfflineThenConnects(bool feed);

private:
    CPPUNIT_TEST_SUITE(ConversationMembersEventTest);
    CPPUNIT_TEST(testAddInvalidUri);
    CPPUNIT_TEST(testRemoveConversationNoMember);
    CPPUNIT_TEST(testRemoveConversationWithMember);
    CPPUNIT_TEST(testFeedInviteDoesNotAddMember);
    CPPUNIT_TEST(testFeedInvitesAllContacts);
    CPPUNIT_TEST(testFeedInvitesAllContactsSilently);
    CPPUNIT_TEST(testFeedFollowerCanResubscribe);
    CPPUNIT_TEST(testAddMember);
    CPPUNIT_TEST(testMemberAddedNoBadFile);
    CPPUNIT_TEST(testAddOfflineMemberThenConnects);
    CPPUNIT_TEST(testAddAcceptOfflineThenConnects);
    CPPUNIT_TEST(testFeedAcceptOfflineThenConnects);
    CPPUNIT_TEST(testSyncFeedAcceptanceBeforeClone);
    CPPUNIT_TEST(testGetMembers);
    CPPUNIT_TEST(testRemoveMember);
    CPPUNIT_TEST(testRemovedMemberDoesNotReceiveMessageFromAdmin);
    CPPUNIT_TEST(testRemovedMemberDoesNotReceiveMessageFromPeer);
    CPPUNIT_TEST(testSwarmMessagesWithCommonContactOffline);
    CPPUNIT_TEST(testRemoveInvitedMember);
    CPPUNIT_TEST(testMemberBanNoBadFile);
    CPPUNIT_TEST(testMemberTryToRemoveAdmin);
    CPPUNIT_TEST(testBannedMemberCannotSendMessage);
    CPPUNIT_TEST(testAdminCanReAddMember);
    CPPUNIT_TEST(testMemberCannotBanOther);
    CPPUNIT_TEST(testMemberCannotUnBanOther);
    CPPUNIT_TEST(testCheckAdminFakeAVoteIsDetected);
    CPPUNIT_TEST(testAdminCannotKickThemselves);
    CPPUNIT_TEST(testCommitUnauthorizedUser);
    CPPUNIT_TEST(testForgedDeviceCertificateRejected);
    CPPUNIT_TEST(testForgedMemberJoinRejected);
    CPPUNIT_TEST(testMemberJoinsNoBadFile);
    CPPUNIT_TEST(testMemberAddedNoCertificate);
    CPPUNIT_TEST(testMemberJoinsInviteRemoved);
    CPPUNIT_TEST(testFailAddMemberInOneToOne);
    CPPUNIT_TEST(testOneToOneFetchWithNewMemberRefused);
    CPPUNIT_TEST(testConversationMemberEvent);
    CPPUNIT_TEST(testGetConversationsMembersWhileSyncing);
    CPPUNIT_TEST(testGetConversationMembersWithSelfOneOne);
    CPPUNIT_TEST(testRemoveRequestBannedMultiDevices);
    CPPUNIT_TEST(testBanUnbanMultiDevice);
    CPPUNIT_TEST(testBanUnbanGotFirstConv);
    CPPUNIT_TEST(testBanHostWhileHosting);
    CPPUNIT_TEST(testAddContactTwice);
    CPPUNIT_TEST(testBanFromNewDevice);
    CPPUNIT_TEST(testPromoteMember);
    CPPUNIT_TEST(testBanNeedsMajorityWithTwoAdmins);
    CPPUNIT_TEST(testDemoteWithThreeAdmins);
    CPPUNIT_TEST(testStepDown);
    CPPUNIT_TEST(testCannotDemoteLastAdmin);
    CPPUNIT_TEST(testMemberCannotPromote);
    CPPUNIT_TEST(testSetApprovalThreshold);
    CPPUNIT_TEST(testConcurrentApprovalChangesMerge);
    CPPUNIT_TEST(testFakeRoleChangeIsDetected);
    CPPUNIT_TEST(testFakeApprovalChangeIsDetected);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(ConversationMembersEventTest, ConversationMembersEventTest::name());

void
ConversationMembersEventTest::setUp()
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
ConversationMembersEventTest::tearDown()
{
    auto bobArchive = std::filesystem::current_path().string() + "/bob.gz";
    std::remove(bobArchive.c_str());
    if (bob2Id.empty()) {
        wait_for_removal_of({aliceId, bobId, carlaId});
    } else {
        wait_for_removal_of({aliceId, bobId, carlaId, bob2Id});
    }
}

void
ConversationMembersEventTest::connectSignals()
{
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::VolatileDetailsChanged>(
        [&](const std::string& accountId, const std::map<std::string, std::string>&) {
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
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationMemberEvent>(
        [&](const std::string& accountId, const std::string& /*conversationId*/, const std::string& member, int status) {
            if (accountId == aliceId) {
                aliceData.members[member] = status;
            } else if (accountId == bobId) {
                bobData.members[member] = status;
            } else if (accountId == bob2Id) {
                bob2Data.members[member] = status;
            } else if (accountId == carlaId) {
                carlaData.members[member] = status;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::IncomingTrustRequest>(
        [&](const std::string& account_id,
            const std::string& /*conversationId*/,
            const std::string& /*from*/,
            const std::vector<uint8_t>& payload,
            time_t /*received*/) {
            auto payloadStr = std::string(payload.data(), payload.data() + payload.size());
            if (account_id == aliceId)
                aliceData.payloadTrustRequest = payloadStr;
            else if (account_id == bobId)
                bobData.payloadTrustRequest = payloadStr;
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationRequestReceived>(
        [&](const std::string& accountId,
            const std::string& /* conversationId */,
            std::map<std::string, std::string> /*metadatas*/) {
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
            if (accountId == bobId) {
                bobData.requestRemoved = true;
            } else if (accountId == bob2Id) {
                bob2Data.requestRemoved = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageReceived>(
        [&](const std::string& accountId, const std::string& /* conversationId */, libjami::SwarmMessage message) {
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
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::SwarmMessageUpdated>(
        [&](const std::string& accountId, const std::string& /* conversationId */, libjami::SwarmMessage message) {
            if (accountId == aliceId) {
                aliceData.messagesUpdated.emplace_back(message);
            } else if (accountId == bobId) {
                bobData.messagesUpdated.emplace_back(message);
            } else if (accountId == carlaId) {
                carlaData.messagesUpdated.emplace_back(message);
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::OnConversationError>(
        [&](const std::string& accountId,
            const std::string& /* conversationId */,
            int /*code*/,
            const std::string& /* what */) {
            if (accountId == aliceId)
                aliceData.errorDetected = true;
            else if (accountId == bobId)
                bobData.errorDetected = true;
            else if (accountId == carlaId)
                carlaData.errorDetected = true;
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationRemoved>(
        [&](const std::string& accountId, const std::string&) {
            if (accountId == aliceId)
                aliceData.removed = true;
            else if (accountId == bobId)
                bobData.removed = true;
            else if (accountId == bob2Id)
                bob2Data.removed = true;
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::ContactRemoved>(
        [&](const std::string& accountId, const std::string&, bool) {
            if (accountId == bobId) {
                bobData.contactRemoved = true;
            } else if (accountId == bob2Id) {
                bob2Data.contactRemoved = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::ContactAdded>(
        [&](const std::string& accountId, const std::string&, bool) {
            if (accountId == aliceId) {
                aliceData.contactAdded = true;
            } else if (accountId == bobId) {
                bobData.contactAdded = true;
            } else if (accountId == bob2Id) {
                bob2Data.contactAdded = true;
            }
            cv.notify_one();
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationProfileUpdated>(
        [&](const std::string& accountId,
            const std::string& /* conversationId */,
            const std::map<std::string, std::string>& profile) {
            if (accountId == aliceId)
                aliceData.profile = profile;
            else if (accountId == bobId)
                bobData.profile = profile;
            else if (accountId == carlaId)
                carlaData.profile = profile;
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);
}

void
ConversationMembersEventTest::generateFakeInvite(std::shared_ptr<JamiAccount> account,
                                                 const std::string& convId,
                                                 const std::string& uri)
{
    auto repoPath = fileutils::get_data_dir() / account->getAccountID() / "conversations" / convId;
    // remove from member & add into banned without voting for the ban
    auto invitedPath = repoPath / "invited";
    CPPUNIT_ASSERT(dhtnet::fileutils::recursive_mkdir(invitedPath, 0700));
    auto memberFile = invitedPath / uri;
    std::ofstream file(memberFile);
    if (file.is_open()) {
        file.close();
    }

    git_repository* repo = nullptr;
    if (git_repository_open(&repo, repoPath.c_str()) != 0)
        return;
    GitRepository rep = GitRepository(std::move(repo));

    // git add -A
    git_index* index_ptr = nullptr;
    if (git_repository_index(&index_ptr, repo) < 0)
        return;
    GitIndex index {index_ptr};
    git_strarray array = {nullptr, 0};
    git_index_add_all(index.get(), &array, 0, nullptr, nullptr);
    git_index_write(index.get());
    git_strarray_dispose(&array);

    ConversationRepository cr(account, convId);

    auto message = CommitMessage::member(CommitAction::ADD, uri);
    auto resetWasDisabled = ConversationRepository::DISABLE_RESET;
    ConversationRepository::DISABLE_RESET = true;
    cr.commitMessage(message.toString());
    ConversationRepository::DISABLE_RESET = resetWasDisabled;

    libjami::sendMessage(account->getAccountID(), convId, "trigger the fake history to be pulled"s, "");
}

void
ConversationMembersEventTest::testAddInvalidUri()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    aliceAccount->addContact("Shitty/Uri");
    CPPUNIT_ASSERT(!cv.wait_for(lk, 5s, [&]() { return aliceData.contactAdded; }));
    CPPUNIT_ASSERT(aliceData.conversationId.empty());
}

void
ConversationMembersEventTest::testRemoveConversationNoMember()
{
    connectSignals();

    // Start conversation
    auto convId = libjami::startConversation(aliceId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !aliceData.conversationId.empty(); }));

    // Assert that repository exists
    auto repoPath = fileutils::get_data_dir() / aliceId / "conversations" / convId;
    auto dataPath = fileutils::get_data_dir() / aliceId / "conversation_data" / convId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(repoPath));
    CPPUNIT_ASSERT(std::filesystem::is_directory(dataPath));

    auto conversations = libjami::getConversations(aliceId);
    CPPUNIT_ASSERT(conversations.size() == 1);
    // Removing the conversation will erase all related files
    CPPUNIT_ASSERT(libjami::removeConversation(aliceId, convId));
    conversations = libjami::getConversations(aliceId);
    CPPUNIT_ASSERT(conversations.size() == 0);
    CPPUNIT_ASSERT(!std::filesystem::is_directory(repoPath));
    CPPUNIT_ASSERT(!std::filesystem::is_directory(dataPath));
}

void
ConversationMembersEventTest::testRemoveConversationWithMember()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    // Assert that repository exists
    auto repoPath = fileutils::get_data_dir() / aliceId / "conversations" / convId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(repoPath));
    // Check created files
    auto bobInvitedFile = repoPath / "invited" / bobUri;
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(bobInvitedFile));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    auto clonedPath = fileutils::get_data_dir() / bobId / "conversations" / convId;
    bobInvitedFile = clonedPath / "invited" / bobUri;
    CPPUNIT_ASSERT(!std::filesystem::is_regular_file(bobInvitedFile));
    // Remove conversation from alice once member confirmed

    auto bobMsgSize = bobData.messages.size();
    libjami::removeConversation(aliceId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobMsgSize + 1 == bobData.messages.size() && bobData.messages.rbegin()->type == CommitType::MEMBER;
    }));
    std::this_thread::sleep_for(3s);
    CPPUNIT_ASSERT(!std::filesystem::is_directory(repoPath));
}

void
ConversationMembersEventTest::testFeedInviteDoesNotAddMember()
{
    add_confirmed_contact(bobId, aliceId);
    Manager::instance().sendRegister(carlaId, true);
    lk.unlock();
    wait_for_announcement_of({carlaId});
    add_confirmed_contact(carlaId, aliceId);
    lk.lock();
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    const auto bobUri = bobAccount->getUsername();
    const auto carlaUri = carlaAccount->getUsername();
    const auto convId = libjami::startFeedConversation(aliceId);
    auto module = aliceAccount->convModule();
    auto feed = module->getConversation(convId);
    CPPUNIT_ASSERT(feed);
    libjami::updateConversationInfos(aliceId, convId, {{"title", "Test feed"}});
    const auto head = feed->lastCommitId();
    const auto staleInfo = ConversationModule::convInfos(aliceId).at(convId);
    const auto bobDevice = std::string(bobAccount->currentDeviceId());
    CPPUNIT_ASSERT(!module->mayServeFeed(convId, bobUri, bobDevice));

    libjami::addConversationMember(aliceId, convId, bobUri);
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return bobData.requestReceived && carlaData.requestReceived; }));
    auto requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT_EQUAL(size_t {1}, requests.size());
    CPPUNIT_ASSERT_EQUAL("Test feed"s, requests.front().at("title"));
    CPPUNIT_ASSERT_EQUAL(head, feed->lastCommitId());
    const auto invited = fileutils::get_data_dir() / aliceId / "conversations" / convId / "invited";
    CPPUNIT_ASSERT(!std::filesystem::exists(invited / bobUri));
    CPPUNIT_ASSERT(!std::filesystem::exists(invited / carlaUri));
    CPPUNIT_ASSERT_EQUAL(size_t {1}, libjami::getConversationMembers(aliceId, convId).size());
    CPPUNIT_ASSERT(module->mayServeFeed(convId, bobUri, bobDevice));
    CPPUNIT_ASSERT_EQUAL(head, feed->lastCommitId());
    using Status = dhtnet::tls::TrustStore::PermissionStatus;
    const auto bobCert = bobAccount->identity().second;
    CPPUNIT_ASSERT(aliceAccount->setCertificateStatus(bobCert, Status::BANNED, false));
    CPPUNIT_ASSERT(!module->mayServeFeed(convId, bobUri, bobDevice));
    CPPUNIT_ASSERT(aliceAccount->setCertificateStatus(bobCert, Status::UNDEFINED, false));

    libjami::declineConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(libjami::getConversationRequests(carlaId).empty());
    CPPUNIT_ASSERT_EQUAL(head, feed->lastCommitId());

    SyncMsg staleSync;
    staleSync.c.emplace(convId, staleInfo);
    module->onSyncData(staleSync, aliceAccount->getUsername(), "");
    feed.reset();
    module->loadConversations();
    feed = module->getConversation(convId);
    CPPUNIT_ASSERT(feed);
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] {
        return bobData.conversationId == convId && aliceData.members[bobUri] == int(libjami::MemberEvent::JOIN);
    }));
    CPPUNIT_ASSERT(feed->isMember(bobUri));
    CPPUNIT_ASSERT(!feed->isMember(carlaUri, true));
    CPPUNIT_ASSERT_EQUAL(size_t {2}, libjami::getConversationMembers(aliceId, convId).size());
}

void
ConversationMembersEventTest::testFeedInvitesAllContacts()
{
    checkFeedInvitesAllContacts(false);
}

void
ConversationMembersEventTest::testFeedInvitesAllContactsSilently()
{
    checkFeedInvitesAllContacts(true);
}

void
ConversationMembersEventTest::checkFeedInvitesAllContacts(bool silent)
{
    add_confirmed_contact(bobId, aliceId);
    Manager::instance().sendRegister(carlaId, true);
    wait_for_announcement_of({carlaId});

    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bob = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carla = Manager::instance().getAccount<JamiAccount>(carlaId);
    libjami::addContact(carlaId, alice->getUsername());
    connectSignals();
    const auto bobUri = bob->getUsername();
    const auto carlaUri = carla->getUsername();
    const auto carlaDevice = std::string(carla->currentDeviceId());
    auto module = alice->convModule();
    const auto convId = libjami::startFeedConversation(aliceId, {{"title", "Contact updates"}}, true, silent);
    CPPUNIT_ASSERT(!convId.empty());
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return bobData.requestReceived; }));
    const auto bobRequest = libjami::getConversationRequests(bobId).front();
    CPPUNIT_ASSERT_EQUAL("Contact updates"s, bobRequest.at("title"));
    CPPUNIT_ASSERT_EQUAL(silent, bobRequest.contains("silent"));
    CPPUNIT_ASSERT(libjami::getConversationRequests(carlaId).empty());
    CPPUNIT_ASSERT(!module->mayServeFeed(convId, carlaUri, carlaDevice));

    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] {
        return bobData.conversationId == convId && aliceData.members[bobUri] == int(libjami::MemberEvent::JOIN);
    }));

    module->loadConversations();
    const auto head = module->getConversation(convId)->lastCommitId();
    libjami::addContact(aliceId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return carlaData.requestReceived; }));
    CPPUNIT_ASSERT_EQUAL(silent, libjami::getConversationRequests(carlaId).front().contains("silent"));
    CPPUNIT_ASSERT_EQUAL(head, module->getConversation(convId)->lastCommitId());

    // Simulate an interrupted clone, after the publisher staged the ADD.
    std::optional<bool> authorized;
    module->authorizeLazyPeer(convId, carlaUri, carlaDevice, [&](bool ok) {
        std::lock_guard lock(mtx);
        authorized = ok;
        cv.notify_all();
    });
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&] { return authorized.has_value(); }));
    CPPUNIT_ASSERT(*authorized);
    CPPUNIT_ASSERT(module->isPeerAuthorizedForGit(convId, carlaUri, carlaDevice));

    libjami::removeContact(aliceId, carlaUri, false);
    libjami::removeContact(aliceId, bobUri, false);
    CPPUNIT_ASSERT(!module->mayServeFeed(convId, carlaUri, carlaDevice));
    CPPUNIT_ASSERT(!module->isPeerAuthorizedForGit(convId, carlaUri, carlaDevice));
    CPPUNIT_ASSERT(module->isPeerAuthorizedForGit(convId, bobUri, std::string(bob->currentDeviceId())));
}

void
ConversationMembersEventTest::testFeedFollowerCanResubscribe()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobModule = bobAccount->convModule();
    const auto bobUri = bobAccount->getUsername();
    const auto convId = libjami::startFeedConversation(aliceId);
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return bobData.requestReceived; }));
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] {
        return bobData.conversationId == convId && aliceData.members[bobUri] == int(libjami::MemberEvent::JOIN);
    }));

    Manager::instance().sendRegister(aliceId, false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return aliceData.stopped; }));
    bobData.requestReceived = false;
    bobData.conversationId.clear();
    const auto repositoryPath = fileutils::get_data_dir() / bobId / "conversations" / convId;
    const auto invitedFile = repositoryPath / "invited" / bobUri;
    std::filesystem::create_directories(invitedFile);
    std::ofstream(invitedFile / "blocker").close();
    CPPUNIT_ASSERT(!libjami::removeConversation(bobId, convId));
    CPPUNIT_ASSERT(libjami::getConversationRequests(bobId).empty());
    CPPUNIT_ASSERT(!bobModule->getConversation(convId)->isRemoving());
    std::filesystem::remove(invitedFile / "blocker");
    std::filesystem::remove(invitedFile);
    CPPUNIT_ASSERT(libjami::removeConversation(bobId, convId));
    auto requests = libjami::getConversationRequests(bobId);
    CPPUNIT_ASSERT_EQUAL(size_t {1}, requests.size());
    CPPUNIT_ASSERT_EQUAL(convId, requests.front().at("id"));
    CPPUNIT_ASSERT_EQUAL(aliceAccount->getUsername(), requests.front().at("from"));
    CPPUNIT_ASSERT(bobData.removed && bobData.requestReceived);
    auto leaving = bobModule->getConversation(convId);
    CPPUNIT_ASSERT(leaving && leaving->isRemoving());
    const auto leaveCommit = leaving->lastCommitId();

    const auto memberFile = repositoryPath / "members" / (bobUri + ".crt");
    std::filesystem::create_directories(memberFile);
    std::ofstream(memberFile / "blocker").close();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT_EQUAL(size_t {1}, libjami::getConversationRequests(bobId).size());
    std::filesystem::remove(memberFile / "blocker");
    std::filesystem::remove(memberFile);
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&] { return bobData.conversationId == convId; }));
    CPPUNIT_ASSERT(libjami::getConversationRequests(bobId).empty());
    auto rejoined = bobModule->getConversation(convId);
    CPPUNIT_ASSERT(rejoined && !rejoined->isRemoving() && rejoined->isMember(bobUri));
    bobModule->setFetched(convId, std::string(aliceAccount->currentDeviceId()), leaveCommit);
    CPPUNIT_ASSERT(bobModule->getConversation(convId) != nullptr);

    aliceData.members.clear();
    Manager::instance().sendRegister(aliceId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return aliceData.members[bobUri] == int(libjami::MemberEvent::JOIN); }));
    bobData.requestReceived = false;
    bobData.conversationId.clear();
    CPPUNIT_ASSERT(libjami::removeConversation(bobId, convId));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return aliceData.members[bobUri] == int(libjami::MemberEvent::REMOVE); }));
    // Complete cleanup deterministically instead of waiting for a transport acknowledgement.
    bobModule->setFetched(convId,
                          std::string(aliceAccount->currentDeviceId()),
                          aliceAccount->convModule()->getConversation(convId)->lastCommitId());
    CPPUNIT_ASSERT(bobModule->getConversation(convId) == nullptr);
    bobModule->loadConversations();
    CPPUNIT_ASSERT_EQUAL(size_t {1}, libjami::getConversationRequests(bobId).size());

    const auto previousMessages = aliceData.messages.size();
    libjami::sendMessage(aliceId, convId, "While unsubscribed", "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return aliceData.messages.size() > previousMessages; }));
    const auto post = aliceAccount->convModule()->getConversation(convId)->lastCommitId();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return bobData.conversationId == convId; }));
    CPPUNIT_ASSERT(bobModule->getConversation(convId)->getCommit(post).has_value());
    CPPUNIT_ASSERT(libjami::getConversationRequests(bobId).empty());
}

void
ConversationMembersEventTest::testAddMember()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    // Assert that repository exists
    auto repoPath = fileutils::get_data_dir() / aliceId / "conversations" / convId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(repoPath));
    // Check created files
    auto bobInvited = repoPath / "invited" / bobUri;
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(bobInvited));
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    auto clonedPath = fileutils::get_data_dir() / bobId / "conversations" / convId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(clonedPath));
    bobInvited = clonedPath / "invited" / bobUri;
    CPPUNIT_ASSERT(!std::filesystem::is_regular_file(bobInvited));
    auto bobMember = clonedPath / "members" / (bobUri + ".crt");
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(bobMember));
}

void
ConversationMembersEventTest::testMemberAddedNoBadFile()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    addFile(aliceAccount, convId, "BADFILE");
    CPPUNIT_ASSERT(aliceAccount->setCertificateStatus(bobUri, dhtnet::tls::TrustStore::PermissionStatus::ALLOWED));
    CPPUNIT_ASSERT(bobAccount->setCertificateStatus(aliceAccount->getUsername(),
                                                    dhtnet::tls::TrustStore::PermissionStatus::ALLOWED));
    generateFakeInvite(aliceAccount, convId, bobUri);
    // Generate conv request
    aliceAccount->sendTextMessage(bobUri,
                                  std::string(bobAccount->currentDeviceId()),
                                  {{"application/invite+json", "{\"conversationId\":\"" + convId + "\"}"}});
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.errorDetected; }));
}

void
ConversationMembersEventTest::testAddOfflineMemberThenConnects()
{
    add_confirmed_contact(carlaId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);
    auto convId = libjami::startConversation(aliceId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&] { return !aliceData.conversationId.empty(); }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    CPPUNIT_ASSERT(!cv.wait_for(lk, 30s, [&] { return carlaData.requestReceived; }));

    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return carlaData.requestReceived; }));

    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !carlaData.conversationId.empty(); }));
    auto clonedPath = fileutils::get_data_dir() / carlaId / "conversations" / convId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(clonedPath));
}

void
ConversationMembersEventTest::testAddAcceptOfflineThenConnects()
{
    acceptOfflineThenConnects(false);
}

void
ConversationMembersEventTest::testFeedAcceptOfflineThenConnects()
{
    acceptOfflineThenConnects(true);
}

void
ConversationMembersEventTest::acceptOfflineThenConnects(bool feed)
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    const auto convId = feed ? libjami::startFeedConversation(aliceId) : libjami::startConversation(aliceId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&] { return !aliceData.conversationId.empty(); }));

    const auto listedOnAdd = std::make_shared<std::atomic_bool>(false);
    libjami::registerSignalHandlers({libjami::exportable_callback<libjami::ConversationSignal::ConversationAdded>(
        [listedOnAdd, bobId = bobId, convId](const std::string& accountId, const std::string& id) {
            if (accountId != bobId || id != convId)
                return;
            const auto conversations = libjami::getConversations(accountId);
            *listedOnAdd = std::find(conversations.begin(), conversations.end(), id) != conversations.end()
                           && libjami::getConversationRequests(accountId).empty();
        })});
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return bobData.requestReceived; }));

    Manager::instance().sendRegister(aliceId, false); // This avoid to sync immediately
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return aliceData.stopped; }));

    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(listedOnAdd->load());
    CPPUNIT_ASSERT(bobData.conversationId.empty());
    CPPUNIT_ASSERT_EQUAL("true"s, libjami::conversationInfos(bobId, convId).at("syncing"));

    Manager::instance().sendRegister(aliceId, true); // This avoid to sync immediately
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return !bobData.conversationId.empty(); }));
}

void
ConversationMembersEventTest::testSyncFeedAcceptanceBeforeClone()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bob = Manager::instance().getAccount<JamiAccount>(bobId);
    const auto convId = libjami::startFeedConversation(aliceId);
    libjami::addConversationMember(aliceId, convId, bob->getUsername());
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return bobData.requestReceived; }));
    CPPUNIT_ASSERT(bob->getTrustRequests().empty());

    const auto archive = std::filesystem::current_path() / "bob.gz";
    CPPUNIT_ASSERT(bob->exportArchive(archive.string()));
    auto details = libjami::getAccountTemplate("RING");
    details[ConfProperties::DISPLAYNAME] = "BOB2";
    details[ConfProperties::ALIAS] = "BOB2";
    details[ConfProperties::ARCHIVE_PASSWORD] = "";
    details[ConfProperties::ARCHIVE_PATH] = archive.string();
    bob2Id = Manager::instance().addAccount(details);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] {
        return bob2Data.deviceAnnounced && !libjami::getConversationRequests(bob2Id).empty();
    }));
    CPPUNIT_ASSERT_EQUAL(convId, libjami::getConversationRequests(bob2Id).front().at("id"));

    auto added = std::make_shared<std::promise<void>>();
    auto addedOnBob2 = added->get_future();
    libjami::registerSignalHandlers({libjami::exportable_callback<libjami::ConversationSignal::ConversationAdded>(
        [added, bob2Id = bob2Id, convId](const std::string& accountId, const std::string& id) {
            if (accountId == bob2Id && id == convId)
                added->set_value();
        })});
    Manager::instance().sendRegister(aliceId, false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return aliceData.stopped; }));

    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(addedOnBob2.wait_for(15s) == std::future_status::ready);
    CPPUNIT_ASSERT(libjami::getConversationRequests(bob2Id).empty());
    CPPUNIT_ASSERT(!bob->convModule()->getConversation(convId));
    auto bob2 = Manager::instance().getAccount<JamiAccount>(bob2Id);
    CPPUNIT_ASSERT(!bob2->convModule()->getConversation(convId));

    Manager::instance().sendRegister(aliceId, true);
    CPPUNIT_ASSERT(
        cv.wait_for(lk, 60s, [&] { return bobData.conversationId == convId && bob2Data.conversationId == convId; }));
}

void
ConversationMembersEventTest::testGetMembers()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    // Start a conversation and add member
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return bobData.requestReceived; }));

    // Assert that repository exists
    auto repoPath = fileutils::get_data_dir() / aliceId / "conversations" / convId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(repoPath));

    auto members = libjami::getConversationMembers(aliceId, convId);
    CPPUNIT_ASSERT(members.size() == 2);
    CPPUNIT_ASSERT(members[0]["uri"] == aliceAccount->getUsername());
    CPPUNIT_ASSERT(members[0]["role"] == "admin");
    CPPUNIT_ASSERT(members[1]["uri"] == bobUri);
    CPPUNIT_ASSERT(members[1]["role"] == "invited");

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    members = libjami::getConversationMembers(bobId, convId);
    CPPUNIT_ASSERT(members.size() == 2);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    members = libjami::getConversationMembers(aliceId, convId);
    CPPUNIT_ASSERT(members.size() == 2);
    CPPUNIT_ASSERT(members[0]["uri"] == aliceAccount->getUsername());
    CPPUNIT_ASSERT(members[0]["role"] == "admin");
    CPPUNIT_ASSERT(members[1]["uri"] == bobUri);
    CPPUNIT_ASSERT(members[1]["role"] == "member");
}

void
ConversationMembersEventTest::testRemoveMember()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Now check that alice, has the only admin, can remove bob
    libjami::removeConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(
        cv.wait_for(lk, 30s, [&]() { return aliceData.messages.size() == aliceMsgSize + 3 /* vote + ban */; }));
    auto members = libjami::getConversationMembers(aliceId, convId);
    auto bobBanned = false;
    for (auto& member : members) {
        if (member["uri"] == bobUri)
            bobBanned = member["role"] == "banned";
    }
    CPPUNIT_ASSERT(bobBanned);
}

void
ConversationMembersEventTest::testRemovedMemberDoesNotReceiveMessageFromAdmin()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Now check that alice, as the only admin, can remove bob
    libjami::removeConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(
        cv.wait_for(lk, 30s, [&]() { return aliceData.messages.size() == aliceMsgSize + 3 /* vote + ban */; }));

    // Now, bob is banned so they shoud not receive any message
    auto bobMsgSize = bobData.messages.size();
    libjami::sendMessage(aliceId, convId, "hi"s, "");
    CPPUNIT_ASSERT(!cv.wait_for(lk, 10s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));
}

void
ConversationMembersEventTest::testRemovedMemberDoesNotReceiveMessageFromPeer()
{
    add_confirmed_contact(bobId, aliceId);
    add_confirmed_contact(carlaId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.deviceAnnounced; }));

    // Make Carla send a contact request to Bob and wait until she receives a message from
    // him confirming that he has accepted the request. The point of this is to make sure
    // that Bob and Carla are connected; otherwise the test below where we check that Bob
    // hasn't received a message from Carla could pass for the wrong reason.
    carlaAccount->addContact(bobUri);
    carlaAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto carlaMsgSize = carlaData.messages.size();
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(carlaUri));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaMsgSize + 1 == carlaData.messages.size(); }));

    // Alice creates a swarm and adds Bob and Carla to it
    bobData.requestReceived = false;
    auto convId = libjami::startConversation(aliceId);
    libjami::addConversationMember(aliceId, convId, bobUri);
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived && carlaData.requestReceived; }));

    libjami::acceptConversationRequest(bobId, convId);
    libjami::acceptConversationRequest(carlaId, convId);
    auto messageReceived = [](UserData& userData, const std::string& action, const std::string& uri) {
        for (auto& message : userData.messages) {
            if (message.type == CommitType::MEMBER && message.body[CommitKey::ACTION] == action
                && message.body[CommitKey::URI] == uri)
                return true;
        }
        return false;
    };
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return messageReceived(aliceData, CommitAction::JOIN, bobUri); }));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return messageReceived(carlaData, CommitAction::JOIN, bobUri); }));

    // Alice bans Bob
    libjami::removeConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return messageReceived(aliceData, CommitAction::BAN, bobUri); }));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return messageReceived(carlaData, CommitAction::BAN, bobUri); }));

    // Carla's messages should now be received by Alice, but not Bob
    auto aliceMsgSize = aliceData.messages.size();
    auto bobMsgSize = bobData.messages.size();
    libjami::sendMessage(carlaId, convId, "hello"s, "");
    CPPUNIT_ASSERT(!cv.wait_for(lk, 10s, [&]() { return bobMsgSize < bobData.messages.size(); }));
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
}

void
ConversationMembersEventTest::testSwarmMessagesWithCommonContactOffline()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();
    auto carlaUri = carlaAccount->getUsername();

    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.deviceAnnounced; }));

    // Bob has Alice and Carla as contacts, but Alice and Carla are not contacts.
    bobAccount->addContact(aliceUri);
    bobAccount->sendTrustRequest(aliceUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.requestReceived; }));
    auto bobMsgSize = bobData.messages.size();
    CPPUNIT_ASSERT(aliceAccount->acceptTrustRequest(bobUri));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.messages.size() > bobMsgSize; }));

    bobAccount->addContact(carlaUri);
    bobAccount->sendTrustRequest(carlaUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.requestReceived; }));
    bobMsgSize = bobData.messages.size();
    CPPUNIT_ASSERT(carlaAccount->acceptTrustRequest(bobUri));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.messages.size() > bobMsgSize; }));

    auto hasContact = [](const std::string& accountId, const std::string& uri) {
        const auto contacts = libjami::getContacts(accountId);
        return std::find_if(contacts.begin(),
                            contacts.end(),
                            [&](const auto& contact) {
                                auto id = contact.find("id");
                                return id != contact.end() && id->second == uri;
                            })
               != contacts.end();
    };
    CPPUNIT_ASSERT(hasContact(bobId, aliceUri));
    CPPUNIT_ASSERT(hasContact(bobId, carlaUri));
    CPPUNIT_ASSERT(!hasContact(aliceId, carlaUri));
    CPPUNIT_ASSERT(!hasContact(carlaId, aliceUri));

    // Alice creates a swarm and invites Bob, then Bob invites Carla.
    bobData.requestReceived = false;
    auto convId = libjami::startConversation(aliceId);
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.conversationId == convId; }));

    carlaData.requestReceived = false;
    libjami::addConversationMember(bobId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.requestReceived; }));
    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.conversationId == convId; }));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return libjami::getConversationMembers(aliceId, convId).size() == 3
               && libjami::getConversationMembers(carlaId, convId).size() == 3;
    }));

    // Alice and Carla must still exchange messages after their common contact goes offline.
    Manager::instance().sendRegister(bobId, false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.stopped; }));

    auto hasMessage = [](const UserData& data, const std::string& body) {
        return std::find_if(data.messages.begin(),
                            data.messages.end(),
                            [&](const auto& message) {
                                auto value = message.body.find(CommitKey::BODY);
                                return value != message.body.end() && value->second == body;
                            })
               != data.messages.end();
    };
    libjami::sendMessage(aliceId, convId, "Message from Alice"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return hasMessage(carlaData, "Message from Alice"); }));

    libjami::sendMessage(carlaId, convId, "Message from Carla"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return hasMessage(aliceData, "Message from Carla"); }));
}

void
ConversationMembersEventTest::testRemoveInvitedMember()
{
    add_confirmed_contact(bobId, aliceId);
    add_confirmed_contact(carlaId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto bobUri = bobAccount->getUsername();
    auto carlaUri = carlaAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    // Add carla
    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.deviceAnnounced; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return carlaData.requestReceived && aliceMsgSize + 1 == aliceData.messages.size();
    }));
    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return !carlaData.conversationId.empty() && aliceMsgSize + 2 == aliceData.messages.size();
    }));

    // Invite Alice
    auto carlaMsgSize = carlaData.messages.size();
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceMsgSize + 3 == aliceData.messages.size() && carlaMsgSize + 1 == carlaData.messages.size()
               && bobData.requestReceived;
    }));
    auto members = libjami::getConversationMembers(aliceId, convId);
    CPPUNIT_ASSERT(members.size() == 3);
    members = libjami::getConversationMembers(carlaId, convId);
    CPPUNIT_ASSERT(members.size() == 3);

    // Now check that alice, has the only admin, can remove bob
    aliceMsgSize = aliceData.messages.size();
    carlaMsgSize = carlaData.messages.size();
    libjami::removeConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceMsgSize + 2 == aliceData.messages.size() && carlaMsgSize + 2 == carlaData.messages.size();
    }));
    members = libjami::getConversationMembers(aliceId, convId);
    auto bobBanned = false;
    for (auto& member : members) {
        if (member["uri"] == bobUri)
            bobBanned = member["role"] == "banned";
    }
    CPPUNIT_ASSERT(bobBanned);
    members = libjami::getConversationMembers(carlaId, convId);
    bobBanned = false;
    for (auto& member : members) {
        if (member["uri"] == bobUri)
            bobBanned = member["role"] == "banned";
    }
    CPPUNIT_ASSERT(bobBanned);

    // Check that Carla is still able to sync
    carlaMsgSize = carlaData.messages.size();
    libjami::sendMessage(aliceId, convId, "hi"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaMsgSize + 1 == carlaData.messages.size(); }));
}

void
ConversationMembersEventTest::testMemberBanNoBadFile()
{
    add_confirmed_contact(bobId, aliceId);
    add_confirmed_contact(carlaId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);

    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return carlaData.deviceAnnounced; }));
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        const auto requests = libjami::getConversationRequests(carlaId);
        return std::find_if(requests.begin(),
                            requests.end(),
                            [&](const auto& request) {
                                auto id = request.find("id");
                                return id != request.end() && id->second == convId;
                            })
               != requests.end();
    }));
    aliceMsgSize = aliceData.messages.size();
    auto bobMsgSize = bobData.messages.size();
    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceMsgSize + 1 == aliceData.messages.size() && bobMsgSize + 1 == bobData.messages.size();
    }));

    addFile(aliceAccount, convId, "BADFILE");
    libjami::removeConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.errorDetected; }));
}

void
ConversationMembersEventTest::testMemberTryToRemoveAdmin()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Now check that alice, has the only admin, can remove bob
    libjami::removeConversationMember(bobId, convId, aliceUri);
    auto members = libjami::getConversationMembers(aliceId, convId);
    CPPUNIT_ASSERT(members.size() == 2 && aliceMsgSize + 2 != aliceData.messages.size());
}

void
ConversationMembersEventTest::testBannedMemberCannotSendMessage()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    libjami::removeConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 3 == aliceData.messages.size(); }));
    auto members = libjami::getConversationMembers(aliceId, convId);

    auto bobBanned = false;
    for (auto& member : members) {
        if (member["uri"] == bobUri)
            bobBanned = member["role"] == "banned";
    }
    CPPUNIT_ASSERT(bobBanned);

    // Now check that alice doesn't receive a message from Bob
    libjami::sendMessage(bobId, convId, "hi"s, "");
    CPPUNIT_ASSERT(!cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 4 == aliceData.messages.size(); }));
}

void
ConversationMembersEventTest::testAdminCanReAddMember()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Now check that alice, has the only admin, can remove bob
    libjami::removeConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 3 == aliceData.messages.size(); }));

    auto members = libjami::getConversationMembers(aliceId, convId);

    auto bobBanned = false;
    for (auto& member : members) {
        if (member["uri"] == bobUri)
            bobBanned = member["role"] == "banned";
    }
    CPPUNIT_ASSERT(bobBanned);

    // Then check that bobUri can be re-added
    aliceMsgSize = aliceData.messages.size();
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 2 == aliceData.messages.size(); }));

    members = libjami::getConversationMembers(aliceId, convId);
    CPPUNIT_ASSERT(members.size() == 2);
}

void
ConversationMembersEventTest::testMemberCannotBanOther()
{
    add_confirmed_contact(bobId, aliceId);
    add_confirmed_contact(carlaId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);

    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return carlaData.deviceAnnounced; }));
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(
        cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty() && aliceData.members[bobUri] == 1; }));
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceData.members.find(carlaUri) != aliceData.members.end()
               && bobData.members.find(carlaUri) != bobData.members.end() && carlaData.requestReceived;
    }));
    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return !carlaData.conversationId.empty() && aliceData.members[carlaUri] == 1 && bobData.members[carlaUri] == 1;
    }));

    // Now Carla remove Bob as a member
    // remove from member & add into banned without voting for the ban
    simulateRemoval(carlaAccount, convId, bobUri);
    // Note: it may be possible that alice doesn't get the error if they got messages from bob (and bob rejects due to an error)
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.errorDetected || bobData.errorDetected; }));

    auto bobMsgSize = bobData.messages.size();
    libjami::sendMessage(aliceId, convId, "hi"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));
}

void
ConversationMembersEventTest::testMemberCannotUnBanOther()
{
    add_confirmed_contact(bobId, aliceId);
    add_confirmed_contact(carlaId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);

    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return carlaData.deviceAnnounced; }));
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.requestReceived; }));
    aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return !carlaData.conversationId.empty() && aliceData.members[carlaUri] == 1 && bobData.members[carlaUri] == 1;
    }));
    std::this_thread::sleep_for(3s); // Wait that carla finish the clone
    // Now check that alice, has the only admin, can remove bob
    libjami::removeConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(
        cv.wait_for(lk, 30s, [&]() { return aliceData.members[bobUri] == 3 && carlaData.members[bobUri] == 3; }));

    libjami::addConversationMember(carlaId, convId, bobUri);
    CPPUNIT_ASSERT(
        !cv.wait_for(lk, 10s, [&]() { return aliceData.members[bobUri] == 1 && carlaData.members[bobUri] == 1; }));
    auto members = libjami::getConversationMembers(aliceId, convId);
    auto bobBanned = false;
    for (auto& member : members) {
        if (member["uri"] == bobUri)
            bobBanned = member["role"] == "banned";
    }
    CPPUNIT_ASSERT(bobBanned);
}

void
ConversationMembersEventTest::testCheckAdminFakeAVoteIsDetected()
{
    add_confirmed_contact(bobId, aliceId);
    add_confirmed_contact(carlaId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);

    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return carlaData.deviceAnnounced; }));
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.requestReceived; }));
    aliceMsgSize = aliceData.messages.size();
    auto bobMsgSize = bobData.messages.size();
    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceMsgSize + 1 == aliceData.messages.size() && bobMsgSize + 1 == bobData.messages.size();
    }));

    // Now Alice remove Carla without a vote. Bob will not receive the message
    simulateRemoval(aliceAccount, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.errorDetected; }));
}

void
ConversationMembersEventTest::testAdminCannotKickThemselves()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto aliceUri = aliceAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);
    auto members = libjami::getConversationMembers(aliceId, convId);
    CPPUNIT_ASSERT(members.size() == 1);
    libjami::removeConversationMember(aliceId, convId, aliceUri);
    members = libjami::getConversationMembers(aliceId, convId);
    CPPUNIT_ASSERT(members.size() == 1);
}

void
ConversationMembersEventTest::testCommitUnauthorizedUser()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto bobUri = bobAccount->getUsername();

    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceMsgSize + 1 == aliceData.messages.size();
        ;
    }));

    // Assert that repository exists
    auto repoPath = fileutils::get_data_dir() / bobId / "conversations" / convId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(repoPath));

    // Add commit from invalid user
    auto message = CommitMessage::text("hi");
    commitInRepo(repoPath, carlaAccount, message.toString());

    libjami::sendMessage(bobId, convId, "hi"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.errorDetected; }));
}

void
ConversationMembersEventTest::testForgedDeviceCertificateRejected()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();

    auto convId = libjami::startConversation(aliceId);
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Bob mints a device certificate whose issuer DN is Alice's account (a public
    // string) but which is signed with a key Bob controls, and adds it to /devices.
    auto aliceAccountCert = aliceAccount->identity().second->issuer;
    CPPUNIT_ASSERT(aliceAccountCert);
    dht::crypto::Identity forgedIssuer {bobAccount->identity().first, aliceAccountCert};
    auto rogue = dht::crypto::generateIdentity("rogue", forgedIssuer, 2048);
    CPPUNIT_ASSERT_EQUAL(aliceUri, rogue.second->getIssuerUID());

    auto repoPath = fileutils::get_data_dir() / bobId / "conversations" / convId;
    addFile(bobAccount, convId, fmt::format("devices/{}.crt", rogue.second->getLongId()), rogue.second->toString(false));
    auto message = CommitMessage::text("I am Alice");
    CPPUNIT_ASSERT(!commitInRepo(repoPath, rogue, "rogue", message.toString()).empty());

    // Alice fetches the forged history when Bob announces a new commit.
    aliceMsgSize = aliceData.messages.size();
    libjami::sendMessage(bobId, convId, "trigger sync"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.errorDetected; }));
    CPPUNIT_ASSERT_EQUAL(aliceMsgSize, aliceData.messages.size());
}

void
ConversationMembersEventTest::testForgedMemberJoinRejected()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto bobUri = bobAccount->getUsername();
    auto carlaUri = carlaAccount->getUsername();

    auto convId = libjami::startConversation(aliceId);
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    // Carla is invited but offline: she never joins by herself.
    auto bobMsgSize = bobData.messages.size();
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobMsgSize + 1 == bobData.messages.size(); }));

    // Bob forges a join for Carla: her (public) account certificate as member
    // certificate, and a device certificate claiming her as issuer but signed by Bob.
    auto carlaAccountCert = carlaAccount->identity().second->issuer;
    CPPUNIT_ASSERT(carlaAccountCert);
    dht::crypto::Identity forgedIssuer {bobAccount->identity().first, carlaAccountCert};
    auto rogue = dht::crypto::generateIdentity("rogue", forgedIssuer, 2048);
    CPPUNIT_ASSERT_EQUAL(carlaUri, rogue.second->getIssuerUID());

    auto repoPath = fileutils::get_data_dir() / bobId / "conversations" / convId;
    dhtnet::fileutils::remove(repoPath / "invited" / carlaUri);
    addFile(bobAccount, convId, fmt::format("members/{}.crt", carlaUri), carlaAccountCert->toString(true));
    addFile(bobAccount, convId, fmt::format("devices/{}.crt", rogue.second->getLongId()), rogue.second->toString(false));
    addAll(bobAccount, convId);
    auto message = CommitMessage::member(CommitAction::JOIN, carlaUri);
    CPPUNIT_ASSERT(!commitInRepo(repoPath, rogue, "rogue", message.toString()).empty());

    libjami::sendMessage(bobId, convId, "trigger sync"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.errorDetected; }));
    // Carla must still be seen as invited only
    auto members = libjami::getConversationMembers(aliceId, convId);
    bool carlaFound = false;
    for (const auto& member : members)
        if (member.at("uri") == carlaUri) {
            carlaFound = true;
            CPPUNIT_ASSERT_EQUAL(std::string("invited"), member.at("role"));
        }
    CPPUNIT_ASSERT(carlaFound);
}

void
ConversationMembersEventTest::testMemberJoinsNoBadFile()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);
    auto convId = libjami::startConversation(aliceId);

    auto aliceMsgSize = aliceData.messages.size();
    aliceAccount->convModule()->addConversationMember(convId, dht::InfoHash(carlaUri), false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 5s, [&] { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Cp conversations & convInfo
    auto repoPathAlice = fileutils::get_data_dir() / aliceId / "conversations";
    auto repoPathCarla = fileutils::get_data_dir() / carlaId / "conversations";
    std::filesystem::copy(repoPathAlice, repoPathCarla, std::filesystem::copy_options::recursive);
    auto ciPathAlice = fileutils::get_data_dir() / aliceId / "convInfo";
    auto ciPathCarla = fileutils::get_data_dir() / carlaId / "convInfo";
    std::remove(ciPathCarla.c_str());
    std::filesystem::copy(ciPathAlice, ciPathCarla);

    // Accept for alice and makes different heads
    addFile(carlaAccount, convId, "BADFILE");
    // add /members + /devices
    auto cert = carlaAccount->identity().second;
    auto parentCert = cert->issuer;
    auto uri = parentCert->getId().toString();
    auto membersPath = repoPathCarla / convId / "members";
    auto devicesPath = repoPathCarla / convId / "devices";
    auto memberFile = membersPath / fmt::format("{}.crt", carlaUri);
    // Add members/uri.crt
    dhtnet::fileutils::recursive_mkdir(membersPath, 0700);
    dhtnet::fileutils::recursive_mkdir(devicesPath, 0700);
    std::ofstream file(memberFile, std::ios::trunc | std::ios::binary);
    file << parentCert->toString(true);
    file.close();
    auto invitedPath = repoPathCarla / convId / "invited" / carlaUri;
    dhtnet::fileutils::remove(invitedPath);
    auto devicePath = devicesPath / fmt::format("{}.crt", carlaAccount->currentDeviceId());
    file = std::ofstream(devicePath, std::ios::trunc | std::ios::binary);
    file << cert->toString(false);
    addAll(carlaAccount, convId);
    ConversationRepository repo(carlaAccount, convId);

    // Start Carla, should merge and all messages should be there
    carlaAccount->convModule()->loadConversations(); // Because of the copy
    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return carlaData.deviceAnnounced; }));

    libjami::sendMessage(carlaId, convId, "hi"s, "");

    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return aliceData.errorDetected; }));
}

void
ConversationMembersEventTest::testMemberAddedNoCertificate()
{
    add_confirmed_contact(aliceId, carlaId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);
    auto convId = libjami::startConversation(aliceId);

    auto aliceMsgSize = aliceData.messages.size();
    aliceAccount->convModule()->addConversationMember(convId, dht::InfoHash(carlaUri), false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 5s, [&] { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Cp conversations & convInfo
    auto repoPathAlice = fileutils::get_data_dir() / aliceId / "conversations" / convId;
    auto repoPathCarla = fileutils::get_data_dir() / carlaId / "conversations" / convId;
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return std::filesystem::is_directory(repoPathAlice); }));
    std::filesystem::create_directories(repoPathCarla.parent_path());
    std::filesystem::copy(repoPathAlice, repoPathCarla, std::filesystem::copy_options::recursive);
    auto ciPathAlice = fileutils::get_data_dir() / aliceId / "convInfo";
    auto ciPathCarla = fileutils::get_data_dir() / carlaId / "convInfo";
    std::remove(ciPathCarla.c_str());
    std::filesystem::copy(ciPathAlice, ciPathCarla);

    // Remove invite but do not add member certificate
    std::string invitedPath = repoPathCarla / "invited";
    dhtnet::fileutils::remove(fileutils::getFullPath(invitedPath, carlaUri));

    auto message = CommitMessage::member(CommitAction::JOIN, carlaUri);
    ConversationRepository cr(carlaAccount, convId);
    cr.commitMessage(message.toString(), false);

    // Start Carla, should merge and all messages should be there
    carlaAccount->convModule()->loadConversations(); // Because of the copy
    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return carlaData.deviceAnnounced; }));

    libjami::sendMessage(carlaId, convId, "hi"s, "");

    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return aliceData.errorDetected; }));
}

void
ConversationMembersEventTest::testMemberJoinsInviteRemoved()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto carlaUri = carlaAccount->getUsername();
    aliceAccount->trackBuddyPresence(carlaUri, true);
    auto convId = libjami::startConversation(aliceId);

    auto aliceMsgSize = aliceData.messages.size();
    aliceAccount->convModule()->addConversationMember(convId, dht::InfoHash(carlaUri), false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 5s, [&] { return aliceMsgSize + 1 == aliceData.messages.size(); }));

    // Cp conversations & convInfo
    auto repoPathAlice = fileutils::get_data_dir() / aliceId / "conversations";
    auto repoPathCarla = fileutils::get_data_dir() / carlaId / "conversations";
    std::filesystem::copy(repoPathAlice, repoPathCarla, std::filesystem::copy_options::recursive);
    auto ciPathAlice = fileutils::get_data_dir() / aliceId / "convInfo";
    auto ciPathCarla = fileutils::get_data_dir() / carlaId / "convInfo";
    std::remove(ciPathCarla.c_str());
    std::filesystem::copy(ciPathAlice, ciPathCarla);

    // add /members + /devices
    auto cert = carlaAccount->identity().second;
    auto parentCert = cert->issuer;
    auto uri = parentCert->getId().toString();
    auto membersPath = repoPathCarla / convId / "members";
    auto devicesPath = repoPathCarla / convId / "devices";
    auto memberFile = membersPath / fmt::format("{}.crt", carlaUri);
    // Add members/uri.crt
    dhtnet::fileutils::recursive_mkdir(membersPath, 0700);
    dhtnet::fileutils::recursive_mkdir(devicesPath, 0700);
    std::ofstream file(memberFile, std::ios::trunc | std::ios::binary);
    file << parentCert->toString(true);
    file.close();
    auto devicePath = devicesPath / fmt::format("{}.crt", carlaAccount->currentDeviceId());
    file = std::ofstream(devicePath, std::ios::trunc | std::ios::binary);
    file << cert->toString(false);
    addAll(carlaAccount, convId);
    auto message = CommitMessage::member(CommitAction::JOIN, carlaUri);
    commit(carlaAccount, convId, message);

    // Start Carla, should merge and all messages should be there
    carlaAccount->convModule()->loadConversations(); // Because of the copy
    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return carlaData.deviceAnnounced; }));

    libjami::sendMessage(carlaId, convId, "hi"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return aliceData.errorDetected; }));
}

void
ConversationMembersEventTest::testFailAddMemberInOneToOne()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto bobUri = bobAccount->getUsername();
    auto carlaUri = carlaAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 5s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::addConversationMember(aliceId, aliceData.conversationId, carlaUri);
    CPPUNIT_ASSERT(!cv.wait_for(lk, 5s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
}

void
ConversationMembersEventTest::testOneToOneFetchWithNewMemberRefused()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    auto carlaUri = carlaAccount->getUsername();

    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceMsgSize + 1 == aliceData.messages.size();
        ;
    }));

    // NOTE: Add certificate because no DHT lookup
    aliceAccount->certStore().pinCertificate(carlaAccount->identity().second);
    generateFakeInvite(aliceAccount, aliceData.conversationId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.errorDetected; }));
}

void
ConversationMembersEventTest::testConversationMemberEvent()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    // Assert that repository exists
    auto repoPath = fileutils::get_data_dir() / aliceId / "conversations" / convId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(repoPath));
    // Check created files
    auto bobInvited = repoPath / "invited" / bobUri;
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(bobInvited));
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bobData.conversationId.empty(); }));
    auto clonedPath = fileutils::get_data_dir() / bobId / "conversations" / convId;
    CPPUNIT_ASSERT(std::filesystem::is_directory(clonedPath));
    bobInvited = clonedPath / "invited" / bobUri;
    CPPUNIT_ASSERT(!std::filesystem::is_regular_file(bobInvited));
    auto bobMember = clonedPath / "members" / (bobUri + ".crt");
    CPPUNIT_ASSERT(std::filesystem::is_regular_file(bobMember));
}

void
ConversationMembersEventTest::testGetConversationsMembersWhileSyncing()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto aliceUri = aliceAccount->getUsername();
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));

    Manager::instance().sendRegister(aliceId, false); // This avoid to sync immediately
    CPPUNIT_ASSERT(bobAccount->acceptTrustRequest(aliceUri));

    auto members = libjami::getConversationMembers(bobId, aliceData.conversationId);
    CPPUNIT_ASSERT(
        std::find_if(members.begin(), members.end(), [&](auto memberInfo) { return memberInfo["uri"] == aliceUri; })
        != members.end());
    CPPUNIT_ASSERT(
        std::find_if(members.begin(), members.end(), [&](auto memberInfo) { return memberInfo["uri"] == bobUri; })
        != members.end());
}

void
ConversationMembersEventTest::testGetConversationMembersWithSelfOneOne()
{
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto aliceUri = aliceAccount->getUsername();
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    std::string convId = "";
    confHandlers.insert(libjami::exportable_callback<libjami::ConversationSignal::ConversationReady>(
        [&](const std::string& accountId, const std::string& conversationId) {
            if (accountId == aliceId)
                convId = conversationId;
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);
    aliceAccount->addContact(aliceUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 5s, [&]() { return !convId.empty(); }));

    auto members = libjami::getConversationMembers(aliceId, convId);
    CPPUNIT_ASSERT(members.size() == 1);
    CPPUNIT_ASSERT(members[0]["uri"] == aliceUri);
}

void
ConversationMembersEventTest::testRemoveRequestBannedMultiDevices()
{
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

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bob2Data.deviceAnnounced; }));

    // Alice adds bob
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived && bob2Data.requestReceived; }));
    CPPUNIT_ASSERT(libjami::getConversationRequests(bob2Id).size() == 1);

    // Bob bans alice, should update bob2
    bobAccount->removeContact(aliceUri, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bob2Data.contactRemoved; }));
    CPPUNIT_ASSERT(libjami::getConversationRequests(bob2Id).size() == 0);
}

void
ConversationMembersEventTest::testBanUnbanMultiDevice()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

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

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bob2Data.deviceAnnounced; }));

    if (!bobData.registered) {
        Manager::instance().sendRegister(bobId, true);
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.registered; }));
    }

    if (!bobData.deviceAnnounced) {
        CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.deviceAnnounced; }));
    }

    // Alice adds bob
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived && bob2Data.requestReceived; }));

    // Alice kick Bob while invited
    auto aliceMsgSize = aliceData.messages.size();
    libjami::removeConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 2 == aliceData.messages.size(); }));

    // Alice re-add Bob while invited
    aliceMsgSize = aliceData.messages.size();
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 2 == aliceData.messages.size(); }));

    // bob accepts
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.conversationId == aliceData.conversationId
               && bob2Data.conversationId == aliceData.conversationId;
    }));
}

void
ConversationMembersEventTest::testBanUnbanGotFirstConv()
{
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

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bob2Data.deviceAnnounced; }));

    // Alice adds bob
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived && bob2Data.requestReceived; }));
    CPPUNIT_ASSERT(libjami::getConversationRequests(bob2Id).size() == 1);

    // Accepts requests
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, aliceData.conversationId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return !bobData.conversationId.empty() && !bob2Data.conversationId.empty()
               && aliceMsgSize + 1 == aliceData.messages.size();
    }));
    bobAccount->removeContact(aliceUri, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.contactRemoved && bob2Data.contactRemoved; }));

    // Alice sends messages, bob & bob2 should not get it!
    aliceMsgSize = aliceData.messages.size();
    libjami::sendMessage(aliceId, aliceData.conversationId, "hi"s, "");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize != aliceData.messages.size(); }));
    auto msgId = aliceData.messages.rbegin()->id;
    auto getMessage = [](const auto& data, const auto& mid) -> bool {
        return std::find_if(data.messages.begin(), data.messages.end(), [&](auto& msg) { return msg.id == mid; })
               != data.messages.end();
    };
    // Connection MUST fail
    CPPUNIT_ASSERT(!cv.wait_for(lk, 20s, [&]() { return getMessage(bobData, msgId) && getMessage(bob2Data, msgId); }));

    // Bobs re-add Alice
    bobData.contactAdded = false;
    bob2Data.contactAdded = false;
    bobAccount->addContact(aliceUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return bobData.contactAdded && bob2Data.contactAdded && bobData.conversationId == bob2Data.conversationId
               && bobData.conversationId == aliceData.conversationId;
    }));
}

void
ConversationMembersEventTest::testBanHostWhileHosting()
{
    add_confirmed_contact(bobId, aliceId);
    connectSignals();

    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();
    auto convId = libjami::startConversation(aliceId);

    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        const auto members = libjami::getConversationMembers(aliceId, convId);
        return std::find_if(members.begin(),
                            members.end(),
                            [&](const auto& member) {
                                auto uri = member.find("uri");
                                auto role = member.find("role");
                                return uri != member.end() && uri->second == bobUri && role != member.end()
                                       && role->second == "member";
                            })
               != members.end();
    }));

    // Now, Bob starts a call
    libjami::placeCallWithMedia(bobId, "swarm:" + convId, {});

    // get active calls = 1
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return libjami::getActiveCalls(aliceId, convId).size() == 1; }));

    // Now check that alice, has the only admin, can remove bob
    aliceMsgSize = aliceData.messages.size();
    libjami::removeConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 2 == aliceData.messages.size(); }));
    auto members = libjami::getConversationMembers(aliceId, convId);
    auto bobBanned = false;
    for (auto& member : members) {
        if (member["uri"] == bobUri)
            bobBanned = member["role"] == "banned";
    }
    CPPUNIT_ASSERT(bobBanned);
}

void
ConversationMembersEventTest::testAddContactTwice()
{
    connectSignals();
    std::cout << "\nRunning test: " << __func__ << std::endl;

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto bobUri = bobAccount->getUsername();

    // Add contact
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() { return bobData.requestReceived; }));
    auto oldConversationId = aliceData.conversationId;
    CPPUNIT_ASSERT(!oldConversationId.empty());

    // Check that the trust request's data is correct
    auto bobTrustRequests = bobAccount->getTrustRequests();
    CPPUNIT_ASSERT(bobTrustRequests.size() == 1);
    auto request = bobTrustRequests[0];
    CPPUNIT_ASSERT(request["from"] == aliceUri);
    CPPUNIT_ASSERT(request["conversationId"] == oldConversationId);

    // Remove and re-add contact
    aliceAccount->removeContact(bobUri, false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() { return aliceData.removed; }));
    // wait that connections are closed.
    std::this_thread::sleep_for(10s);
    bobData.requestReceived = false;
    aliceAccount->addContact(bobUri);
    aliceAccount->sendTrustRequest(bobUri, {});
    CPPUNIT_ASSERT(cv.wait_for(lk, 10s, [&]() { return bobData.requestRemoved && bobData.requestReceived; }));
    auto newConversationId = aliceData.conversationId;
    CPPUNIT_ASSERT(!newConversationId.empty());
    CPPUNIT_ASSERT(newConversationId != oldConversationId);

    // Check that the trust request's data was correctly
    // updated when we received the second request
    bobTrustRequests = bobAccount->getTrustRequests();
    CPPUNIT_ASSERT(bobTrustRequests.size() == 1);
    request = bobTrustRequests[0];
    CPPUNIT_ASSERT(request["from"] == aliceUri);
    CPPUNIT_ASSERT(request["conversationId"] == newConversationId);
}

void
ConversationMembersEventTest::testBanFromNewDevice()
{
    add_confirmed_contact(aliceId, bobId);
    add_confirmed_contact(carlaId, bobId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);
    auto carlaAccount = Manager::instance().getAccount<JamiAccount>(carlaId);
    auto aliceUri = aliceAccount->getUsername();
    auto bobUri = bobAccount->getUsername();
    auto carlaUri = carlaAccount->getUsername();

    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return carlaData.deviceAnnounced; }));

    auto convId = libjami::startConversation(bobId);

    libjami::addConversationMember(bobId, convId, aliceUri);
    libjami::addConversationMember(bobId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return carlaData.requestReceived; }));

    libjami::acceptConversationRequest(carlaId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !carlaData.conversationId.empty(); }));

    Manager::instance().sendRegister(carlaId, false);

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

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bob2Data.deviceAnnounced; }));
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return !bob2Data.conversationId.empty(); }));

    auto bobMsgSize = bobData.messages.size();
    libjami::removeConversationMember(bob2Id, convId, aliceUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.messages.size() == bobMsgSize + 2 /* vote + ban */; }));

    Manager::instance().sendRegister(bob2Id, false);
    auto carlaMsgSize = carlaData.messages.size();
    Manager::instance().sendRegister(carlaId, true);
    // Should sync!
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.messages.size() > carlaMsgSize; }));
}

std::string
ConversationMembersEventTest::startGroupWithBobAndCarla()
{
    add_confirmed_contact(bobId, aliceId);
    add_confirmed_contact(carlaId, aliceId);
    connectSignals();

    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bobUri = Manager::instance().getAccount<JamiAccount>(bobId)->getUsername();
    auto carlaUri = Manager::instance().getAccount<JamiAccount>(carlaId)->getUsername();
    auto convId = libjami::startConversation(aliceId);
    aliceAccount->trackBuddyPresence(carlaUri, true);

    Manager::instance().sendRegister(carlaId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&] { return carlaData.deviceAnnounced; }));
    libjami::addConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.requestReceived; }));
    auto aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(bobId, convId);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceMsgSize + 1 == aliceData.messages.size(); }));
    libjami::addConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return carlaData.requestReceived; }));
    aliceMsgSize = aliceData.messages.size();
    libjami::acceptConversationRequest(carlaId, convId);
    // Another message may reach Bob first, so wait for Carla's join itself
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceMsgSize + 1 == aliceData.messages.size()
               && bobData.members[carlaUri] == int(libjami::MemberEvent::JOIN);
    }));
    return convId;
}

void
ConversationMembersEventTest::promoteBob(const std::string& convId)
{
    auto bobUri = Manager::instance().getAccount<JamiAccount>(bobId)->getUsername();
    // One admin is all admins, so Alice's vote alone decides
    libjami::promoteConversationMember(aliceId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceData.members[bobUri] == 5 && bobData.members[bobUri] == 5 && carlaData.members[bobUri] == 5;
    }));
}

void
ConversationMembersEventTest::testPromoteMember()
{
    auto convId = startGroupWithBobAndCarla();
    auto bobUri = Manager::instance().getAccount<JamiAccount>(bobId)->getUsername();
    CPPUNIT_ASSERT(!hasPermission(bobId, convId, "changeMemberRole"));

    promoteBob(convId);
    CPPUNIT_ASSERT_EQUAL(std::string("admin"), roleOf(carlaId, convId, bobUri));
    CPPUNIT_ASSERT_EQUAL(std::string("admin"), roleOf(bobId, convId, bobUri));
    CPPUNIT_ASSERT(hasPermission(bobId, convId, "changeMemberRole"));
    CPPUNIT_ASSERT(hasPermission(bobId, convId, "changeApprovalThreshold"));
    CPPUNIT_ASSERT(libjami::getConversationVotes(aliceId, convId).empty());
    CPPUNIT_ASSERT(!aliceData.errorDetected && !bobData.errorDetected && !carlaData.errorDetected);
}

void
ConversationMembersEventTest::testBanNeedsMajorityWithTwoAdmins()
{
    auto convId = startGroupWithBobAndCarla();
    auto bobUri = Manager::instance().getAccount<JamiAccount>(bobId)->getUsername();
    auto carlaUri = Manager::instance().getAccount<JamiAccount>(carlaId)->getUsername();
    promoteBob(convId);

    // More than half of two admins is both of them, so Bob's vote stays pending
    auto aliceVotes = countCommits(aliceData, "vote");
    libjami::removeConversationMember(bobId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return countCommits(aliceData, "vote") == aliceVotes + 1; }));
    auto votes = libjami::getConversationVotes(aliceId, convId);
    CPPUNIT_ASSERT_EQUAL(std::size_t(1), votes.size());
    CPPUNIT_ASSERT_EQUAL(std::string("ban"), votes[0]["action"]);
    CPPUNIT_ASSERT_EQUAL(std::string("members"), votes[0]["type"]);
    CPPUNIT_ASSERT_EQUAL(carlaUri, votes[0]["target"]);
    CPPUNIT_ASSERT_EQUAL(bobUri, votes[0]["voters"]);
    CPPUNIT_ASSERT_EQUAL(std::string("2"), votes[0]["required"]);
    CPPUNIT_ASSERT_EQUAL(std::string("member"), roleOf(aliceId, convId, carlaUri));

    // Alice's vote completes it
    libjami::removeConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(
        cv.wait_for(lk, 30s, [&]() { return aliceData.members[carlaUri] == 3 && bobData.members[carlaUri] == 3; }));
    CPPUNIT_ASSERT(libjami::getConversationVotes(aliceId, convId).empty());
    CPPUNIT_ASSERT(!aliceData.errorDetected && !bobData.errorDetected);
}

void
ConversationMembersEventTest::testDemoteWithThreeAdmins()
{
    auto convId = startGroupWithBobAndCarla();
    auto carlaUri = Manager::instance().getAccount<JamiAccount>(carlaId)->getUsername();
    promoteBob(convId);

    // With two admins, Carla's promotion needs both votes
    auto bobVotes = countCommits(bobData, "vote");
    libjami::promoteConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return countCommits(bobData, "vote") == bobVotes + 1; }));
    CPPUNIT_ASSERT_EQUAL(std::string("member"), roleOf(bobId, convId, carlaUri));
    libjami::promoteConversationMember(bobId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceData.members[carlaUri] == 5 && bobData.members[carlaUri] == 5 && carlaData.members[carlaUri] == 5;
    }));

    // With three admins, two votes demote Carla
    bobVotes = countCommits(bobData, "vote");
    libjami::demoteConversationMember(aliceId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return countCommits(bobData, "vote") == bobVotes + 1; }));
    CPPUNIT_ASSERT_EQUAL(std::string("admin"), roleOf(bobId, convId, carlaUri));
    libjami::demoteConversationMember(bobId, convId, carlaUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceData.members[carlaUri] == 6 && bobData.members[carlaUri] == 6 && carlaData.members[carlaUri] == 6;
    }));
    CPPUNIT_ASSERT_EQUAL(std::string("member"), roleOf(carlaId, convId, carlaUri));
    CPPUNIT_ASSERT(!hasPermission(carlaId, convId, "changeMemberRole"));
    CPPUNIT_ASSERT(!aliceData.errorDetected && !bobData.errorDetected && !carlaData.errorDetected);
}

void
ConversationMembersEventTest::testStepDown()
{
    auto convId = startGroupWithBobAndCarla();
    auto bobUri = Manager::instance().getAccount<JamiAccount>(bobId)->getUsername();
    promoteBob(convId);

    // Stepping down needs no vote, even with the threshold at both admins
    libjami::demoteConversationMember(bobId, convId, bobUri);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceData.members[bobUri] == 6 && bobData.members[bobUri] == 6 && carlaData.members[bobUri] == 6;
    }));
    CPPUNIT_ASSERT_EQUAL(std::string("member"), roleOf(aliceId, convId, bobUri));
    CPPUNIT_ASSERT(!hasPermission(bobId, convId, "changeMemberRole"));
    CPPUNIT_ASSERT(!aliceData.errorDetected && !carlaData.errorDetected);
}

void
ConversationMembersEventTest::testCannotDemoteLastAdmin()
{
    connectSignals();

    auto aliceUri = Manager::instance().getAccount<JamiAccount>(aliceId)->getUsername();
    auto convId = libjami::startConversation(aliceId);
    auto aliceMsgSize = aliceData.messages.size();
    libjami::demoteConversationMember(aliceId, convId, aliceUri);
    CPPUNIT_ASSERT(!cv.wait_for(lk, 5s, [&]() { return aliceData.messages.size() > aliceMsgSize; }));
    CPPUNIT_ASSERT_EQUAL(std::string("admin"), roleOf(aliceId, convId, aliceUri));
}

void
ConversationMembersEventTest::testMemberCannotPromote()
{
    auto convId = startGroupWithBobAndCarla();
    auto bobUri = Manager::instance().getAccount<JamiAccount>(bobId)->getUsername();
    auto carlaUri = Manager::instance().getAccount<JamiAccount>(carlaId)->getUsername();

    auto bobMsgSize = bobData.messages.size();
    libjami::promoteConversationMember(bobId, convId, carlaUri);
    libjami::promoteConversationMember(bobId, convId, bobUri);
    libjami::setConversationApprovalThreshold(bobId, convId, "percent/1");
    CPPUNIT_ASSERT(!cv.wait_for(lk, 10s, [&]() { return bobData.messages.size() > bobMsgSize; }));
    CPPUNIT_ASSERT_EQUAL(std::string("member"), roleOf(aliceId, convId, bobUri));
    CPPUNIT_ASSERT_EQUAL(std::string("member"), roleOf(aliceId, convId, carlaUri));
    CPPUNIT_ASSERT(libjami::getConversationVotes(bobId, convId).empty());
}

void
ConversationMembersEventTest::testSetApprovalThreshold()
{
    auto convId = startGroupWithBobAndCarla();
    auto carlaUri = Manager::instance().getAccount<JamiAccount>(carlaId)->getUsername();
    CPPUNIT_ASSERT_EQUAL(std::string("percent/50"), libjami::conversationInfos(carlaId, convId)["approvalThreshold"]);
    promoteBob(convId);

    // Invalid tokens are refused before any vote
    auto aliceMsgSize = aliceData.messages.size();
    libjami::setConversationApprovalThreshold(aliceId, convId, "count/1");
    libjami::setConversationApprovalThreshold(aliceId, convId, "percent/050");
    CPPUNIT_ASSERT(!cv.wait_for(lk, 5s, [&]() { return aliceData.messages.size() > aliceMsgSize; }));

    // The current threshold, more than half of two admins, needs both votes
    auto bobVotes = countCommits(bobData, "vote");
    libjami::setConversationApprovalThreshold(aliceId, convId, "percent/1");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return countCommits(bobData, "vote") == bobVotes + 1; }));
    auto votes = libjami::getConversationVotes(bobId, convId);
    CPPUNIT_ASSERT_EQUAL(std::size_t(1), votes.size());
    CPPUNIT_ASSERT_EQUAL(std::string("approval"), votes[0]["action"]);
    CPPUNIT_ASSERT_EQUAL(std::string("percent/1"), votes[0]["target"]);
    CPPUNIT_ASSERT_EQUAL(std::string("percent/50"), libjami::conversationInfos(bobId, convId)["approvalThreshold"]);

    libjami::setConversationApprovalThreshold(bobId, convId, "percent/1");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceData.profile["approvalThreshold"] == "percent/1"
               && bobData.profile["approvalThreshold"] == "percent/1"
               && carlaData.profile["approvalThreshold"] == "percent/1";
    }));
    CPPUNIT_ASSERT_EQUAL(std::string("percent/1"), libjami::conversationInfos(carlaId, convId)["approvalThreshold"]);
    CPPUNIT_ASSERT(libjami::getConversationVotes(aliceId, convId).empty());

    // Now one admin decides alone
    libjami::removeConversationMember(bobId, convId, carlaUri);
    CPPUNIT_ASSERT(
        cv.wait_for(lk, 30s, [&]() { return aliceData.members[carlaUri] == 3 && bobData.members[carlaUri] == 3; }));
    CPPUNIT_ASSERT(!aliceData.errorDetected && !bobData.errorDetected);
}

void
ConversationMembersEventTest::testConcurrentApprovalChangesMerge()
{
    auto convId = startGroupWithBobAndCarla();
    promoteBob(convId);

    // Both admins agree on percent/1, so each can change the threshold alone afterwards
    auto bobVotes = countCommits(bobData, "vote");
    libjami::setConversationApprovalThreshold(aliceId, convId, "percent/1");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return countCommits(bobData, "vote") == bobVotes + 1; }));
    libjami::setConversationApprovalThreshold(bobId, convId, "percent/1");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() {
        return aliceData.profile["approvalThreshold"] == "percent/1"
               && bobData.profile["approvalThreshold"] == "percent/1";
    }));

    // While Bob is offline, both set a different threshold
    Manager::instance().sendRegister(bobId, false);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.stopped; }));
    libjami::setConversationApprovalThreshold(aliceId, convId, "percent/66");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return aliceData.profile["approvalThreshold"] == "percent/66"; }));
    libjami::setConversationApprovalThreshold(bobId, convId, "percent/100");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.profile["approvalThreshold"] == "percent/100"; }));

    // Once Bob is back, the merge resolves the conflict the same way on both sides
    bobData.deviceAnnounced = false;
    Manager::instance().sendRegister(bobId, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() { return bobData.deviceAnnounced; }));
    libjami::sendMessage(bobId, convId, "back"s, "");
    std::string aliceThreshold, bobThreshold;
    CPPUNIT_ASSERT(cv.wait_for(lk, 60s, [&]() {
        aliceThreshold = libjami::conversationInfos(aliceId, convId)["approvalThreshold"];
        bobThreshold = libjami::conversationInfos(bobId, convId)["approvalThreshold"];
        return aliceThreshold == bobThreshold;
    }));
    CPPUNIT_ASSERT(aliceThreshold == "percent/66" || aliceThreshold == "percent/100");
    CPPUNIT_ASSERT(!aliceData.errorDetected && !bobData.errorDetected);
}

void
ConversationMembersEventTest::testFakeRoleChangeIsDetected()
{
    auto convId = startGroupWithBobAndCarla();
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto carlaUri = Manager::instance().getAccount<JamiAccount>(carlaId)->getUsername();

    // Alice promotes Carla without a vote. Bob will not accept it
    simulateRoleChange(aliceAccount, convId, carlaUri, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.errorDetected; }));
    CPPUNIT_ASSERT_EQUAL(std::string("member"), roleOf(bobId, convId, carlaUri));
}

void
ConversationMembersEventTest::testFakeApprovalChangeIsDetected()
{
    auto convId = startGroupWithBobAndCarla();
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);

    // Alice stores a threshold without a vote. Bob will not accept it
    simulateApprovalChange(aliceAccount, convId, "percent/1");
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&]() { return bobData.errorDetected; }));
    CPPUNIT_ASSERT_EQUAL(std::string("percent/50"), libjami::conversationInfos(bobId, convId)["approvalThreshold"]);
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::ConversationMembersEventTest::name())

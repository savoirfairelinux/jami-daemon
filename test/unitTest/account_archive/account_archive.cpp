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

#include "manager.h"
#include "jamidht/conversationrepository.h"
#include "jamidht/gitserver.h"
#include "jamidht/jamiaccount.h"
#include "jamidht/accountarchive.h"
#include "jamidht/archive_account_manager.h"
#include "jamidht/sync_module.h"
#include "json_utils.h"
#include "../../test_runner.h"
#include "archiver.h"
#include "base64.h"
#include "jami.h"
#include "fileutils.h"
#include "account_const.h"
#include "account_schema.h"
#include "common.h"

#include <dhtnet/connectionmanager.h>
#include <dhtnet/channel_socket.h>

#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <git2.h>
#include <algorithm>
#include <condition_variable>
#include <functional>
#include <optional>
#include <string>
#include <fstream>
#include <streambuf>
#include <filesystem>
#include <thread>

using namespace std::string_literals;
using namespace std::literals::chrono_literals;
using namespace libjami::Account;

namespace jami {
namespace test {

class AccountArchiveTest : public CppUnit::TestFixture
{
public:
    AccountArchiveTest()
    {
        // Init daemon
        libjami::init(libjami::InitFlag(libjami::LIBJAMI_FLAG_DEBUG | libjami::LIBJAMI_FLAG_CONSOLE_LOG));
        if (not Manager::instance().initialized)
            CPPUNIT_ASSERT(libjami::start("dring-sample.yml"));
    }
    ~AccountArchiveTest() { libjami::fini(); }
    static std::string name() { return "AccountArchive"; }
    void setUp();
    void tearDown();

    std::string aliceId;
    std::string bobId;
    std::string bob2Id;

    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    std::mutex mtx;
    std::unique_lock<std::mutex> lk {mtx};
    std::condition_variable cv;
    bool aliceReady = false;

private:
    class SyncSocket : public dhtnet::ChannelSocket
    {
    public:
        SyncSocket()
            : ChannelSocket({}, "sync", 1)
        {}
        void setOnRecv(RecvCb&& cb) override { receive = std::move(cb); }
        std::size_t write(const ValueType* data, std::size_t length, std::error_code& ec) override
        {
            if (onWrite)
                onWrite(data, length);
            ec.clear();
            return length;
        }
        std::function<void(const ValueType*, std::size_t)> onWrite;
        RecvCb receive;
    };

    libjami::MetadataMap readMetadata(const std::string& accountId)
    {
        libjami::MetadataMap result;
        CPPUNIT_ASSERT(libjami::getAccountMetadata(accountId, result));
        return result;
    }

    void testExportImportNoPassword();
    void testExportImportNoPasswordDoubleGunzip();
    void testExportImportPassword();
    void testExportImportPasswordDoubleGunzip();
    // void testExportDht();
    // void testExportDhtWrongPassword();
    void testChangePassword();
    void testChangeDhtPort();
    void testAccountMetadataArchive();
    void testAccountMetadataArchiveReadFailure();
    void testAccountMetadataSync();
    void testAccountMetadataOnlySync();
    void testAccountMetadataFailureDoesNotBlockSync();
    void testAccountMetadataUpdatesStayConnectedOnly();
    void testContactMetadataSync();
    void testContactMetadataArchive();
    void testSetContactsTrustStatus();
    void testReceivedContactEvents();
    void testSyncedRemovalKeepsNewerRequests();

    CPPUNIT_TEST_SUITE(AccountArchiveTest);
    CPPUNIT_TEST(testExportImportNoPassword);
    CPPUNIT_TEST(testExportImportNoPasswordDoubleGunzip);
    CPPUNIT_TEST(testExportImportPassword);
    CPPUNIT_TEST(testExportImportPasswordDoubleGunzip);
    // CPPUNIT_TEST(testExportDht);
    // CPPUNIT_TEST(testExportDhtWrongPassword);
    CPPUNIT_TEST(testChangePassword);
    CPPUNIT_TEST(testChangeDhtPort);
    CPPUNIT_TEST(testAccountMetadataArchive);
    CPPUNIT_TEST(testAccountMetadataArchiveReadFailure);
    CPPUNIT_TEST(testAccountMetadataSync);
    CPPUNIT_TEST(testAccountMetadataOnlySync);
    CPPUNIT_TEST(testAccountMetadataFailureDoesNotBlockSync);
    CPPUNIT_TEST(testAccountMetadataUpdatesStayConnectedOnly);
    CPPUNIT_TEST(testContactMetadataSync);
    CPPUNIT_TEST(testContactMetadataArchive);
    CPPUNIT_TEST(testSetContactsTrustStatus);
    CPPUNIT_TEST(testReceivedContactEvents);
    CPPUNIT_TEST(testSyncedRemovalKeepsNewerRequests);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(AccountArchiveTest, AccountArchiveTest::name());

void
AccountArchiveTest::testContactMetadataSync()
{
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto manager = alice->accountManager();
    const dht::InfoHash peer(std::string(40, 'c'));
    Contact contact;
    contact.added = nowMs();
    manager->getInfo()->contacts->setContacts({{peer, contact}});
    auto notifications = std::make_shared<std::vector<Metadata::Values>>();
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::ContactMetadataChanged>(
        [notifications, id = aliceId, uri = peer.toString()](const std::string& accountId,
                                                             const std::string& contactId,
                                                             const Metadata::Values& values) {
            if (accountId == id && contactId == uri)
                notifications->push_back(values);
        }));
    libjami::registerSignalHandlers(confHandlers);
    auto* sync = alice->syncModule();
    cv.wait_for(lk, 2s, [] { return false; });
    const auto version = sync->currentVersion();
    const DeviceId disconnected(std::string(64, 'a'));
    sync->markSynced(disconnected, version);
    struct Sent
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool received {false};
    };
    auto sent = std::make_shared<Sent>();
    auto socket = std::make_shared<SyncSocket>();
    socket->onWrite = [sent, peer](const auto* data, std::size_t length) {
        const auto msg = msgpack::unpack(reinterpret_cast<const char*>(data), length).get().as<SyncMsg>();
        // Incremental update: only the changed contact. Full-state pushes also list devices.
        if (msg.ds.peers.size() == 1 && msg.ds.peers.contains(peer) && msg.ds.devices.empty()) {
            CPPUNIT_ASSERT(!msg.affectsList());
            CPPUNIT_ASSERT(msg.ds.date != 0);
            std::lock_guard lock(sent->mutex);
            sent->received = true;
            sent->cv.notify_one();
        }
    };
    sync->cacheSyncConnection(std::shared_ptr<dhtnet::ChannelSocket>(socket),
                              alice->getUsername(),
                              DeviceId(std::string(64, 'b')));
    lk.unlock();
    const libjami::MetadataMap local {{"label", {0x80, 0, 0xff}}, {"empty", {}}};
    CPPUNIT_ASSERT(libjami::setContactMetadata(aliceId, peer.toString(), local));
    {
        std::unique_lock lock(sent->mutex);
        CPPUNIT_ASSERT(sent->cv.wait_for(lock, 30s, [&] { return sent->received; }));
    }
    CPPUNIT_ASSERT_EQUAL(size_t(1), notifications->size());
    CPPUNIT_ASSERT(notifications->back() == local);
    CPPUNIT_ASSERT(libjami::setContactMetadata(aliceId, peer.toString(), {{"label", local.at("label")}}));
    CPPUNIT_ASSERT_EQUAL(size_t(1), notifications->size());
    auto full = manager->getSyncData();
    CPPUNIT_ASSERT(!full.peers.at(peer).metadata.entries.empty());
    DeviceSync incoming;
    incoming.date = 1;
    incoming.peers[peer] = full.peers.at(peer);
    auto& entry = incoming.peers[peer].metadata.entries.at("label");
    ++entry.timestampMs;
    const std::vector<uint8_t> remoteLabel {0x81, 0, 0xff};
    entry.value = remoteLabel;
    manager->onSyncData(std::move(incoming), disconnected);
    CPPUNIT_ASSERT_EQUAL(size_t(2), notifications->size());
    CPPUNIT_ASSERT(notifications->back().at("label") == remoteLabel);
    CPPUNIT_ASSERT(notifications->back().at("empty").empty());
    DeviceSync stampOnly;
    stampOnly.date = 1;
    stampOnly.peers[peer] = *manager->getContactInfo(peer.toString());
    ++stampOnly.peers[peer].metadata.entries.at("label").timestampMs;
    manager->onSyncData(std::move(stampOnly), disconnected);
    CPPUNIT_ASSERT_EQUAL(size_t(2), notifications->size());
    manager->onSyncData(std::move(full), disconnected); // Stale full sync cannot overwrite newer registers.
    CPPUNIT_ASSERT_EQUAL(size_t(2), notifications->size());
    // Metadata-only updates did not wake disconnected devices (the removal below does).
    lk.lock();
    cv.wait_for(lk, 2s, [] { return false; });
    CPPUNIT_ASSERT_EQUAL(version, sync->currentVersion());
    CPPUNIT_ASSERT(!sync->isConnected(disconnected));
    CPPUNIT_ASSERT(!sync->needsSync(disconnected));
    lk.unlock();
    const auto newest = manager->getContactInfo(peer.toString())->metadata;
    DeviceSync invalid;
    invalid.date = 1;
    invalid.peers[peer] = *manager->getContactInfo(peer.toString());
    invalid.peers[peer].metadata.entries["bad"] = {0, std::string(64, 'a'), {1}};
    const dht::InfoHash other(std::string(40, 'd'));
    Contact removedOther;
    removedOther.removed = nowMs();
    invalid.peers[other] = removedOther;
    manager->onSyncData(std::move(invalid), disconnected);
    CPPUNIT_ASSERT(manager->getContactInfo(peer.toString())->metadata == newest);
    CPPUNIT_ASSERT(manager->getContactInfo(other.toString()));
    CPPUNIT_ASSERT_EQUAL(size_t(2), notifications->size());
    const auto saved = ContactList::contactsFromPath(manager->getInfo()->contacts->path()).at(peer);
    CPPUNIT_ASSERT(saved.metadata.entries.at("label").value == remoteLabel);
    CPPUNIT_ASSERT(saved.added == contact.added);

    // Removal discards metadata without a metadata signal; stale peers cannot restore it.
    auto stale = *manager->getContactInfo(peer.toString());
    manager->removeContact(peer.toString(), false);
    libjami::MetadataMap values;
    CPPUNIT_ASSERT(!libjami::getContactMetadata(aliceId, peer.toString(), values));
    CPPUNIT_ASSERT(manager->getContactInfo(peer.toString())->metadata.entries.empty());
    DeviceSync stalePeer;
    stalePeer.date = 1;
    stalePeer.peers[peer] = stale;
    manager->onSyncData(std::move(stalePeer), disconnected);
    CPPUNIT_ASSERT(manager->getContactInfo(peer.toString())->metadata.entries.empty());
    CPPUNIT_ASSERT(
        ContactList::contactsFromPath(manager->getInfo()->contacts->path()).at(peer).metadata.entries.empty());
    CPPUNIT_ASSERT_EQUAL(size_t(2), notifications->size());
    lk.lock();
}

void
AccountArchiveTest::testSetContactsTrustStatus()
{
    // Restored contacts (archive import) must be trusted or banned like loaded ones.
    auto manager = Manager::instance().getAccount<JamiAccount>(aliceId)->accountManager();
    // The trust store only reports statuses for certificates it knows.
    auto peerId = [&](const std::string& name) {
        auto cert = dht::crypto::generateIdentity(name).second;
        Manager::instance().certStore(aliceId).pinCertificate(cert);
        return cert->getId();
    };
    const auto active = peerId("active");
    const auto banned = peerId("banned");
    Contact activeContact;
    activeContact.added = nowMs();
    Contact bannedContact;
    bannedContact.removed = nowMs();
    bannedContact.banned = true;
    manager->getInfo()->contacts->setContacts({{active, activeContact}, {banned, bannedContact}});
    CPPUNIT_ASSERT(manager->getCertificateStatus(active.toString())
                   == dhtnet::tls::TrustStore::PermissionStatus::ALLOWED);
    CPPUNIT_ASSERT(manager->getCertificateStatus(banned.toString())
                   == dhtnet::tls::TrustStore::PermissionStatus::BANNED);
}

void
AccountArchiveTest::testReceivedContactEvents()
{
    // A received addition or removal must have the same effects as the local action producing it:
    // the same callbacks (which propagate it to our other devices) and the same trust status.
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    const auto path = alice->getPath() / "received-contact-events";
    std::filesystem::create_directories(path);
    auto added = std::make_shared<std::vector<std::string>>();
    auto removed = std::make_shared<std::vector<std::string>>();
    ContactList::OnChangeCallback callbacks;
    callbacks.contactAdded = [added](const std::string& uri, bool) {
        added->push_back(uri);
    };
    callbacks.contactRemoved = [removed](const std::string& uri, bool, TimePoint) {
        removed->push_back(uri);
    };
    ContactList contacts(aliceId, alice->accountManager()->getInfo()->identity.second->issuer, path, callbacks);
    // The trust store only reports statuses for certificates it knows.
    auto peerId = [&](const std::string& name) {
        auto cert = dht::crypto::generateIdentity(name).second;
        Manager::instance().certStore(aliceId).pinCertificate(cert);
        return cert->getId();
    };
    const auto active = peerId("received-active");
    const auto banned = peerId("received-banned");
    const auto unknown = dht::InfoHash::getRandom();
    const auto t0 = nowMs();
    auto contactAt = [](TimePoint addedAt, TimePoint removedAt, bool ban = false) {
        Contact contact;
        contact.added = addedAt;
        contact.removed = removedAt;
        contact.banned = ban;
        return contact;
    };
    contacts.setContacts({{active, contactAt(t0, {})}, {banned, contactAt({}, t0, true)}});
    added->clear();
    using Status = dhtnet::tls::TrustStore::PermissionStatus;
    CPPUNIT_ASSERT(contacts.getCertificateStatus(banned.toString()) == Status::BANNED);

    // A newer addition of an already active contact (removed and re-added elsewhere).
    CPPUNIT_ASSERT(contacts.mergeContacts({{active, contactAt(t0 + 2s, {})}}));
    CPPUNIT_ASSERT(*added == std::vector {active.toString()});

    // Plain removals: of the active contact, superseding the ban, and of an unknown peer.
    CPPUNIT_ASSERT(contacts.mergeContacts(
        {{active, contactAt({}, t0 + 3s)}, {banned, contactAt({}, t0 + 3s)}, {unknown, contactAt({}, t0 + 3s)}}));
    std::sort(removed->begin(), removed->end());
    auto expected = std::vector {active.toString(), banned.toString(), unknown.toString()};
    std::sort(expected.begin(), expected.end());
    CPPUNIT_ASSERT(*removed == expected);
    CPPUNIT_ASSERT(contacts.getCertificateStatus(active.toString()) == Status::UNDEFINED);
    CPPUNIT_ASSERT(contacts.getCertificateStatus(banned.toString()) == Status::UNDEFINED);

    // Receiving known copies again has no effect.
    CPPUNIT_ASSERT(contacts.mergeContacts({{active, contactAt({}, t0 + 3s)}, {unknown, contactAt({}, t0 + 3s)}}));
    CPPUNIT_ASSERT_EQUAL(size_t(1), added->size());
    CPPUNIT_ASSERT_EQUAL(size_t(3), removed->size());
}

void
AccountArchiveTest::testSyncedRemovalKeepsNewerRequests()
{
    // A plain removal synced from another device only discards the requests it supersedes: the peer
    // may have invited us again after being removed there.
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto manager = alice->accountManager();
    const auto peer = dht::InfoHash::getRandom();
    const auto device = dht::crypto::generateIdentity("peer-device").second->getSharedPublicKey();
    const auto conversationId = dht::InfoHash::getRandom().toString();
    const auto invited = nowMs();
    manager->getInfo()->contacts->onTrustRequest(peer, device, invited, false, conversationId, {}, invited);
    auto hasRequests = [&] {
        const auto trust = libjami::getTrustRequests(aliceId);
        const auto conversations = libjami::getConversationRequests(aliceId);
        auto from = [&](const auto& requests) {
            return std::any_of(requests.begin(), requests.end(), [&](const auto& request) {
                return request.at("from") == peer.toString();
            });
        };
        return from(trust) && from(conversations);
    };
    auto waitFor = [](auto&& condition, auto timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!condition() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(50ms);
        return condition();
    };
    lk.unlock();
    CPPUNIT_ASSERT(waitFor(hasRequests, 30s));
    auto removal = [&](TimePoint removed) {
        DeviceSync sync;
        sync.date = 1;
        sync.peers[peer].removed = removed;
        manager->onSyncData(std::move(sync), DeviceId(std::string(64, 'a')));
    };
    removal(invited - 1s);
    CPPUNIT_ASSERT(!manager->getContactInfo(peer.toString())->isActive());
    CPPUNIT_ASSERT(!waitFor([&] { return !hasRequests(); }, 2s));
    removal(invited + 1s);
    CPPUNIT_ASSERT(waitFor([&] { return !hasRequests(); }, 30s));
    lk.lock();
}

void
AccountArchiveTest::testContactMetadataArchive()
{
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    const auto uri = Manager::instance().getAccount<JamiAccount>(bobId)->getUsername();
    alice->accountManager()->addContact(dht::InfoHash(uri));
    const libjami::MetadataMap metadata {{"label", {0, 0x80, 0xff}}, {"empty", {}}};
    CPPUNIT_ASSERT(libjami::setContactMetadata(aliceId, uri, metadata));
    alice->accountManager()->removeContact(uri, false);
    libjami::MetadataMap values;
    CPPUNIT_ASSERT(!libjami::getContactMetadata(aliceId, uri, values));
    CPPUNIT_ASSERT(!libjami::setContactMetadata(aliceId, uri, metadata));
    alice->accountManager()->addContact(dht::InfoHash(uri));
    CPPUNIT_ASSERT(libjami::getContactMetadata(aliceId, uri, values));
    CPPUNIT_ASSERT(values.empty());
    CPPUNIT_ASSERT(libjami::setContactMetadata(aliceId, uri, metadata));
    CPPUNIT_ASSERT(libjami::getContactMetadata(aliceId, uri, values));
    CPPUNIT_ASSERT(values == metadata);
    const std::filesystem::path path = "contact-metadata-export.gz";
    auto cleanup = std::shared_ptr<void>(nullptr, [path](void*) { std::filesystem::remove(path); });
    CPPUNIT_ASSERT(alice->exportArchive(path.string()));
    AccountArchive exported {path};
    const auto expected = alice->accountManager()->getContactInfo(uri)->metadata;
    CPPUNIT_ASSERT(exported.contacts.at(dht::InfoHash(uri)).metadata == expected);
    AccountArchive roundtrip {std::string_view(exported.serialize())};
    CPPUNIT_ASSERT(roundtrip.contacts.at(dht::InfoHash(uri)).metadata == expected);
    auto details = libjami::getAccountTemplate("RING");
    details[ConfProperties::ARCHIVE_PATH] = path.string();
    auto importedId = Manager::instance().addAccount(details);
    wait_for_announcement_of(importedId);
    CPPUNIT_ASSERT(libjami::getContactMetadata(importedId, uri, values));
    CPPUNIT_ASSERT(values == metadata);
    CPPUNIT_ASSERT(
        Manager::instance().getAccount<JamiAccount>(importedId)->accountManager()->getContactInfo(uri)->metadata
        == expected);
    wait_for_removal_of(importedId);
}

void
AccountArchiveTest::testAccountMetadataOnlySync()
{
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto manager = alice->accountManager();
    const auto device = manager->getInfo()->devicePk->getLongId();
    Metadata metadata;
    metadata.entries["setting"] = {toMillisecondsSinceEpoch(nowMs()), std::string(64, 'a'), {0, 0xff}};
    msgpack::sbuffer buffer;
    msgpack::packer<msgpack::sbuffer> packer(buffer);
    packer.pack_map(2);
    packer.pack(std::string("date"));
    packer.pack(uint64_t(1));
    packer.pack(std::string("metadata"));
    packer.pack(metadata);
    auto sync = msgpack::unpack(buffer.data(), buffer.size()).get().as<DeviceSync>();
    const auto receivedAt = AccountManager::clock::now();
    manager->onSyncData(std::move(sync), device);
    const auto receipt = manager->getKnownDevices().at(device).last_sync;
    CPPUNIT_ASSERT(receipt >= receivedAt);
    CPPUNIT_ASSERT(manager->accountMetadata().state() == metadata);
    const auto snapshot = manager->getSyncData();
    CPPUNIT_ASSERT(snapshot.metadata == metadata);

    DeviceSync undated;
    undated.metadata = metadata;
    ++undated.metadata.entries.at("setting").timestampMs;
    undated.metadata.entries.at("setting").value = {0, 0x80};
    manager->onSyncData(std::move(undated), device);
    CPPUNIT_ASSERT(manager->accountMetadata().state() == metadata);
    CPPUNIT_ASSERT(manager->getKnownDevices().at(device).last_sync == receipt);
    manager->onSyncData(DeviceSync {}, device);
    CPPUNIT_ASSERT(manager->getKnownDevices().at(device).last_sync == receipt);

    DeviceSync invalid;
    invalid.date = 1;
    invalid.metadata.entries["setting"] = {0, std::string(64, 'a'), {1}};
    const auto failedReceivedAt = AccountManager::clock::now();
    manager->onSyncData(std::move(invalid), device);
    CPPUNIT_ASSERT(manager->getKnownDevices().at(device).last_sync >= failedReceivedAt);
    CPPUNIT_ASSERT(manager->accountMetadata().state() == metadata);
    DeviceSync mixed;
    mixed.date = 1;
    mixed.metadata.entries["setting"] = {0, std::string(64, 'a'), {1}};
    const dht::InfoHash peer(std::string(40, 'b'));
    Contact contact;
    contact.removed = nowMs();
    mixed.peers.emplace(peer, contact);
    manager->onSyncData(std::move(mixed), DeviceId(std::string(64, 'a')));
    const auto contacts = manager->getInfo()->contacts->getContacts();
    CPPUNIT_ASSERT(contacts.count(peer));
    CPPUNIT_ASSERT(contacts.at(peer).removed == contact.removed);
    CPPUNIT_ASSERT(manager->accountMetadata().state() == metadata);
}

void
AccountArchiveTest::testAccountMetadataFailureDoesNotBlockSync()
{
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto bob = Manager::instance().getAccount<JamiAccount>(bobId);
    auto socket = std::make_shared<SyncSocket>();
    alice->syncModule()->cacheSyncConnection(std::shared_ptr<dhtnet::ChannelSocket>(socket),
                                             alice->getUsername(),
                                             DeviceId(std::string(64, 'a')));

    SyncMsg mixed;
    mixed.ds.date = 1;
    mixed.ds.metadata.entries["setting"] = {0, std::string(64, 'a'), {1}};
    ConversationRequest request;
    request.conversationId = std::string(40, 'a');
    request.from = bob->getUsername();
    request.received = nowMs();
    mixed.cr.emplace(request.conversationId, request);
    SyncMsg following;
    request.conversationId = std::string(40, 'b');
    following.cr.emplace(request.conversationId, request);
    msgpack::sbuffer buffer;
    msgpack::pack(buffer, mixed);
    msgpack::pack(buffer, following);
    const auto consumed = socket->receive(reinterpret_cast<const uint8_t*>(buffer.data()), buffer.size());
    const auto requests = ConversationModule::convRequests(aliceId);
    CPPUNIT_ASSERT(requests.count(std::string(40, 'a')));
    CPPUNIT_ASSERT(requests.count(std::string(40, 'b')));
    CPPUNIT_ASSERT_EQUAL(static_cast<ssize_t>(buffer.size()), consumed);
    CPPUNIT_ASSERT(readMetadata(aliceId).empty());
}

void
AccountArchiveTest::testAccountMetadataUpdatesStayConnectedOnly()
{
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    auto* sync = alice->syncModule();
    cv.wait_for(lk, 2s, [] { return false; });
    const auto version = sync->currentVersion();
    const DeviceId disconnected(std::string(64, 'a'));
    sync->markSynced(disconnected, version);
    CPPUNIT_ASSERT(!sync->isConnected(disconnected));
    CPPUNIT_ASSERT(!sync->needsSync(disconnected));
    struct SentMetadata
    {
        std::mutex mutex;
        std::condition_variable cv;
        std::optional<uint64_t> date;
    };
    auto sent = std::make_shared<SentMetadata>();
    auto socket = std::make_shared<SyncSocket>();
    const std::vector<uint8_t> updatedValue {0, 0x80, 0xff};
    socket->onWrite = [sent, updatedValue](const auto* data, std::size_t length) {
        auto msg = msgpack::unpack(reinterpret_cast<const char*>(data), length).get().as<SyncMsg>();
        if (!msg.affectsList() && msg.ds.metadata.entries.count("setting")
            && msg.ds.metadata.entries.at("setting").value == updatedValue) {
            std::lock_guard lock(sent->mutex);
            sent->date = msg.ds.date;
            sent->cv.notify_one();
        }
    };
    const DeviceId connected(std::string(64, 'b'));
    sync->cacheSyncConnection(std::shared_ptr<dhtnet::ChannelSocket>(socket), alice->getUsername(), connected);
    lk.unlock();
    CPPUNIT_ASSERT(libjami::setAccountMetadata(aliceId, {{"setting", updatedValue}}));
    {
        std::unique_lock lock(sent->mutex);
        CPPUNIT_ASSERT(sent->cv.wait_for(lock, 30s, [&] { return sent->date.has_value(); }));
        CPPUNIT_ASSERT(*sent->date != 0);
    }
    DeviceSync incoming;
    incoming.date = 1;
    incoming.metadata.entries["remote"] = {toMillisecondsSinceEpoch(nowMs()), std::string(64, 'a'), {0, 0xff}};
    alice->accountManager()->onSyncData(std::move(incoming), disconnected);
    lk.lock();
    cv.wait_for(lk, 2s, [] { return false; });
    CPPUNIT_ASSERT_EQUAL(version, sync->currentVersion());
    CPPUNIT_ASSERT(!sync->needsSync(disconnected));
    CPPUNIT_ASSERT(!sync->isConnected(disconnected));
}

void
AccountArchiveTest::testAccountMetadataArchive()
{
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    const libjami::MetadataMap metadata {{"jami.channels.v1/channel/name", {0, 0x80, 0xff}},
                                         {"jami.channels.v1/channel/members/uri", {}},
                                         {"jami.channels.v1/removed/deleted", {'1'}}};
    CPPUNIT_ASSERT(libjami::setAccountMetadata(aliceId, metadata));
    CPPUNIT_ASSERT(readMetadata(aliceId) == metadata);
    CPPUNIT_ASSERT(readMetadata(bobId).empty());
    CPPUNIT_ASSERT(!libjami::setAccountMetadata("missing-account", metadata));
    CPPUNIT_ASSERT(alice->exportArchive("metadata-export.gz"));
    AccountArchive exported {std::filesystem::path("metadata-export.gz")};
    CPPUNIT_ASSERT(alice->accountManager()->accountMetadata().state() == exported.metadata);
    const auto serialized = exported.serialize();
    AccountArchive roundtrip {std::string_view(serialized)};
    CPPUNIT_ASSERT(roundtrip.metadata == exported.metadata);
    CPPUNIT_ASSERT(!roundtrip.config.count("accountMetadata"));
    Json::Value json;
    CPPUNIT_ASSERT(json::parse(serialized, json));
    json.removeMember("accountMetadata");
    AccountArchive oldArchive {std::string_view(json::toString(json))};
    CPPUNIT_ASSERT(oldArchive.metadata.entries.empty());
    for (const auto& invalid : {Json::Value("not valid packed metadata"),
                                Json::Value(Json::objectValue),
                                Json::Value(base64::encode(std::string_view("corrupt")))}) {
        json["accountMetadata"] = invalid;
        AccountArchive decoded {std::string_view(json::toString(json))};
        CPPUNIT_ASSERT(decoded.metadata.entries.empty());
        CPPUNIT_ASSERT(decoded.id.first && decoded.id.second);
        CPPUNIT_ASSERT(decoded.id.second->getId() == exported.id.second->getId());
    }

    auto details = libjami::getAccountTemplate("RING");
    details[ConfProperties::ARCHIVE_PATH] = "metadata-export.gz";
    auto importedId = Manager::instance().addAccount(details);
    wait_for_announcement_of(importedId);
    auto imported = Manager::instance().getAccount<JamiAccount>(importedId);
    CPPUNIT_ASSERT(imported->currentDeviceId() != alice->currentDeviceId());
    CPPUNIT_ASSERT(readMetadata(importedId) == metadata);
    CPPUNIT_ASSERT(imported->accountManager()->accountMetadata().state() == exported.metadata);
    std::remove("metadata-export.gz");
    wait_for_removal_of(importedId);
}

void
AccountArchiveTest::testAccountMetadataArchiveReadFailure()
{
    const std::filesystem::path root = "metadata-archive-read-failure";
    CPPUNIT_ASSERT(std::filesystem::create_directory(root));
    auto cleanup = std::shared_ptr<void>(nullptr, [root](void*) { std::filesystem::remove_all(root); });
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    CPPUNIT_ASSERT(libjami::setAccountMetadata(aliceId, {{"setting", {0, 0xff}}}));
    CPPUNIT_ASSERT(alice->exportArchive((root / "archive.gz").string()));
    {
        std::ofstream file(root / "accountMetadata", std::ios::binary);
        file << "corrupt";
    }
    ArchiveAccountManager manager(
        "metadata-archive-read-failure",
        root,
        [] { return std::map<std::string, std::string> {}; },
        [](DeviceSync&&) {},
        "archive.gz",
        "");
    CPPUNIT_ASSERT(manager.exportArchive((root / "export.gz").string(), "", ""));
    AccountArchive exported {root / "export.gz"};
    CPPUNIT_ASSERT(exported.metadata.entries.empty());
    CPPUNIT_ASSERT_EQUAL(uintmax_t(7), std::filesystem::file_size(root / "accountMetadata"));
}

void
AccountArchiveTest::testAccountMetadataSync()
{
    auto alice = Manager::instance().getAccount<JamiAccount>(aliceId);
    const dht::InfoHash peer(std::string(40, 'c'));
    Contact contact;
    contact.added = nowMs();
    alice->accountManager()->getInfo()->contacts->setContacts({{peer, contact}});
    CPPUNIT_ASSERT(alice->exportArchive("metadata-sync.gz"));
    auto details = libjami::getAccountTemplate("RING");
    details[ConfProperties::ARCHIVE_PATH] = "metadata-sync.gz";
    auto importedId = Manager::instance().addAccount(details);
    wait_for_announcement_of(importedId);
    std::remove("metadata-sync.gz");
    auto imported = Manager::instance().getAccount<JamiAccount>(importedId);
    const DeviceId aliceDevice(alice->currentDeviceId());
    const DeviceId importedDevice(imported->currentDeviceId());
    auto connected = [&] {
        return alice->syncModule()->isConnected(importedDevice) && imported->syncModule()->isConnected(aliceDevice);
    };
    lk.unlock();
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (!connected() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(50ms);
    lk.lock();
    CPPUNIT_ASSERT(connected());

    const std::string key = "jami.channels.v1/channel/name";
    const std::vector<uint8_t> accountValue {0, 0x80, 0xff};
    auto received = std::make_shared<bool>(false);
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::AccountMetadataChanged>(
        [this, importedId, key, received, accountValue](const std::string& id, const libjami::MetadataMap& values) {
            std::lock_guard guard(mtx);
            if (id == importedId && values.count(key) && values.at(key) == accountValue)
                *received = true;
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);
    // Signals are synchronous for native handlers; do not hold the fixture mutex while updating.
    lk.unlock();
    CPPUNIT_ASSERT(libjami::setAccountMetadata(aliceId, {{key, accountValue}}));
    lk.lock();
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return *received; }));
    CPPUNIT_ASSERT(readMetadata(importedId).at(key) == accountValue);
    CPPUNIT_ASSERT(readMetadata(bobId).empty());
    const std::vector<uint8_t> contactValue {0xff, 0, 0x80};
    auto contactReceived = std::make_shared<bool>(false);
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::ContactMetadataChanged>(
        [this, importedId, peer, contactReceived, contactValue](const std::string& id,
                                                                const std::string& uri,
                                                                const libjami::MetadataMap& values) {
            std::lock_guard guard(mtx);
            if (id == importedId && uri == peer.toString() && values.contains("label")
                && values.at("label") == contactValue)
                *contactReceived = true;
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);
    lk.unlock();
    CPPUNIT_ASSERT(libjami::setContactMetadata(aliceId, peer.toString(), {{"label", contactValue}}));
    lk.lock();
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return *contactReceived; }));
    libjami::MetadataMap contactValues;
    CPPUNIT_ASSERT(libjami::getContactMetadata(importedId, peer.toString(), contactValues));
    CPPUNIT_ASSERT(contactValues.at("label") == contactValue);
    CPPUNIT_ASSERT(imported->accountManager()->getContactInfo(peer.toString())->metadata
                   == alice->accountManager()->getContactInfo(peer.toString())->metadata);
    CPPUNIT_ASSERT(!libjami::getContactMetadata(bobId, peer.toString(), contactValues));
    libjami::unregisterSignalHandlers();
    confHandlers.clear();
    wait_for_removal_of(importedId);
}

void
AccountArchiveTest::setUp()
{
    auto actors = load_actors_and_wait_for_announcement("actors/alice-bob-password.yml");
    aliceId = actors["alice"];
    bobId = actors["bob"];

    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::VolatileDetailsChanged>(
        [&](const std::string& accountId, const std::map<std::string, std::string>& details) {
            if (accountId != aliceId) {
                return;
            }
            try {
                aliceReady |= accountId == aliceId
                              && details.at(jami::Conf::CONFIG_ACCOUNT_REGISTRATION_STATUS) == "REGISTERED"
                              && details.at(libjami::Account::VolatileProperties::DEVICE_ANNOUNCED) == "true";
            } catch (const std::out_of_range&) {
            }
            cv.notify_one();
        }));
    libjami::registerSignalHandlers(confHandlers);
}

void
AccountArchiveTest::tearDown()
{
    if (!bob2Id.empty())
        wait_for_removal_of({aliceId, bob2Id, bobId});
    else
        wait_for_removal_of({aliceId, bobId});
}

void
AccountArchiveTest::testExportImportNoPassword()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);
    const auto& deviceCertificate = aliceAccount->identity().second;
    const auto& accountCertificate = deviceCertificate->issuer;
    CPPUNIT_ASSERT(accountCertificate && accountCertificate->issuer);
    CPPUNIT_ASSERT_EQUAL(static_cast<int>(GNUTLS_PK_RSA),
                         gnutls_x509_crt_get_pk_algorithm(deviceCertificate->cert, nullptr));
    CPPUNIT_ASSERT_EQUAL(static_cast<int>(GNUTLS_PK_RSA),
                         gnutls_x509_crt_get_pk_algorithm(accountCertificate->cert, nullptr));
    CPPUNIT_ASSERT_EQUAL(static_cast<int>(GNUTLS_PK_EC),
                         gnutls_x509_crt_get_pk_algorithm(accountCertificate->issuer->cert, nullptr));

    CPPUNIT_ASSERT(aliceAccount->exportArchive("test.gz"));

    std::map<std::string, std::string> details = libjami::getAccountTemplate("RING");
    details[ConfProperties::ARCHIVE_PATH] = "test.gz";

    auto accountId = jami::Manager::instance().addAccount(details);
    wait_for_announcement_of(accountId);
    auto alice2Account = Manager::instance().getAccount<JamiAccount>(accountId);
    CPPUNIT_ASSERT(alice2Account->getUsername() == aliceAccount->getUsername());
    const auto& importedAccountCertificate = alice2Account->identity().second->issuer;
    CPPUNIT_ASSERT(importedAccountCertificate && importedAccountCertificate->issuer);
    CPPUNIT_ASSERT(importedAccountCertificate->issuer->getId() == accountCertificate->issuer->getId());
    std::remove("test.gz");
    wait_for_removal_of(accountId);
}

void
AccountArchiveTest::testExportImportNoPasswordDoubleGunzip()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);

    CPPUNIT_ASSERT(aliceAccount->exportArchive("test.gz"));
    auto dat = fileutils::loadFile("test.gz");
    archiver::compressGzip(dat, "test.gz");

    std::map<std::string, std::string> details = libjami::getAccountTemplate("RING");
    details[ConfProperties::ARCHIVE_PATH] = "test.gz";

    auto accountId = jami::Manager::instance().addAccount(details);
    wait_for_announcement_of(accountId);
    auto alice2Account = Manager::instance().getAccount<JamiAccount>(accountId);
    CPPUNIT_ASSERT(alice2Account->getUsername() == aliceAccount->getUsername());
    std::remove("test.gz");
    wait_for_removal_of(accountId);
}

void
AccountArchiveTest::testExportImportPassword()
{
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);

    CPPUNIT_ASSERT(bobAccount->exportArchive("test.gz", "password", "test"));

    std::map<std::string, std::string> details = libjami::getAccountTemplate("RING");
    details[ConfProperties::ARCHIVE_PATH] = "test.gz";
    details[ConfProperties::ARCHIVE_PASSWORD] = "test";

    auto accountId = jami::Manager::instance().addAccount(details);
    wait_for_announcement_of(accountId);
    auto bob2Account = Manager::instance().getAccount<JamiAccount>(accountId);
    CPPUNIT_ASSERT(bob2Account->getUsername() == bobAccount->getUsername());
    std::remove("test.gz");
    wait_for_removal_of(accountId);
}

void
AccountArchiveTest::testExportImportPasswordDoubleGunzip()
{
    auto bobAccount = Manager::instance().getAccount<JamiAccount>(bobId);

    CPPUNIT_ASSERT(bobAccount->exportArchive("test.gz", "password", "test"));
    auto dat = fileutils::loadFile("test.gz");
    archiver::compressGzip(dat, "test.gz");

    std::map<std::string, std::string> details = libjami::getAccountTemplate("RING");
    details[ConfProperties::ARCHIVE_PATH] = "test.gz";
    details[ConfProperties::ARCHIVE_PASSWORD] = "test";

    auto accountId = jami::Manager::instance().addAccount(details);
    wait_for_announcement_of(accountId);
    auto bob2Account = Manager::instance().getAccount<JamiAccount>(accountId);
    CPPUNIT_ASSERT(bob2Account->getUsername() == bobAccount->getUsername());
    std::remove("test.gz");
    wait_for_removal_of(accountId);
}

void
AccountArchiveTest::testChangePassword()
{
    // Test incorrect password, should fail
    CPPUNIT_ASSERT(!libjami::changeAccountPassword(aliceId, "wrong", "new"));
    // Test correct password, should succeed
    CPPUNIT_ASSERT(libjami::changeAccountPassword(aliceId, "", "new"));
    // Now it should fail
    CPPUNIT_ASSERT(!libjami::changeAccountPassword(aliceId, "", "new"));
    // Remove password again (should succeed)
    CPPUNIT_ASSERT(libjami::changeAccountPassword(aliceId, "new", ""));
}

void
AccountArchiveTest::testChangeDhtPort()
{
    auto aliceAccount = Manager::instance().getAccount<JamiAccount>(aliceId);

    std::map<std::string, std::string> newDetails;
    newDetails[libjami::Account::ConfProperties::DHT_PORT] = "1412";
    aliceReady = false;
    libjami::setAccountDetails(aliceId, newDetails);
    cv.wait_for(lk, 20s, [&] { return aliceReady; });

    CPPUNIT_ASSERT(aliceAccount->dht()->getBoundPort() == 1412);

    newDetails[libjami::Account::ConfProperties::DHT_PORT] = "1413";
    aliceReady = false;
    libjami::setAccountDetails(aliceId, newDetails);
    cv.wait_for(lk, 20s, [&] { return aliceReady; });

    CPPUNIT_ASSERT(aliceAccount->dht()->getBoundPort() == 1413);
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::AccountArchiveTest::name())

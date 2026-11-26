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
#include <fstream>

#include "account_factory.h"
#include "../../test_runner.h"
#include "jami.h"
#include "account_const.h"
#include "manager.h"
#include "account_const.h"
#include "account_schema.h"
#include "common.h"
#include "jamidht/jamiaccount.h"

using namespace std::literals::chrono_literals;

namespace jami {
namespace test {

class Account_factoryTest : public CppUnit::TestFixture
{
public:
    Account_factoryTest()
    {
        // Init daemon
        libjami::init(libjami::InitFlag(libjami::LIBJAMI_FLAG_DEBUG | libjami::LIBJAMI_FLAG_CONSOLE_LOG));
        if (not Manager::instance().initialized)
            CPPUNIT_ASSERT(libjami::start("dring-sample.yml"));
    }
    ~Account_factoryTest() { libjami::fini(); }
    static std::string name() { return "Account_factory"; }
    void setUp();
    void tearDown();

private:
    void testAddRemoveSIPAccount();
    void testAddRemoveRINGAccount();
    void testDisableReenableRINGAccount();
    void testDisableReenableUpnp();
    void testClear();
    void testAccountMetadataReadFailure();

    CPPUNIT_TEST_SUITE(Account_factoryTest);
    CPPUNIT_TEST(testAddRemoveSIPAccount);
    CPPUNIT_TEST(testAddRemoveRINGAccount);
    CPPUNIT_TEST(testDisableReenableRINGAccount);
    CPPUNIT_TEST(testDisableReenableUpnp);
    CPPUNIT_TEST(testClear);
    CPPUNIT_TEST(testAccountMetadataReadFailure);
    CPPUNIT_TEST_SUITE_END();

    const std::string SIP_ID = "SIP_ID";
    const std::string JAMI_ID = "JAMI_ID";
    bool sipReady, ringReady, accountsRemoved, knownDevicesChanged;
    size_t initialAccounts;
    std::map<std::string, std::shared_ptr<libjami::CallbackWrapperBase>> confHandlers;
    std::mutex mtx;
    std::unique_lock<std::mutex> lk {mtx};
    std::condition_variable cv;
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(Account_factoryTest, Account_factoryTest::name());

void
Account_factoryTest::testAccountMetadataReadFailure()
{
    class MetadataManager : public AccountManager
    {
    public:
        MetadataManager(const std::string& id, const std::filesystem::path& path, bool available)
            : AccountManager(id, path, "")
        {
            if (available) {
                info_ = std::make_unique<AccountInfo>();
                info_->deviceId = std::string(64, 'a');
                OnChangeCallback callbacks;
                callbacks.contactAdded = [](const std::string&, bool) {
                };
                callbacks.contactRemoved = [](const std::string&, bool, TimePoint) {
                };
                info_->contacts = std::make_unique<ContactList>(id, nullptr, path, std::move(callbacks));
            }
        }
        void initAuthentication(std::string,
                                std::unique_ptr<AccountCredentials>,
                                AuthSuccessCallback,
                                AuthFailureCallback,
                                const OnChangeCallback&) override
        {}
        bool changePassword(const std::string&, const std::string&) override { return false; }
        void syncDevices() override {}
        void registerName(const std::string&, std::string_view, const std::string&, RegistrationCallback) override {}
    };

    const std::filesystem::path root = "account-metadata-public-read-test";
    CPPUNIT_ASSERT(std::filesystem::create_directory(root));
    auto& factory = Manager::instance().accountFactory;
    std::shared_ptr<JamiAccount> account;
    auto cleanup = std::shared_ptr<void>(nullptr, [&](void*) {
        if (account) {
            account->accountManager_.reset();
            factory.removeAccount(*account);
        }
        std::filesystem::remove_all(root);
    });
    const std::string id = "metadata-read-failure";
    account = std::dynamic_pointer_cast<JamiAccount>(factory.createAccount("RING", id));
    CPPUNIT_ASSERT(account);
    const libjami::MetadataMap marker {{"marker", {0, 0xff}}};
    auto metadata = marker;
    CPPUNIT_ASSERT(!libjami::getAccountMetadata(id, metadata)); // unavailable
    {
        std::ofstream file(root / "accountMetadata", std::ios::binary);
        file << "corrupt";
    }
    account->accountManager_ = std::make_shared<MetadataManager>(id, root, true);
    CPPUNIT_ASSERT(!libjami::getAccountMetadata(id, metadata));
    CPPUNIT_ASSERT(!libjami::getAccountMetadata(id, metadata));
    CPPUNIT_ASSERT(metadata == marker);
    const dht::InfoHash peer(std::string(40, 'b'));
    Contact contact;
    contact.removed = nowMs();
    account->accountManager_->getInfo()->contacts->setContacts({{peer, contact}});
    const auto snapshot = account->accountManager_->getSyncData();
    CPPUNIT_ASSERT(snapshot.metadata.entries.empty());
    CPPUNIT_ASSERT(snapshot.date != 0);
    CPPUNIT_ASSERT(snapshot.peers.at(peer).removed == contact.removed);
    CPPUNIT_ASSERT_EQUAL(uintmax_t(7), std::filesystem::file_size(root / "accountMetadata"));

    account->accountManager_ = std::make_shared<MetadataManager>(id, root, false);
    CPPUNIT_ASSERT(!libjami::getAccountMetadata(id, metadata)); // still initializing
    std::filesystem::remove(root / "accountMetadata");
    account->accountManager_ = std::make_shared<MetadataManager>(id, root, true);
    CPPUNIT_ASSERT(libjami::getAccountMetadata(id, metadata)); // healthy empty storage
    CPPUNIT_ASSERT(metadata.empty());
    metadata = marker;
    CPPUNIT_ASSERT(!libjami::getContactMetadata(id, "invalid", metadata));
    CPPUNIT_ASSERT(!libjami::getContactMetadata(id, peer.toString(), metadata));
    CPPUNIT_ASSERT(!libjami::setContactMetadata(id, peer.toString(), {{"label", {1}}}));
    CPPUNIT_ASSERT(metadata == marker);
    account->accountManager_->getInfo()->contacts->setContacts({{peer, contact}});
    CPPUNIT_ASSERT(!libjami::getContactMetadata(id, peer.toString(), metadata)); // removed
    CPPUNIT_ASSERT(!libjami::setContactMetadata(id, peer.toString(), {{"label", {1}}}));
    CPPUNIT_ASSERT(metadata == marker);
    contact.added = contact.removed + std::chrono::milliseconds(1);
    account->accountManager_->getInfo()->contacts->setContacts({{peer, contact}});
    CPPUNIT_ASSERT(libjami::getContactMetadata(id, peer.toString(), metadata));
    CPPUNIT_ASSERT(metadata.empty());
    CPPUNIT_ASSERT(libjami::setContactMetadata(id, peer.toString(), {{"label", {0, 0xff}}}));
    const auto saved = account->accountManager_->getContactInfo(peer.toString())->metadata;
    CPPUNIT_ASSERT(!libjami::setContactMetadata(id, peer.toString(), {{"", {1}}}));
    CPPUNIT_ASSERT(account->accountManager_->getContactInfo(peer.toString())->metadata == saved);
    CPPUNIT_ASSERT(ContactList::contactsFromPath(root).at(peer).metadata == saved);
    std::filesystem::create_directory(root / "contacts.new");
    {
        std::ofstream blocker(root / "contacts.new" / "blocker");
        blocker << "keep the staging directory in place";
    }
    CPPUNIT_ASSERT(!libjami::setContactMetadata(id, peer.toString(), {{"label", {2}}}));
    CPPUNIT_ASSERT(account->accountManager_->getContactInfo(peer.toString())->metadata == saved);
    CPPUNIT_ASSERT(ContactList::contactsFromPath(root).at(peer).metadata == saved);
    auto remote = saved;
    CPPUNIT_ASSERT(remote.update(std::string(64, 'b'), {{"label", {3}}}));
    auto& contacts = *account->accountManager_->getInfo()->contacts;
    contact.metadata = remote;
    CPPUNIT_ASSERT(!contacts.mergeContacts({{peer, contact}}));
    CPPUNIT_ASSERT(contacts.getContactInfo(peer)->metadata == saved);
    CPPUNIT_ASSERT(ContactList::contactsFromPath(root).at(peer).metadata == saved);
    CPPUNIT_ASSERT(!contacts.removeContact(peer, false));
    CPPUNIT_ASSERT(contacts.getContactInfo(peer)->isActive());
    CPPUNIT_ASSERT(ContactList::contactsFromPath(root).at(peer).isActive());
    std::filesystem::remove(root / "contacts.new" / "blocker");
    std::filesystem::remove(root / "contacts.new");
    std::filesystem::create_directory(root / "accountMetadata");
    account->accountManager_ = std::make_shared<MetadataManager>(id, root, true);
    CPPUNIT_ASSERT(!libjami::getAccountMetadata(id, metadata));
}

void
Account_factoryTest::setUp()
{
    sipReady = false;
    ringReady = false;
    accountsRemoved = false;
    initialAccounts = Manager::instance().accountCount();

    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::VolatileDetailsChanged>(
        [&](const std::string& accountID, const std::map<std::string, std::string>& details) {
            if (accountID != JAMI_ID && accountID != SIP_ID) {
                return;
            }
            try {
                ringReady |= accountID == JAMI_ID
                             && details.at(jami::Conf::CONFIG_ACCOUNT_REGISTRATION_STATUS) == "REGISTERED"
                             && details.at(libjami::Account::VolatileProperties::DEVICE_ANNOUNCED) == "true";
                sipReady |= accountID == SIP_ID
                            && details.at(jami::Conf::CONFIG_ACCOUNT_REGISTRATION_STATUS) == "READY";
            } catch (const std::out_of_range&) {
            }
        }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::AccountsChanged>([&]() {
        if (jami::Manager::instance().getAccountList().size() <= initialAccounts) {
            accountsRemoved = true;
        }
    }));
    confHandlers.insert(libjami::exportable_callback<libjami::ConfigurationSignal::KnownDevicesChanged>(
        [&](auto, auto) { knownDevicesChanged = true; }));
    libjami::registerSignalHandlers(confHandlers);
}

void
Account_factoryTest::tearDown()
{
    libjami::unregisterSignalHandlers();
}

void
Account_factoryTest::testAddRemoveSIPAccount()
{
    AccountFactory* accountFactory = &Manager::instance().accountFactory;

    auto accDetails = libjami::getAccountTemplate("SIP");
    auto newAccount = Manager::instance().addAccount(accDetails, SIP_ID);

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return sipReady; }));

    CPPUNIT_ASSERT(accountFactory->hasAccount(SIP_ID));
    CPPUNIT_ASSERT(!accountFactory->hasAccount(JAMI_ID));
    CPPUNIT_ASSERT(!accountFactory->empty());
    CPPUNIT_ASSERT(accountFactory->accountCount() == 1 + initialAccounts);

    auto details = Manager::instance().getVolatileAccountDetails(SIP_ID);
    CPPUNIT_ASSERT(details.find(libjami::Account::ConfProperties::DEVICE_ID) == details.end());

    Manager::instance().removeAccount(SIP_ID, true);

    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return accountsRemoved; }));
}

void
Account_factoryTest::testAddRemoveRINGAccount()
{
    AccountFactory* accountFactory = &Manager::instance().accountFactory;

    auto accDetails = libjami::getAccountTemplate("RING");
    auto newAccount = Manager::instance().addAccount(accDetails, JAMI_ID);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return ringReady; }));

    auto account = Manager::instance().getAccount<JamiAccount>(JAMI_ID);
    CPPUNIT_ASSERT(account);
    CPPUNIT_ASSERT(account->isSrtpEnabled());
    CPPUNIT_ASSERT_EQUAL(KeyExchangeProtocol::SDES, account->getSrtpKeyExchange());

    CPPUNIT_ASSERT(accountFactory->hasAccount(JAMI_ID));
    CPPUNIT_ASSERT(!accountFactory->hasAccount(SIP_ID));
    CPPUNIT_ASSERT(!accountFactory->empty());
    CPPUNIT_ASSERT(accountFactory->accountCount() == 1 + initialAccounts);

    auto details = Manager::instance().getVolatileAccountDetails(JAMI_ID);
    CPPUNIT_ASSERT(details.find(libjami::Account::ConfProperties::DEVICE_ID) != details.end());

    std::map<std::string, std::string> newDetails;
    newDetails[libjami::Account::ConfProperties::DEVICE_NAME] = "foo";
    knownDevicesChanged = false;
    libjami::setAccountDetails(JAMI_ID, newDetails);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return knownDevicesChanged; }));
    details = Manager::instance().getAccountDetails(JAMI_ID);
    CPPUNIT_ASSERT(details[libjami::Account::ConfProperties::DEVICE_NAME] == "foo");

    Manager::instance().removeAccount(JAMI_ID, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return accountsRemoved; }));
}

void
Account_factoryTest::testDisableReenableRINGAccount()
{
    auto accDetails = libjami::getAccountTemplate("RING");
    Manager::instance().addAccount(accDetails, JAMI_ID);
    auto account = Manager::instance().getAccount<JamiAccount>(JAMI_ID);
    CPPUNIT_ASSERT(account);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return ringReady; }));

    const auto dhtPort = account->dhtUpnpMapping_.getInternalPort();
    CPPUNIT_ASSERT(dhtPort != 0);

    Manager::instance().sendRegister(JAMI_ID, false);
    CPPUNIT_ASSERT_EQUAL(in_port_t {}, account->dhtUpnpMapping_.getInternalPort());

    ringReady = false;
    Manager::instance().sendRegister(JAMI_ID, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return ringReady; }));
    CPPUNIT_ASSERT_EQUAL(dhtPort, account->dhtUpnpMapping_.getInternalPort());

    Manager::instance().removeAccount(JAMI_ID, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return accountsRemoved; }));
}

void
Account_factoryTest::testDisableReenableUpnp()
{
    auto accDetails = libjami::getAccountTemplate("RING");
    Manager::instance().addAccount(accDetails, JAMI_ID);
    auto account = Manager::instance().getAccount<JamiAccount>(JAMI_ID);
    CPPUNIT_ASSERT(account);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return ringReady; }));

    const auto dhtPort = account->dhtUpnpMapping_.getInternalPort();
    CPPUNIT_ASSERT(dhtPort != 0);

    ringReady = false;
    accDetails = Manager::instance().getAccountDetails(JAMI_ID);
    accDetails[Conf::CONFIG_UPNP_ENABLED] = FALSE_STR;
    Manager::instance().setAccountDetails(JAMI_ID, accDetails);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return ringReady; }));
    CPPUNIT_ASSERT_EQUAL(in_port_t {}, account->dhtUpnpMapping_.getInternalPort());

    ringReady = false;
    accDetails[Conf::CONFIG_UPNP_ENABLED] = TRUE_STR;
    Manager::instance().setAccountDetails(JAMI_ID, accDetails);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return ringReady; }));
    CPPUNIT_ASSERT_EQUAL(dhtPort, account->dhtUpnpMapping_.getInternalPort());

    Manager::instance().removeAccount(JAMI_ID, true);
    CPPUNIT_ASSERT(cv.wait_for(lk, 30s, [&] { return accountsRemoved; }));
}

void
Account_factoryTest::testClear()
{
    AccountFactory accountFactory;
    // verify if there is no account at the beginning
    CPPUNIT_ASSERT(accountFactory.empty());
    CPPUNIT_ASSERT(accountFactory.accountCount() == 0);

    const int nbrAccount = 5;

    for (int i = 0; i < nbrAccount; ++i) {
        accountFactory.createAccount(libjami::Account::ProtocolNames::RING, JAMI_ID + std::to_string(i));
    }

    CPPUNIT_ASSERT(accountFactory.accountCount() == nbrAccount);
    CPPUNIT_ASSERT(!accountFactory.empty());

    accountFactory.clear();

    CPPUNIT_ASSERT(accountFactory.empty());
    CPPUNIT_ASSERT(accountFactory.accountCount() == 0);
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::Account_factoryTest::name())

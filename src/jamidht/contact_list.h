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
#pragma once

#include "jami_contact.h"

#include <dhtnet/certstore.h>
#include <opendht/infohash.h>
#include <opendht/crypto.h>

#include <map>
#include <mutex>
#include <chrono>

namespace jami {

class ContactList
{
public:
    using clock = std::chrono::system_clock;
    using time_point = clock::time_point;
    using VerifyResult = dht::crypto::TrustList::VerifyResult;

    using OnContactAdded = std::function<void(const std::string&, bool)>;
    /** uri, banned, and the time up to which pending requests from the peer must be discarded. */
    using OnContactRemoved = std::function<void(const std::string&, bool, TimePoint)>;
    using OnIncomingTrustRequest
        = std::function<void(const std::string&, const std::string&, const std::vector<uint8_t>&, TimePoint, TimePoint)>;
    using OnAcceptConversation = std::function<void(const std::string&, const std::string&)>;
    using OnConfirmation = std::function<void(const std::string&, const std::string&)>;
    using OnDevicesChanged = std::function<void(const std::map<dht::PkId, KnownDevice>&)>;
    using OnMetadataChanged = std::function<void(const dht::InfoHash&, const Contact&)>;

    struct OnChangeCallback
    {
        OnContactAdded contactAdded;
        OnContactRemoved contactRemoved;
        OnIncomingTrustRequest trustRequest;
        OnDevicesChanged devicesChanged;
        OnAcceptConversation acceptConversation;
        OnConfirmation onConfirmation;
        OnMetadataChanged metadataChanged;
    };

    ContactList(const std::string& accountId,
                const std::shared_ptr<crypto::Certificate>& cert,
                const std::filesystem::path& path,
                OnChangeCallback cb);
    ~ContactList();

    const std::string& accountId() const { return accountId_; }

    void load();
    void save();

    /* Contacts */
    std::map<std::string, std::string> getContactDetails(const dht::InfoHash&) const;
    std::optional<Contact> getContactInfo(const dht::InfoHash&) const;

    bool removeContact(const dht::InfoHash&, bool ban);
    bool removeContactConversation(const dht::InfoHash&);
    bool addContact(const dht::InfoHash&, bool confirmed = false, const std::string& conversationId = "");
    bool updateConversation(const dht::InfoHash& h, const std::string& conversationId);
    std::optional<Metadata::Change> setContactMetadata(const dht::InfoHash& h,
                                                       const std::string& writer,
                                                       const Metadata::Values& updates);

    /**
     * Merges copies of contacts received from other devices or the account server into the list
     * with Contact::merge(). Invalid copies are ignored. Changes are saved before clients and
     * other devices are notified. Returns false if the changes cannot be saved.
     */
    bool mergeContacts(const std::map<dht::InfoHash, Contact>& copies);

    bool setCertificateStatus(const std::string& cert_id, const dhtnet::tls::TrustStore::PermissionStatus status);

    bool setCertificateStatus(const std::shared_ptr<crypto::Certificate>& cert,
                              dhtnet::tls::TrustStore::PermissionStatus status,
                              bool local = true);

    dhtnet::tls::TrustStore::PermissionStatus getCertificateStatus(const std::string& cert_id) const
    {
        return trust_->getCertificateStatus(cert_id);
    }

    std::vector<std::string> getCertificatesByStatus(dhtnet::tls::TrustStore::PermissionStatus status) const
    {
        return trust_->getCertificatesByStatus(status);
    }

    bool isAllowed(const crypto::Certificate& crt, bool allowPublic) { return trust_->isAllowed(crt, allowPublic); }

    VerifyResult isValidAccountDevice(const crypto::Certificate& crt) const { return accountTrust_.verify(crt); }

    std::map<dht::InfoHash, Contact> getContacts() const;
    void setContacts(const std::map<dht::InfoHash, Contact>&);

    static std::map<dht::InfoHash, Contact> contactsFromPath(const std::filesystem::path& path);

    void saveContacts() const;

    const std::filesystem::path& path() const { return path_; }

    /* Contact requests */

    /** Inform of a new contact request. Returns true if the request should be immediatly accepted
     * (already a contact). invited is the sender-embedded invite timestamp ({} if not
     * present/known). */
    bool onTrustRequest(const dht::InfoHash& peer_account,
                        const std::shared_ptr<dht::crypto::PublicKey>& peer_device,
                        TimePoint received,
                        bool confirm,
                        const std::string& conversationId,
                        std::vector<uint8_t>&& payload,
                        TimePoint invited = {});
    std::vector<std::map<std::string, std::string>> getTrustRequests() const;
    std::map<std::string, std::string> getTrustRequest(const dht::InfoHash& from) const;
    void acceptConversation(const std::string& convId,
                            const std::string& deviceId = ""); // ToDO this is a bit dirty imho
    bool acceptTrustRequest(const dht::InfoHash& from);
    bool discardTrustRequest(const dht::InfoHash& from);
    bool discardTrustRequest(const dht::InfoHash& from, const std::string& conversationId, TimePoint declined);

    /* Devices */
    std::map<dht::PkId, KnownDevice> getKnownDevices() const;
    void foundAccountDevice(const dht::PkId& device,
                            const std::string& name = {},
                            const time_point& last_sync = time_point::min());
    bool foundAccountDevice(const std::shared_ptr<dht::crypto::Certificate>& crt,
                            const std::string& name = {},
                            const time_point& last_sync = time_point::min(),
                            bool notify = true);
    bool removeAccountDevice(const dht::PkId& device);
    void setAccountDeviceName(const dht::PkId& device, const std::string& name);
    std::string getAccountDeviceName(const dht::PkId& device) const;

    DeviceSync getSyncData() const;
    bool recordDeviceSync(const dht::PkId& device, const time_point& receivedAt);

private:
    const std::string accountId_;
    const std::filesystem::path path_;
    mutable std::mutex mutex_;
    // Serializes additions, removals, merges and metadata updates with their notifications, so that
    // clients and other devices observe them in order (e.g. no metadata signal after ContactRemoved).
    std::recursive_mutex notificationMutex_;
    std::map<dht::InfoHash, Contact> contacts_;
    std::map<dht::InfoHash, TrustRequest> trustRequests_;
    std::map<dht::InfoHash, KnownDevice> knownDevicesLegacy_;

    mutable std::mutex devicesMutex_;
    std::map<dht::PkId, KnownDevice> knownDevices_;

    // Trust store with account main certificate as the only CA
    dht::crypto::TrustList accountTrust_;
    // Trust store for to match peer certificates
    std::unique_ptr<dhtnet::tls::TrustStore> trust_;
    std::string accountUri_;

    OnChangeCallback callbacks_;

    struct ContactChange
    {
        dht::InfoHash id;
        std::optional<Contact> before;
        Contact after;
        /** Whether the latest addition or removal changed, or the state derived from it. */
        bool lifecycleChanged() const;
    };

    void loadContacts();
    /**
     * Time up to which pending requests from the peer are discarded after a change to `contact`:
     * all of them if it is active (they are moot) or banned (requests from banned peers are rejected),
     * and those sent before a plain removal, since the peer may have invited us again since then.
     */
    static TimePoint requestsDiscardedUntil(const Contact& contact);
    /** mutex_ held. Discards the trust request from `id` if it was sent up to `until`. */
    bool discardTrustRequestLocked(const dht::InfoHash& id, TimePoint until);
    /** Allows active contacts, bans banned ones and resets removed ones in the trust store. */
    void updateTrustStatus(const dht::InfoHash& id, const Contact& contact);
    /** Time for a new local addition or removal, in a later second than every event known for the contact. */
    static TimePoint nextEventTime(const Contact* contact);
    /** mutex_ held. Replaces contacts and saves them; on failure, restores the previous state. */
    std::optional<std::vector<ContactChange>> storeContactsLocked(const std::map<dht::InfoHash, Contact>& next);
    /** mutex_ not held. */
    void notifyContactChanges(const std::vector<ContactChange>& changes);
    bool saveContactsAtomically() const;
    void loadTrustRequests();

    void loadKnownDevices();
    void saveKnownDevices() const;

    /** Should be called only after onTrustRequest */
    void saveTrustRequests() const;
};

} // namespace jami

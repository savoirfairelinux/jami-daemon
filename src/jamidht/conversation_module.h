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

#include "jami.h"
#include "jamidht/account_manager.h"
#include "jamidht/conversation.h"
#include "jamidht/conversationrepository.h"
#include "jamidht/jami_contact.h"

#include <mutex>
#include <optional>
#include <msgpack.hpp>

namespace jami {
static constexpr const char MIME_TYPE_INVITE[] {"application/invite"};
static constexpr const char MIME_TYPE_GIT[] {"application/im-gitmessage-id"};
static constexpr const char MIME_TYPE_FILE_REQUEST[] {"application/file-request"};

class SIPCall;
class Conference;

struct SyncMsg
{
    DeviceSync ds;
    std::map<std::string, ConvInfo> c;
    std::map<std::string, ConversationRequest> cr;
    // p is conversation's preferences. It's not stored in c, as
    // we can update the preferences without touching any confInfo.
    std::map<std::string, std::map<std::string, std::string>> p;
    // Last displayed messages [[deprecated]]
    std::map<std::string, std::map<std::string, std::string>> ld;
    // Read & fetched status
    /*
     * {{ convId,
     *      { memberUri,, {
     *          {"fetch", "commitId"},
     *          {"fetched_ts", "timestamp"},
     *          {"read", "commitId"},
     *          {"read_ts", "timestamp"}
     *       }
     * }}
     */
    std::map<std::string, std::map<std::string, std::map<std::string, std::string>>> ms;
    MSGPACK_DEFINE(ds, c, cr, p, ld, ms)

    /**
     * Whether this message carries contact/conversation *list* state, i.e.
     * devices, trust requests, conversations or conversation requests.
     * Propagating such a change may require (re)connecting to devices that are
     * not currently connected. Other messages (account registers `ds.metadata`,
     * contacts `ds.peers`, preferences `p`, read/fetched status `ms`, deprecated
     * last-displayed `ld`) return false and only need to ride existing connections.
     *
     * Contacts in `ds.peers` are merged, so a message carrying only the contacts
     * that changed is safe. Additions and removals reach disconnected devices
     * independently: ContactList reports them through contactAdded/contactRemoved,
     * which bump the sync version (JamiAccount::onSyncListChanged).
     */
    bool affectsList() const { return !ds.devices.empty() || !ds.trust_requests.empty() || !c.empty() || !cr.empty(); }
};

using ChannelCb = std::function<bool(const std::shared_ptr<dhtnet::ChannelSocket>&)>;
using NeedSocketCb
    = std::function<void(const std::string&, const std::string&, ChannelCb&&, const std::string&, bool noNewSocket)>;
using SengMsgCb
    = std::function<uint64_t(const std::string&, const DeviceId&, std::map<std::string, std::string>, uint64_t)>;
using NeedsSyncingCb = std::function<void(std::shared_ptr<SyncMsg>&&)>;
using OneToOneRecvCb = std::function<void(const std::string&, const std::string&)>;

class ConversationModule
{
public:
    ConversationModule(std::shared_ptr<JamiAccount> account,
                       std::shared_ptr<AccountManager> accountManager,
                       NeedsSyncingCb&& needsSyncingCb,
                       SengMsgCb&& sendMsgCb,
                       NeedSocketCb&& onNeedSocket,
                       NeedSocketCb&& onNeedSwarmSocket,
                       OneToOneRecvCb&& oneToOneRecvCb,
                       bool autoLoadConversations = true);
    ~ConversationModule() = default;

    void setAccountManager(std::shared_ptr<AccountManager> accountManager);

    /**
     * Refresh information about conversations
     */
    void loadConversations();

    void initPresence();

    void loadSingleConversation(const std::string& convId);

#ifdef LIBJAMI_TEST
    void onBootstrapStatus(const std::function<void(std::string, Conversation::BootstrapStatus)>& cb);
    void onFetchCompleted(const std::function<void(const std::string&, const std::string&, bool)>& cb);
    void onCloneReady(const std::function<void(const std::string&)>& cb);
#endif

    void monitor();

    /**
     * Bootstrap swarm managers to other peers
     */
    void bootstrap(const std::string& convId = "");

    /**
     * Clear not removed fetch
     */
    void clearPendingFetch();

    /**
     * Reload requests from file
     */
    void reloadRequests();

    /**
     * Return all conversation's id (including syncing ones)
     */
    std::vector<std::string> getConversations() const;

    /**
     * Get related conversation with member
     * @param uri       The member to search for
     * @return the conversation id if found else empty
     */
    std::string getOneToOneConversation(const std::string& uri) const noexcept;

    /**
     * Replace linked conversation in contact's details
     * @param uri           Of the contact
     * @param oldConv       Current conversation
     * @param newConv
     * @return if replaced
     */
    bool updateConvForContact(const std::string& uri, const std::string& oldConv, const std::string& newConv);

    /**
     * Return conversation's requests
     */
    std::vector<std::map<std::string, std::string>> getConversationRequests() const;

    /**
     * Called when detecting a new trust request with linked one to one
     * @param uri               Sender's URI
     * @param conversationId    Related conversation's id
     * @param payload           VCard
     * @param received          Received time
     * @param invited           Sender-embedded invite timestamp (default: unset, meaning unknown)
     */
    void onTrustRequest(const std::string& uri,
                        const std::string& conversationId,
                        const std::vector<uint8_t>& payload,
                        TimePoint received,
                        TimePoint invited = {});

    /**
     * Called when receiving a new conversation's request
     * @param from      Sender
     * @param value     Conversation's request
     */
    void onConversationRequest(const std::string& from, const Json::Value& value);

    /**
     * Retrieve author of a conversation request
     * @param convId    Conversation's id
     * @return the author of the conversation request
     */
    std::string peerFromConversationRequest(const std::string& convId) const;

    /**
     * Called when a peer needs an invite for a conversation (generally after that they received
     * a commit notification for a conversation they don't have yet)
     * @param from
     * @param conversationId
     */
    void onNeedConversationRequest(const std::string& from, const std::string& conversationId);

    /**
     * Accept a conversation's request
     * @param convId
     * @param deviceId      If a trust request is accepted from a device (can help to sync)
     */
    void acceptConversationRequest(const std::string& conversationId, const std::string& deviceId = "");

    /**
     * Decline a conversation's request
     * @param convId
     */
    void declineConversationRequest(const std::string& conversationId);

    /**
     * Clone conversation from a member
     * @param conversationId
     * @param uri
     */
    void cloneConversationFrom(const std::string& conversationId, const std::string& uri);

    /**
     * Starts a new conversation
     * @param mode          Wanted mode
     * @param otherMember   If needed (one to one)
     * @return conversation's id
     */
    std::string startConversation(ConversationMode mode = ConversationMode::INVITES_ONLY,
                                  const dht::InfoHash& otherMember = {},
                                  const std::map<std::string, std::string>& feedProfile = {},
                                  bool inviteAllContacts = false,
                                  bool silentAutomaticInvites = false);
    void inviteNewContactToFeeds(const std::string& uri);

    /**
     * Create a collaborative document: a swarm repository of its own (mode
     * DOCUMENT), announced in @p parentConversationId, holding CRDT
     * checkpoints instead of messages. The creator is its only member and
     * admin; other members join when they receive its announcement.
     * @param parentConversationId  the conversation that announces it
     * @param mimeType              media type of what the document will hold
     * @return the document's repository id, empty on failure
     */
    std::string startDocument(const std::string& parentConversationId, const std::string& mimeType);

    /**
     * Clone a collaborative document from a member's devices.
     * The serving holder writes the `add` commit
     * at serve time, so the clone this device receives already contains its
     * invitation; the standard pending-conversation path then writes `join`.
     * Completion is reported through CollaborativeEditing::onRepositoryUpdated
     * rather than ConversationReady.
     * Every candidate is recorded as an authorized clone source, but the
     * fetch is only initiated from the first few: the fallback rounds walk
     * the rest, with backoff, if those fail.
     * @param documentId  the document's repository id
     * @param parentConversationId  active conversation that announced the document
     * @param candidates  members to clone from, in order of preference
     * @param reopen      allow an explicit open to restore a locally removed replica
     * @return false if automatic replication was declined or there is no source
     */
    bool cloneDocumentFrom(const std::string& parentConversationId,
                           const std::string& documentId,
                           const std::vector<std::string>& candidates,
                           bool reopen = true);

    /**
     * Whether a clone of this document is in progress (not waiting for a retry).
     * @param documentId  the document's repository id
     */
    bool isCloningDocument(const std::string& documentId);

    /**
     * Drop this device's replica of a collaborative document.The repository and
     * its swarm connections are torn down and the document is recorded as
     * removed so it is not recloned on restart.
     * @param documentId  the document's repository id
     */
    void removeDocumentReplica(const std::string& documentId);

    /**
     * Store an attachment in a held collaborative document and notify the
     * swarm of the commit that carries it.
     * @param documentId  the document's repository id
     * @param data        the attachment content
     * @return the attachment id (content hash), empty on failure
     */
    std::string addDocumentAttachment(const std::string& documentId, const std::vector<uint8_t>& data);

    void createCommit(const std::string& conversationId,
                      CommitMessage&& commitMessage,
                      bool announce = true,
                      OnCommitCb&& onCommit = {},
                      OnDoneCb&& cb = {});

    void sendMessage(const std::string& conversationId,
                     std::string message,
                     const std::string& replyTo = "",
                     bool announce = true,
                     OnCommitCb&& onCommit = {},
                     OnDoneCb&& cb = {});

    void editMessage(const std::string& conversationId, const std::string& newBody, const std::string& editedId);
    void reactToMessage(const std::string& conversationId, const std::string& newBody, const std::string& reactToId);

    /**
     * Add to the related conversation the call history message
     * @param uri           Peer number
     * @param duration_ms   The call duration in ms
     * @param reason
     */
    void addCallHistoryMessage(const std::string& uri, uint64_t duration_ms, const std::string& reason);

    // Received that a peer displayed a message
    bool onMessageDisplayed(const std::string& peer,
                            const std::string& conversationId,
                            const std::string& interactionId);
    std::map<std::string, std::map<std::string, std::map<std::string, std::string>>> convMessageStatus() const;

    /**
     * Load conversation's messages and emit SwarmLoaded.
     * If plugin chat handlers are registered, body-overwrite transforms are applied
     * after loading and SwarmMessageUpdated is emitted for each affected message.
     * @param conversationId    Conversation to load
     * @param fromMessage       Start loading from this message id (empty = latest)
     * @param n                 Max interactions to load (0 = default)
     * @return id of the operation
     */
    uint32_t loadConversation(const std::string& conversationId, const std::string& fromMessage = "", size_t n = 0);
    uint32_t loadSwarmUntil(const std::string& conversationId,
                            const std::string& fromMessage,
                            const std::string& toMessage);
    /**
     * Clear loaded interactions
     * @param conversationId
     */
    void clearCache(const std::string& conversationId);

    // File transfer
    /**
     * Returns related transfer manager
     * @param id        Conversation's id
     * @return nullptr if not found, else the manager
     */
    std::shared_ptr<TransferManager> dataTransfer(const std::string& id) const;

    /**
     * Get current transfer info
     * @return the TransferManager::info() result, or nullopt if the conversation is not loaded yet
     */
    std::optional<bool> fileTransferInfo(const std::string& conversationId,
                                         const std::string& fileId,
                                         std::string& path,
                                         int64_t& total,
                                         int64_t& progress);

    /**
     * Choose if we can accept channel request
     * @param member        Member to check
     * @param fileId        File transfer to check (needs to be waiting)
     * @param verifyShaSum  For debug only
     * @return if we accept the channel request
     */
    bool onFileChannelRequest(const std::string& conversationId,
                              const std::string& member,
                              const std::string& fileId,
                              bool verifyShaSum = true) const;

    /**
     * Ask conversation's members to send a file to this device
     * @param conversationId    Related conversation
     * @param interactionId     Related interaction
     * @param fileId            Related fileId
     * @param path              where to download the file
     */
    bool downloadFile(const std::string& conversationId,
                      const std::string& interactionId,
                      const std::string& fileId,
                      const std::string& path);

    // Sync
    /**
     * Sync conversations with detected peer
     */
    void syncConversations(const std::string& peer, const std::string& deviceId);

    /**
     * Detect new conversations and request from other devices
     * @param msg       Received data
     * @param peerId    Sender
     * @param deviceId
     */
    void onSyncData(const SyncMsg& msg, const std::string& peerId, const std::string& deviceId);

    /**
     * Check if we need to share infos with a contact
     * @param memberUri
     * @param deviceId
     */
    bool needsSyncingWith(const std::string& memberUri) const;

    /**
     * Notify that a peer fetched a commit
     * @note: this definitely remove the repository when needed (when we left and someone fetched
     * the information)
     * @param conversationId    Related conv
     * @param deviceId          Device who synced
     * @param commit            HEAD synced
     */
    void setFetched(const std::string& conversationId, const std::string& deviceId, const std::string& commit);

    /**
     * Launch fetch on new commit
     * @param peer              Who sent the notification
     * @param deviceId          Who sent the notification
     * @param conversationId    Related conversation
     * @param commitId          Commit to retrieve
     */
    void fetchNewCommits(const std::string& peer,
                         const std::string& deviceId,
                         const std::string& conversationId,
                         const std::string& commitId);

    // Conversation's member
    /**
     * Adds a new member to a conversation (this will triggers a member event + new message on success)
     * @param conversationId
     * @param contactUri
     * @param sendRequest   If we need to inform the peer (used for tests)
     * @param silent        Suppress recipient alerts for a feed invitation
     */
    void addConversationMember(const std::string& conversationId,
                               const dht::InfoHash& contactUri,
                               bool sendRequest = true,
                               bool silent = false);
    /**
     * Remove a member from a conversation (this will trigger a member event + new message on success)
     * @param conversationId
     * @param contactUri
     * @param isDevice
     */
    void removeConversationMember(const std::string& conversationId,
                                  const dht::InfoHash& contactUri,
                                  bool isDevice = false);
    /**
     * Vote for a role change or step down. Emit a member event and a message when applied.
     * @see libjami::promoteConversationMember(), libjami::demoteConversationMember()
     * @param promote       true to promote, false to demote
     */
    void changeConversationMemberRole(const std::string& conversationId, const dht::InfoHash& contactUri, bool promote);
    /**
     * Vote for a threshold and emit a profile update when applied.
     * @param conversationId
     * @param threshold     see libjami::setConversationApprovalThreshold()
     */
    void setConversationApprovalThreshold(const std::string& conversationId, const std::string& threshold);
    /**
     * Get the pending votes of a conversation
     * @param conversationId
     * @return one map per vote target, see ConversationRepository::votes()
     */
    std::vector<std::map<std::string, std::string>> getConversationVotes(const std::string& conversationId) const;
    /**
     * Get members
     * @param conversationId
     * @param includeBanned
     * @return a map of members with their role and details
     */
    std::vector<std::map<std::string, std::string>> getConversationMembers(const std::string& conversationId,
                                                                           bool includeBanned = false) const;
    /**
     * Get the permissions granted to the account in a conversation
     * @param conversationId
     * @return permission names, empty if the conversation is unknown
     */
    std::vector<std::string> getConversationPermissions(const std::string& conversationId) const;
    /**
     * Retrieve the number of interactions from interactionId to HEAD
     * @param convId
     * @param interactionId     "" for getting the whole history
     * @param authorUri         Stop when detect author
     * @return number of interactions since interactionId
     */
    uint32_t countInteractions(const std::string& convId,
                               const std::string& toId,
                               const std::string& fromId,
                               const std::string& authorUri) const;

    /**
     * Search in conversations via a filter
     * @param req       Id of the request
     * @param convId    Leave empty to search in all conversation, else add the conversation's id
     * @param filter    Parameters for the search
     * @note triggers messagesFound
     */
    void search(uint32_t req, const std::string& convId, const Filter& filter) const;

    // Conversation's infos management
    /**
     * Update metadatas from conversations (like title, avatar, etc)
     * @param conversationId
     * @param infos
     * @param sync              If we need to sync with others (used for tests)
     */
    void updateConversationInfos(const std::string& conversationId,
                                 const std::map<std::string, std::string>& infos,
                                 bool sync = true);
    std::map<std::string, std::string> conversationInfos(const std::string& conversationId) const;
    /**
     * Update user's preferences (like color, notifications, etc) to be synced across devices
     * @param conversationId
     * @param preferences
     */
    void setConversationPreferences(const std::string& conversationId, const std::map<std::string, std::string>& prefs);
    std::map<std::string, std::string> getConversationPreferences(const std::string& conversationId,
                                                                  bool includeCreated = false) const;
    /**
     * Retrieve all conversation preferences to sync with other devices
     */
    std::map<std::string, std::map<std::string, std::string>> convPreferences() const;
    // Get the map into a VCard format for storing
    std::vector<uint8_t> conversationVCard(const std::string& conversationId) const;

    bool isMemberBanned(const std::string& convId, const std::string& uri) const;
    bool isDeviceBanned(const std::string& convId, const std::string& deviceId) const;
    bool isPeerAuthorized(const std::string& convId,
                          const std::string& uri,
                          const std::string& deviceId,
                          bool includeInvited = false) const;

    /**
     * Check whether a device certificate belongs to a confirmed member of any active,
     * locally loaded conversation.
     */
    bool isPeerAuthorizedByConversation(const dht::crypto::Certificate& certificate) const;

    /**
     * Read-only channel pre-checks for lazy clones. The add commit is
     * written only when actually serving the clone.
     */
    bool mayServeDocument(const std::string& documentId, const std::string& uri, const std::string& deviceId) const;
    bool mayServeFeed(const std::string& feedId, const std::string& uri, const std::string& deviceId) const;
    bool isPeerAuthorizedForGit(const std::string& convId, const std::string& uri, const std::string& deviceId) const;

    /**
     * Stage the add commit before serving a first clone to a locally invited
     * feed subscriber or an eligible member of a document's parent swarm.
     */
    void authorizeLazyPeer(const std::string& convId,
                           const std::string& uri,
                           const std::string& deviceId,
                           std::function<void(bool)>&& cb);

    // Remove swarm
    /**
     * Remove one to one conversations related to a contact
     * @param uri       Of the contact
     * @param ban       If banned
     * @param requestsUntil Pending requests from the contact received up to this time are declined
     */
    void removeContact(const std::string& uri, bool ban, TimePoint requestsUntil = TimePoint::max());

    /**
     * Remove a conversation, but not the contact
     * @param conversationId
     * @return if successfully removed
     */
    bool removeConversation(const std::string& conversationId);
    /**
     * Search for an existing one-to-one conversation
     * that exactly matches the given set of member URIs.
     * @param excludedConversationId   Conversation ID to be ignored during the search.
     * @param targetUris               The set of member URIs that must match exactly.
     * @return The ID of the matching conversation if found, otherwise an empty string.
     */
    std::string findMatchingOneToOneConversation(const std::string& excludedConversationId,
                                                 const std::set<std::string>& targetUris) const;
    /**
     * Check if we're hosting a specific conference
     * @param conversationId (empty to search all conv)
     * @param confId
     * @return true if hosting this conference
     */
    bool isHosting(const std::string& conversationId, const std::string& confId) const;
    /**
     * Return active calls
     * @param convId        Which conversation to choose
     * @return {{"id":id}, {"uri":uri}, {"device":device}}
     */
    std::vector<std::map<std::string, std::string>> getActiveCalls(const std::string& conversationId) const;
    /**
     * Call the conversation
     * @param url       Url to call (swarm:conversation or swarm:conv/account/device/conf to join)
     * @param mediaList The media list
     * @param cb        Callback to pass which device to call (called in the same thread)
     * @return call if a call is started, else nullptr
     */
    std::shared_ptr<SIPCall> call(
        const std::string& url,
        const std::vector<libjami::MediaMap>& mediaList,
        std::function<void(const std::string&, const DeviceId&, const std::shared_ptr<SIPCall>&)>&& cb);
    void hostConference(const std::string& conversationId,
                        const std::string& confId,
                        const std::string& callId,
                        const std::vector<libjami::MediaMap>& mediaList = {});
    std::shared_ptr<Conference> hostExternalMediaConference(const std::string& conversationId,
                                                            const std::string& confId,
                                                            std::function<void()> onShutdown);
    bool announceHostedConference(const std::string& conversationId,
                                  const std::shared_ptr<Conference>& conf,
                                  std::function<void()> onShutdown = {},
                                  bool announceCreated = false);

    // The following methods modify what is stored on the disk
    static void saveConvInfos(const std::string& accountId, const std::map<std::string, ConvInfo>& conversations);
    static void saveConvInfosToPath(const std::filesystem::path& path,
                                    const std::map<std::string, ConvInfo>& conversations);
    static void saveConvRequests(const std::string& accountId,
                                 const std::map<std::string, ConversationRequest>& conversationsRequests);
    static void saveConvRequestsToPath(const std::filesystem::path& path,
                                       const std::map<std::string, ConversationRequest>& conversationsRequests);

    static std::map<std::string, ConvInfo> convInfos(const std::string& accountId);
    static std::map<std::string, ConvInfo> convInfosFromPath(const std::filesystem::path& path);
    static std::map<std::string, ConversationRequest> convRequests(const std::string& accountId);
    static std::map<std::string, ConversationRequest> convRequestsFromPath(const std::filesystem::path& path);
    void addConvInfo(const ConvInfo& info);

    /**
     * Get a conversation
     * @param convId
     */
    std::shared_ptr<Conversation> getConversation(const std::string& convId);
    /**
     * Return current git socket used for a conversation
     * @param deviceId          Related device
     * @param conversationId    Related conversation
     * @return the related socket
     */
    std::shared_ptr<dhtnet::ChannelSocket> gitSocket(std::string_view deviceId, std::string_view convId) const;
    /** If @p expected is set, only remove the socket if it is still the registered one. */
    void removeGitSocket(std::string_view deviceId,
                         std::string_view convId,
                         const std::shared_ptr<dhtnet::ChannelSocket>& expected = {});
    /**
     * Clear all connection (swarm channels)
     */
    void shutdownConnections();
    /**
     * Add a swarm connection
     * @param conversationId
     * @param socket
     */
    void addSwarmChannel(const std::string& conversationId, std::shared_ptr<dhtnet::ChannelSocket> socket);
    /**
     * Notify conversations that a new device is connected.
     * This allows the DRT to decide whether to open a swarm channel.
     * @param peerUri   The URI of the peer who owns the device
     * @param deviceId  The device that connected
     */
    void addKnownDevice(const std::string& peerUri, const DeviceId& deviceId);

    /**
     * Triggers a bucket maintainance for DRTs
     */
    void connectivityChanged();

    /**
     * Get Typers object for a conversation
     * @param convId
     * @return the Typer object
     */
    std::shared_ptr<Typers> getTypers(const std::string& convId);

private:
    class Impl;
    std::shared_ptr<Impl> pimpl_;
};

} // namespace jami

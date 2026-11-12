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

#pragma once

#include "jamidht/commit_message.h"
#include "jamidht/conversationrepository.h"
#include "jamidht/gitsocket.h"
#include "conversationrepository.h"
#include "swarm/swarm_protocol.h"
#include "jami/conversation_interface.h"
#include "jamidht/typers.h"
#include "string_utils.h"
#include "timestamp.h"

#include <json/json.h>
#include <msgpack.hpp>

#include <chrono>
#include <functional>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <set>

#include <asio.hpp>

namespace dhtnet {
class ChannelSocket;
} // namespace dhtnet

namespace jami {

namespace ConversationMapKeys {
static constexpr const char* ID {"id"};
static constexpr const char* CREATED {"created"};
static constexpr const char* REMOVED {"removed"};
static constexpr const char* ERASED {"erased"};
static constexpr const char* MEMBERS {"members"};
static constexpr const char* LAST_DISPLAYED {"lastDisplayed"};
static constexpr const char* RECEIVED {"received"};
static constexpr const char* DECLINED {"declined"};
static constexpr const char* FROM {"from"};
static constexpr const char* CONVERSATIONID {"conversationId"};
static constexpr const char* METADATAS {"metadatas"};
static constexpr const char* MODE {"mode"};
static constexpr const char* PARENT {"parent"};
// Millisecond-resolution variants. Legacy keys above keep carrying seconds
// so that older devices (which ignore unknown keys) remain compatible.
static constexpr const char* CREATED_MS {"createdMs"};
static constexpr const char* REMOVED_MS {"removedMs"};
static constexpr const char* ERASED_MS {"erasedMs"};
static constexpr const char* RECEIVED_MS {"receivedMs"};
static constexpr const char* DECLINED_MS {"declinedMs"};
static constexpr const char* INVITED {"invited"};
static constexpr const char* INVITE_ALL_CONTACTS {"inviteAllContacts"};
static constexpr const char* SILENT {"silent"};
static constexpr const char* SILENT_INVITES {"silentInvites"};
static constexpr const char* SILENT_AUTOMATIC_INVITES {"silentAutomaticInvites"};
} // namespace ConversationMapKeys

namespace ConversationDirectories {
static constexpr std::string_view PREFERENCES {"preferences"};
static constexpr std::string_view STATUS {"status"};
static constexpr std::string_view SENDING {"sending"};
static constexpr std::string_view FETCHED {"fetched"};
static constexpr std::string_view ACTIVE_CALLS {"activeCalls"};
static constexpr std::string_view HOSTED_CALLS {"hostedCalls"};
static constexpr std::string_view CACHED {"cached"};
static constexpr std::string_view MOBILE_NODES {"mobileNodes"};
} // namespace ConversationDirectories

namespace ConversationPreferences {
static constexpr const char* HOST_CONFERENCES = "hostConferences";
}

struct MobileNodeTarget
{
    NodeId device;
    std::string uri;
};

class JamiAccount;
class ConversationRepository;
class TransferManager;
enum class ConversationMode;

/**
 * A ConversationRequest is a request which corresponds to a trust request, but for conversations
 * It's signed by the sender and contains the members list, the conversationId, and the metadatas
 * such as the conversation's vcard, etc. (TODO determine)
 * Transmitted via the UDP DHT
 */
struct ConversationRequest
{
    std::string conversationId;
    std::string from;
    std::map<std::string, std::string> metadatas;

    TimePoint received {};
    TimePoint declined {};
    bool silent {false};

    ConversationRequest() = default;
    ConversationRequest(const Json::Value& json);

    Json::Value toJson() const;
    std::map<std::string, std::string> toMap() const;

    bool operator==(const ConversationRequest& o) const
    {
        auto m = toMap();
        auto om = o.toMap();
        return m.size() == om.size() && std::equal(m.begin(), m.end(), om.begin());
    }

    bool isOneToOne() const
    {
        try {
            return metadatas.at("mode") == "0";
        } catch (...) {
        }
        return true;
    }

    ConversationMode mode() const
    {
        try {
            return to_enum<ConversationMode>(metadatas.at("mode"));
        } catch (...) {
        }
        return ConversationMode::ONE_TO_ONE;
    }

    // Hand-written msgpack serialization (replaces MSGPACK_DEFINE_MAP) to emit
    // dual keys: legacy seconds (received/declined) + milliseconds (receivedMs/declinedMs).
    // Readers prefer the ms keys and fall back to seconds * 1000.
    template<typename Packer>
    void msgpack_pack(Packer& pk) const
    {
        int64_t receivedSec = toSecondsSinceEpoch(received);
        int64_t declinedSec = toSecondsSinceEpoch(declined);
        int64_t receivedMs = toMillisecondsSinceEpoch(received);
        int64_t declinedMs = toMillisecondsSinceEpoch(declined);
        msgpack::type::make_define_map(ConversationMapKeys::FROM,
                                       from,
                                       ConversationMapKeys::CONVERSATIONID,
                                       conversationId,
                                       ConversationMapKeys::METADATAS,
                                       metadatas,
                                       ConversationMapKeys::RECEIVED,
                                       receivedSec,
                                       ConversationMapKeys::DECLINED,
                                       declinedSec,
                                       ConversationMapKeys::RECEIVED_MS,
                                       receivedMs,
                                       ConversationMapKeys::DECLINED_MS,
                                       declinedMs,
                                       ConversationMapKeys::SILENT,
                                       silent)
            .msgpack_pack(pk);
    }
    void msgpack_unpack(const msgpack::object& o);
    void msgpack_object(msgpack::object* o, msgpack::zone& z) const;
};

struct ConvInfo
{
    std::string id {};
    TimePoint created {};
    TimePoint removed {};
    TimePoint erased {};
    std::set<std::string> members;
    std::string lastDisplayed {};
    ConversationMode mode {0};
    std::string parent {};
    // Last time we explicitly (re-)invited a given peer (via addConversationMember()/
    // sendTrustRequest()), keyed by peer URI. For feeds this also authorizes
    // staging a repository invitation when the peer first clones.
    std::map<std::string, TimePoint> invited {};
    std::set<std::string> silentInvites;
    bool inviteAllContacts {false};
    bool silentAutomaticInvites {false};

    ConvInfo() = default;
    ConvInfo(const ConvInfo&) = default;
    ConvInfo(ConvInfo&&) = default;
    ConvInfo(const std::string& id)
        : id(id) {};
    explicit ConvInfo(const Json::Value& json);

    bool isRemoved() const { return removed >= created; }

    ConvInfo& operator=(const ConvInfo&) = default;
    ConvInfo& operator=(ConvInfo&&) = default;

    Json::Value toJson() const;
    void setInvitation(const std::string& uri, TimePoint sent, bool silent = false);
    bool mergeInvitations(const ConvInfo& other);

    // Hand-written msgpack serialization (replaces MSGPACK_DEFINE_MAP) to emit
    // dual keys: legacy seconds (created/removed/erased) + milliseconds
    // (createdMs/removedMs/erasedMs). Readers prefer the ms keys and fall back
    // to seconds * 1000.
    template<typename Packer>
    void msgpack_pack(Packer& pk) const
    {
        int64_t createdSec = toSecondsSinceEpoch(created);
        int64_t removedSec = toSecondsSinceEpoch(removed);
        int64_t erasedSec = toSecondsSinceEpoch(erased);
        int64_t createdMs = toMillisecondsSinceEpoch(created);
        int64_t removedMs = toMillisecondsSinceEpoch(removed);
        int64_t erasedMs = toMillisecondsSinceEpoch(erased);
        std::map<std::string, int64_t> invitedMs;
        for (const auto& [uri, t] : invited)
            invitedMs[uri] = toMillisecondsSinceEpoch(t);
        msgpack::type::make_define_map(ConversationMapKeys::ID,
                                       id,
                                       ConversationMapKeys::CREATED,
                                       createdSec,
                                       ConversationMapKeys::REMOVED,
                                       removedSec,
                                       ConversationMapKeys::ERASED,
                                       erasedSec,
                                       ConversationMapKeys::MEMBERS,
                                       members,
                                       ConversationMapKeys::LAST_DISPLAYED,
                                       lastDisplayed,
                                       ConversationMapKeys::MODE,
                                       mode,
                                       ConversationMapKeys::PARENT,
                                       parent,
                                       ConversationMapKeys::CREATED_MS,
                                       createdMs,
                                       ConversationMapKeys::REMOVED_MS,
                                       removedMs,
                                       ConversationMapKeys::ERASED_MS,
                                       erasedMs,
                                       ConversationMapKeys::INVITED,
                                       invitedMs,
                                       ConversationMapKeys::INVITE_ALL_CONTACTS,
                                       inviteAllContacts,
                                       ConversationMapKeys::SILENT_INVITES,
                                       silentInvites,
                                       ConversationMapKeys::SILENT_AUTOMATIC_INVITES,
                                       silentAutomaticInvites)
            .msgpack_pack(pk);
    }
    void msgpack_unpack(const msgpack::object& o);
    void msgpack_object(msgpack::object* o, msgpack::zone& z) const;
};

using OnPullCb = std::function<void(bool fetchOk)>;
using OnLoadMessages = std::function<void(std::vector<libjami::SwarmMessage>&& messages)>;
using OnCommitCb = std::function<void(const std::string&)>;
using OnDoneCb = std::function<void(bool, const std::string&)>;
using OnMembersChanged = std::function<void(const std::set<std::string>&)>;
using DeviceId = dht::PkId;
using GitSocketList = std::map<DeviceId, GitSocket>;
using ChannelCb = std::function<bool(const std::shared_ptr<dhtnet::ChannelSocket>&)>;
using NeedSocketCb
    = std::function<void(const std::string&, const std::string&, ChannelCb&&, const std::string&, bool noNewSocket)>;

class Conversation : public std::enable_shared_from_this<Conversation>
{
public:
    Conversation(const std::shared_ptr<JamiAccount>& account,
                 ConversationMode mode,
                 const std::string& otherMember = "");
    Conversation(const std::shared_ptr<JamiAccount>& account, const std::string& conversationId = "");
    Conversation(const std::shared_ptr<JamiAccount>& account,
                 const std::string& remoteDevice,
                 const std::string& conversationId);
    ~Conversation();

    /**
     * Print the state of the DRT linked to the conversation
     */
    void monitor();

#ifdef LIBJAMI_TEST
    enum class BootstrapStatus { FAILED, FALLBACK, SUCCESS };
    /**
     * Used by the tests to get whenever the DRT is connected/disconnected
     */
    void onBootstrapStatus(const std::function<void(std::string, BootstrapStatus)>& cb);

    std::vector<libjami::SwarmMessage> loadMessagesSync(const LogOptions& options);
    void announce(const std::vector<std::map<std::string, std::string>>& commits, bool commitFromSelf = false);
    void announce(const std::string& commitId, bool commitFromSelf = false);

    /**
     * Construct a Conversation directly from a repository and its commits, forwarding to the
     * corresponding Conversation::Impl constructor. Used by the tests to open a conversation while
     * initializing the active-calls list from the given commits (as the daemon does after a clone).
     */
    Conversation(std::unique_ptr<ConversationRepository>&& repository,
                 const std::shared_ptr<JamiAccount>& account,
                 std::vector<ConversationCommit>&& commits = {});
#endif

    /**
     * Bootstrap swarm manager to other peers
     * @param onBootstrapped     Callback called when connection is established successfully
     * @param knownDevices       Optional list of live devices to seed the DRT with.
     *                           Normally empty: candidates are fed by the per-device
     *                           presence monitoring through addKnownDevices().
     */
    void bootstrap(std::function<void()> onBootstrapped, const std::vector<DeviceId>& knownDevices = {});

    /**
     * Add known devices to the swarm manager
     * @param devices
     * @param memberUri
     */
    void addKnownDevices(const std::vector<DeviceId>& devices, const std::string& memberUri);

    /**
     * Proactively connect a device in the swarm, bypassing DRT bucket checks.
     * Used when a TCP link to the device already exists.
     * @param deviceId
     */
    void connectNode(const DeviceId& deviceId);

    /**
     * Refresh active calls.
     * @note: If the host crash during a call, when initializing, we need to update
     * and commit all the crashed calls
     * @return  Commits added
     */
    std::vector<std::string> commitsEndedCalls();

    void onMembersChanged(OnMembersChanged&& cb);

    /**
     * Set the callback that will be called whenever a new socket will be needed
     * @param cb
     */
    void onNeedSocket(NeedSocketCb cb);
    /**
     * Add swarm connection to the DRT
     * @param channel       Related channel
     */
    void addSwarmChannel(std::shared_ptr<dhtnet::ChannelSocket> channel);

    /**
     * Get conversation's id
     * @return conversation Id
     */
    std::string id() const;

    // Member management
    /**
     * Add conversation member
     * @param uri   Member to add
     * @param cb    On done cb
     */
    void addMember(const std::string& contactUri, const OnDoneCb& cb = {}, bool allowUnban = true);
    void removeMember(const std::string& contactUri, bool isDevice, const OnDoneCb& cb = {});
    /**
     * Vote to promote a member to admin or to demote an admin, and apply the change once
     * enough admins voted. Demoting oneself steps down without a vote.
     * @param contactUri    Member whose role changes
     * @param promote       true to promote, false to demote
     * @param cb            On done cb, with the last commit (vote or role change)
     */
    void changeMemberRole(const std::string& contactUri, bool promote, const OnDoneCb& cb = {});
    /**
     * Vote for a new approval threshold, and store it once enough admins voted under the
     * current one
     * @param threshold     "percent/<1-100>"
     * @param cb            On done cb, with the last commit (vote or threshold change)
     */
    void setApprovalThreshold(const std::string& threshold, const OnDoneCb& cb = {});
    /**
     * @return pending votes, see ConversationRepository::votes()
     */
    std::vector<std::map<std::string, std::string>> votes() const;
    /**
     * @param includeInvited        If we want invited members
     * @param includeLeft           If we want left members
     * @param includeBanned         If we want banned members
     * @return a vector of member details:
     * {
     *  "uri":"xxx",
     *  "role":"member/admin/invited",
     *  "lastDisplayed":"id"
     *  ...
     * }
     */
    std::vector<std::map<std::string, std::string>> getMembers(bool includeInvited = false,
                                                               bool includeLeft = false,
                                                               bool includeBanned = false) const;

    /**
     * @param filter           If we want to remove one member
     * @param filteredRoles    If we want to ignore some roles
     * @return members' uris
     */
    std::set<std::string> memberUris(std::string_view filter = {},
                                     const std::set<MemberRole>& filteredRoles = {MemberRole::INVITED,
                                                                                  MemberRole::LEFT,
                                                                                  MemberRole::BANNED}) const;

    std::vector<std::map<std::string, std::string>> getTrackedMembers() const;

    /**
     * Get peers to sync with. This is mostly managed by the DRT
     * @return all connected nodes and nodes with a git socket
     */
    std::vector<NodeId> peersToSyncWith() const;
    /**
     * Get the mobile nodes this device is responsible for waking up
     * when a new message must be synced. Mobile nodes are not actively
     * connected to the DRT, so they are notified via a DHT message
     * (converted to a push notification by the proxy).
     * @return mobile nodes we are closer to than any connected node
     */
    std::vector<MobileNodeTarget> mobileNodesToNotify() const;
    /**
     * Check if we're at least connected to one node
     * @return if the DRT is connected
     */
    bool isBootstrapped() const;
    /**
     * Retrieve the uri from a deviceId
     * @note used by swarm manager (peersToSyncWith)
     * @param deviceId
     * @return corresponding issuer
     */
    std::string uriFromDevice(const std::string& deviceId) const;

    /**
     * The devices recorded in the repository, per member.
     * @return member uri -> that member's device ids
     */
    std::map<std::string, std::vector<DeviceId>> memberDevices() const;

    /**
     * Join a conversation
     * @return commit id to send
     */
    std::string join();

    /**
     * Test if an URI is a member
     * @param uri       URI to test
     * @return true if uri is a member
     */
    bool isMember(const std::string& uri, bool includeInvited = false) const;
    bool isMemberBanned(const std::string& uri) const;
    bool isDeviceBanned(const std::string& deviceId) const;

    /**
     * Get the permissions granted to a member
     * @param uri   Member to check
     * @return permission names, empty if uri is not a member
     */
    std::vector<std::string> permissions(const std::string& uri) const;

    /**
     * Check if a device is authorized to clone or interact with the conversation.
     * Assumption: the deviceId must already be a confirmed device of the user.
     * @param uri               URI of the user
     * @param deviceId          Device id to check
     * @param includeInvited    If true, consider invited members as authorized.
     */
    bool isPeerAuthorized(const std::string& uri, const std::string& deviceId, bool includeInvited = false) const;

    /**
     * Check whether a device certificate belongs to a confirmed, non-banned member.
     * The device certificate is verified against the member certificate stored in the repository.
     */
    bool isPeerCertificateAuthorized(const dht::crypto::Certificate& certificate) const;

    void createCommit(CommitMessage&& message, OnCommitCb&& onCommit = {}, OnDoneCb&& cb = {});

    /**
     * Get a range of messages
     * @param cb        The callback when loaded
     * @param options   The log options
     */
    void loadMessages(const OnLoadMessages& cb, const LogOptions& options);
    /**
     * For every loaded TEXT message that has no bodyOverwrite in pluginData, runs the plugin
     * ChatServicesManager transform to obtain one.  If the plugin produces a bodyOverwrite,
     * stores it in pluginData and emits SwarmMessageUpdated for the affected message
     * (edition commits signal the original message; originals signal themselves).
     * No-op when no plugin chat handlers are registered.
     */
    void loadMissingBodyOverwrites() const;
    /**
     * Drops all bodyOverwrite entries from the loaded message history, then calls
     * loadMissingBodyOverwrites() to re-derive them from scratch via the plugin transform.
     * Use when plugin chat handlers are reloaded or their transform logic has changed.
     */
    void reloadBodyOverwriteMessages() const;
    /**
     * Stores or clears the plugin-provided bodyOverwrite for a single message.
     * An empty bodyOverwrite sets the entry to "" (marks the message as processed with no
     * overwrite, preventing reprocessing); a non-empty value replaces it.
     * If messageId refers to an edition commit, SwarmMessageUpdated is emitted for the
     * original message (the one clients display); otherwise it is emitted for messageId itself.
     * @param messageId     Id of the message (original or edition commit) to update.
     * @param bodyOverwrite Plugin-transformed body text, or empty to clear the override.
     */
    void updateMessageBodyOverwrite(const std::string& messageId, const std::string& bodyOverwrite) const;
    /**
     * Removes all bodyOverwrite entries from every message in the loaded history and emits
     * SwarmMessageUpdated for each affected message so clients revert to the original
     * body.  Edition commits are resolved to their original message before signalling.
     */
    void clearBodyOverwrites() const;
    /**
     * Clear all cached messages
     */
    void clearCache();
    /**
     * Check if a commit exists in the repository
     * @param commitId The commit id to check
     * @return true if the commit was found, false if not or if an error occurred
     */
    bool hasCommit(const std::string& commitId) const;
    /**
     * Retrieve one commit
     * @param   commitId
     * @return  The commit if found
     */
    std::optional<ConversationCommit> getCommit(const std::string& commitId) const;
    /**
     * List every collaborative document announced in this conversation, by scanning the
     * repository for COLLAB_DOC commits rather than the loaded message history. Lets a
     * client show the editable documents without first paging in the (possibly old)
     * announcing messages.
     * @return  one map per COLLAB_DOC commit ("uri" = document id, "displayName",
     *          "mimeType", "author", "timestamp"), newest first
     */
    std::vector<std::map<std::string, std::string>> collaborativeDocuments() const;
    /**
     * Get last commit id
     * @return last commit id
     */
    std::string lastCommitId() const;

    /**
     * Fetch and merge from peer
     * @param deviceId  Peer device
     * @param cb        On pulled callback
     * @param commitId  Commit id that triggered this fetch
     * @return true if callback will be called later
     */
    bool pull(const std::string& deviceId, OnPullCb&& cb, std::string commitId = "");
    /**
     * Fetch new commits and re-ask for waiting files
     * @param member
     * @param deviceId
     * @param cb        cf pull()
     * @param commitId  cf pull()
     */
    void sync(const std::string& member, const std::string& deviceId, OnPullCb&& cb, std::string commitId = "");

    /**
     * Generate an invitation to send to new contacts
     * @param sent  timestamp of the explicit action that caused this invite to be (re)sent
     *              (e.g. addConversationMember()). Callers that merely relay/resend an
     *              already-generated invite must pass the originally recorded timestamp.
     * @param silent  Whether the invitation requests suppression of alerts
     * @return the invite to send
     */
    std::map<std::string, std::string> generateInvitation(TimePoint sent, bool silent = false) const;

    /**
     * Leave a conversation
     * @return commit id to send
     */
    std::string leave();

    /**
     * Set a conversation as removing (when loading convInfo and still not sync)
     * @todo: not a big fan to see this here. can be set in the constructor
     * cause it's used by jamiaccount when loading conversations
     */
    void setRemovingFlag();

    /**
     * Check if we are removing the conversation
     * @return true if left the room
     */
    bool isRemoving();

    /**
     * Erase all related datas
     */
    void erase();

    /**
     * Get conversation's mode
     * @return the mode
     */
    ConversationMode mode() const;

    /**
     * For a collaborative document (mode DOCUMENT), the id of the conversation
     * that announced it, read from the initial commit.
     * @return empty for any other mode
     */
    std::string parentConversationId() const;

    /**
     * For a collaborative document, the MIME type of what it holds, read from
     * the initial commit.
     * @return empty for any other mode
     */
    std::string documentMimeType() const;

    /**
     * For a collaborative document, every CRDT update persisted in the
     * repository, oldest first: the base64-encoded lines of the body of each
     * checkpoint commit, in the order they must be replayed.
     */
    std::vector<std::string> documentUpdates() const;

    /**
     * Same as documentUpdates() but only up to (and including) the given
     * commit, to rebuild the document as it was at that point.
     * @return std::nullopt when the commit is unknown, as opposed to an empty
     *         document at a known commit
     */
    std::optional<std::vector<std::string>> documentUpdatesAt(const std::string& commitId) const;

    /**
     * For a collaborative document, its persisted history: one map per
     * checkpoint commit, newest first, with keys "id", "author", "device",
     * "timestamp" and "deltas" (the number of updates the checkpoint carries).
     * @param max  stop after this many entries; 0 for no limit
     */
    std::vector<std::map<std::string, std::string>> documentHistory(size_t max) const;

    /**
     * For a collaborative document, store an attachment and announce the
     * commit to the swarm.
     * @return {attachmentId, commitId}; commitId is empty when the same
     *         content was already attached (nothing new to announce) and both
     *         are empty on failure
     */
    std::pair<std::string, std::string> addDocumentAttachment(const std::vector<uint8_t>& data);

    /**
     * For a collaborative document, read an attachment's content at HEAD.
     */
    std::vector<uint8_t> documentAttachment(const std::string& attachmentId) const;

    /**
     * For a collaborative document, list the attachment ids present at HEAD.
     */
    std::vector<std::string> documentAttachmentIds() const;

    /**
     * One to one util, get initial members
     * @return initial members
     */
    std::vector<std::string> getInitialMembers() const;
    bool isInitialMember(const std::string& uri) const;

    /**
     * Change repository's infos
     * @param map       New infos (supported keys: title, description, avatar)
     * @param cb        On commited
     */
    void updateInfos(const std::map<std::string, std::string>& map, const OnDoneCb& cb = {});

    /**
     * Change user's preferences
     * @param map       New preferences
     */
    void updatePreferences(const std::map<std::string, std::string>& map);

    /**
     * Retrieve current infos (title, description, avatar, mode)
     * @return infos
     */
    std::map<std::string, std::string> infos() const;
    /**
     * Retrieve current preferences (color, notification, etc)
     * @param includeLastModified       If we want to know when the preferences were modified
     * @return preferences
     */
    std::map<std::string, std::string> preferences(bool includeLastModified) const;
    std::vector<uint8_t> vCard() const;

    /////// File transfer

    /**
     * Access to transfer manager
     */
    std::shared_ptr<TransferManager> dataTransfer() const;

    /**
     * Choose if we can accept channel request
     * @param member        member to check
     * @param fileId        file transfer to check (needs to be waiting)
     * @param verifyShaSum  for debug only
     * @return if we accept the channel request
     */
    bool onFileChannelRequest(const std::string& member,
                              const std::string& fileId,
                              std::filesystem::path& path,
                              std::string& sha3sum) const;
    /**
     * Adds a file to the waiting list and ask members
     * @param interactionId     Related interaction id
     * @param fileId            Related id
     * @param path              Destination
     * @param member            Member if we know from who to pull file
     * @param deviceId          Device if we know from who to pull file
     * @return id of the file
     */
    bool downloadFile(const std::string& interactionId,
                      const std::string& fileId,
                      const std::string& path,
                      const std::string& member = "",
                      const std::string& deviceId = "");

    /**
     * Reset fetched information
     */
    void clearFetched();
    /**
     * Store information about who fetch or not. This simplify sync (sync when a device without the
     * last fetch is detected)
     * @param deviceId
     * @param commitId
     */
    void hasFetched(const std::string& deviceId, const std::string& commitId);

    /**
     * Store last read commit (returned in getMembers)
     * @param uri               Of the member
     * @param interactionId     Last interaction displayed
     * @return if updated
     */
    bool setMessageDisplayed(const std::string& uri, const std::string& interactionId);
    /**
     * Retrieve last displayed and fetch status per member
     * @return A map with the following structure:
     * {uri, {
     *          {"fetch", "commitId"},
     *          {"fetched_ts", "timestamp"},
     *          {"read", "commitId"},
     *          {"read_ts", "timestamp"}
     *       }
     * }
     */
    std::map<std::string, std::map<std::string, std::string>> messageStatus() const;
    /**
     * Update fetch/read status
     * @param messageStatus     A map with the following structure:
     * {uri, {
     *          {"fetch", "commitId"},
     *          {"fetched_ts", "timestamp"},
     *          {"read", "commitId"},
     *          {"read_ts", "timestamp"}
     *       }
     * }
     */
    void updateMessageStatus(const std::map<std::string, std::map<std::string, std::string>>& messageStatus);
    void onMessageStatusChanged(
        const std::function<void(const std::map<std::string, std::map<std::string, std::string>>&)>& cb);
    /**
     * Retrieve how many interactions there is from HEAD to interactionId
     * @param toId      "" for getting the whole history
     * @param fromId    "" => HEAD
     * @param authorURI author to stop counting
     * @return number of interactions since interactionId
     */
    uint32_t countInteractions(const std::string& toId,
                               const std::string& fromId = "",
                               const std::string& authorUri = "") const;
    /**
     * Search in the conversation via a filter
     * @param req       Id of the request
     * @param filter    Parameters for the search
     * @param flag      To check when search is finished
     * @note triggers messagesFound
     */
    void search(uint32_t req, const Filter& filter, const std::shared_ptr<std::atomic_int>& flag) const;
    /**
     * Host a conference in the conversation
     * @note the message must have "confId"
     * @note Update hostedCalls_ and commit in the conversation
     * @param message       message to commit
     * @param cb            callback triggered when committed
     */
    void hostConference(CommitMessage&& message, OnDoneCb&& cb = {});
    /**
     * Announce the end of a call
     * @note the message must have "confId"
     * @note called when conference is finished
     * @param message       message to commit
     * @param cb            callback triggered when committed
     */
    void removeActiveConference(CommitMessage&& message, OnDoneCb&& cb = {});
    /**
     * Check if we're currently hosting this conference
     * @param confId
     * @return true if hosting
     */
    bool isHosting(const std::string& confId) const;
    /**
     * Return current detected calls
     * @return a vector of map with the following keys: "id", "uri", "device"
     */
    std::vector<std::map<std::string, std::string>> currentCalls() const;

    /**
     * Git operations will need a ChannelSocket for cloning/fetching commits
     * Because libgit2 is a C library, we store the pointer in the corresponding conversation
     * and the GitTransport will inject to libgit2 whenever needed
     */
    std::shared_ptr<dhtnet::ChannelSocket> gitSocket(const DeviceId& deviceId) const;
    void addGitSocket(const DeviceId& deviceId, const std::shared_ptr<dhtnet::ChannelSocket>& socket);
    /** If @p expected is set, only remove the socket if it is still the registered one. */
    void removeGitSocket(const DeviceId& deviceId, const std::shared_ptr<dhtnet::ChannelSocket>& expected = {});

    /**
     * Stop SwarmManager, bootstrap and gitSockets
     */
    void shutdownConnections();

    /**
     * If we change from one network to one another, we will need to update the state of the connections
     */
    void connectivityChanged();

    /**
     * @return getAllNodes()    Nodes that are linked to the conversation
     */
    std::vector<jami::DeviceId> getDeviceIdList() const;

    /**
     * Get Typers object
     * @return Typers object
     */
    std::shared_ptr<Typers> typers() const;

    /**
     * Get connectivity information for the conversation
     * @return map of connectivity info
     */
    std::vector<std::map<std::string, std::string>> getConnectivity() const;

private:
    std::shared_ptr<Conversation> shared() { return std::static_pointer_cast<Conversation>(shared_from_this()); }
    std::shared_ptr<Conversation const> shared() const
    {
        return std::static_pointer_cast<Conversation const>(shared_from_this());
    }
    std::weak_ptr<Conversation> weak() { return std::static_pointer_cast<Conversation>(shared_from_this()); }
    std::weak_ptr<Conversation const> weak() const
    {
        return std::static_pointer_cast<Conversation const>(shared_from_this());
    }

    // Private because of weak()
    class Impl;
    std::unique_ptr<Impl> pimpl_;
};

} // namespace jami

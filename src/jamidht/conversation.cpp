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

#include "conversation.h"

#include "account_const.h"
#include "jamiaccount.h"
#include "jamidht/collaborative_editing.h"
#include "client/jami_signal.h"
#include "swarm/swarm_manager.h"
#include "conversationrepository.h"
#include "timestamp.h"

#ifdef ENABLE_PLUGIN
#include "manager.h"
#include "plugin/jamipluginmanager.h"
#include "plugin/streamdata.h"
#endif
#include "jami/conversation_interface.h"
#include "jami/configurationmanager_interface.h"

#include "fileutils.h"
#include "json_utils.h"
#include "logger.h"
#include "presence_manager.h"
#include "string_utils.h"

#include <opendht/thread_pool.h>
#include <opendht/infohash.h>
#include <fmt/compile.h>
#include <asio/error_code.hpp>

#include <algorithm>
#include <memory>
#include <charconv>
#include <set>
#include <string_view>
#include <tuple>
#include <optional>
#include <utility>
#include <deque>
#include <chrono>
#include <ctime>
#include <functional>
#include <atomic>
#include <ranges>
#include <regex>

namespace jami {

static const char* const LAST_MODIFIED = "lastModified";

namespace {

// Read a timestamp from JSON, preferring the millisecond key and falling
// back to the legacy seconds key (written by older devices).
TimePoint
timePointFromJson(const Json::Value& json, const char* msKey, const char* secondsKey)
{
    if (json.isMember(msKey))
        return timePointFromMilliseconds(json[msKey].asLargestInt());
    return timePointFromSeconds(json[secondsKey].asLargestInt());
}

// Resolve a timestamp from msgpack values, preferring milliseconds.
TimePoint
resolveTimePoint(const std::optional<int64_t>& ms, int64_t seconds)
{
    return ms ? timePointFromMilliseconds(*ms) : timePointFromSeconds(seconds);
}

} // namespace

ConvInfo::ConvInfo(const Json::Value& json)
{
    id = json[ConversationMapKeys::ID].asString();
    created = timePointFromJson(json, ConversationMapKeys::CREATED_MS, ConversationMapKeys::CREATED);
    removed = timePointFromJson(json, ConversationMapKeys::REMOVED_MS, ConversationMapKeys::REMOVED);
    erased = timePointFromJson(json, ConversationMapKeys::ERASED_MS, ConversationMapKeys::ERASED);
    for (const auto& v : json[ConversationMapKeys::MEMBERS]) {
        members.emplace(v["uri"].asString());
    }
    lastDisplayed = json[ConversationMapKeys::LAST_DISPLAYED].asString();
    parent = json[ConversationMapKeys::PARENT].asString();
    if (json.isMember(ConversationMapKeys::MODE))
        mode = static_cast<ConversationMode>(json[ConversationMapKeys::MODE].asInt());
    inviteAllContacts = json[ConversationMapKeys::INVITE_ALL_CONTACTS].asBool();
    const auto& silentAutomatic = json[ConversationMapKeys::SILENT_AUTOMATIC_INVITES];
    silentAutomaticInvites = silentAutomatic.isBool() && silentAutomatic.asBool();
    if (json.isMember(ConversationMapKeys::INVITED)) {
        const auto& invitedJson = json[ConversationMapKeys::INVITED];
        for (const auto& uri : invitedJson.getMemberNames())
            invited[uri] = timePointFromMilliseconds(invitedJson[uri].asLargestInt());
    }
    if (const auto& peers = json[ConversationMapKeys::SILENT_INVITES]; peers.isArray()) {
        for (const auto& peer : peers) {
            if (peer.isString() && invited.contains(peer.asString()))
                silentInvites.insert(peer.asString());
        }
    }
}

void
ConvInfo::setInvitation(const std::string& uri, TimePoint sent, bool silent)
{
    invited[uri] = sent;
    if (silent)
        silentInvites.insert(uri);
    else
        silentInvites.erase(uri);
}

bool
ConvInfo::mergeInvitations(const ConvInfo& other)
{
    bool changed = false;
    for (const auto& [uri, sent] : other.invited) {
        const auto previous = invited.find(uri);
        const bool silent = other.silentInvites.contains(uri);
        // Prefer silence for the same invitation if an older device lost the flag.
        if (previous == invited.end() || sent > previous->second
            || (sent == previous->second && silent && !silentInvites.contains(uri))) {
            setInvitation(uri, sent, silent);
            changed = true;
        }
    }
    return changed;
}

Json::Value
ConvInfo::toJson() const
{
    Json::Value json;
    json[ConversationMapKeys::ID] = id;
    json[ConversationMapKeys::CREATED] = Json::Int64(toSecondsSinceEpoch(created));
    json[ConversationMapKeys::CREATED_MS] = Json::Int64(toMillisecondsSinceEpoch(created));
    if (removed != TimePoint {}) {
        json[ConversationMapKeys::REMOVED] = Json::Int64(toSecondsSinceEpoch(removed));
        json[ConversationMapKeys::REMOVED_MS] = Json::Int64(toMillisecondsSinceEpoch(removed));
    }
    if (erased != TimePoint {}) {
        json[ConversationMapKeys::ERASED] = Json::Int64(toSecondsSinceEpoch(erased));
        json[ConversationMapKeys::ERASED_MS] = Json::Int64(toMillisecondsSinceEpoch(erased));
    }
    for (const auto& m : members) {
        Json::Value member;
        member["uri"] = m;
        json[ConversationMapKeys::MEMBERS].append(member);
    }
    json[ConversationMapKeys::LAST_DISPLAYED] = lastDisplayed;
    json[ConversationMapKeys::MODE] = static_cast<int>(mode);
    if (inviteAllContacts)
        json[ConversationMapKeys::INVITE_ALL_CONTACTS] = true;
    if (silentAutomaticInvites)
        json[ConversationMapKeys::SILENT_AUTOMATIC_INVITES] = true;
    if (!parent.empty())
        json[ConversationMapKeys::PARENT] = parent;
    if (!invited.empty()) {
        Json::Value invitedJson;
        for (const auto& [uri, t] : invited)
            invitedJson[uri] = Json::Int64(toMillisecondsSinceEpoch(t));
        json[ConversationMapKeys::INVITED] = std::move(invitedJson);
    }
    for (const auto& uri : silentInvites)
        json[ConversationMapKeys::SILENT_INVITES].append(uri);
    return json;
}

void
ConvInfo::msgpack_unpack(const msgpack::object& o)
{
    if (o.type != msgpack::type::MAP)
        throw msgpack::type_error();
    int64_t createdSec = 0, removedSec = 0, erasedSec = 0;
    std::optional<int64_t> createdMs, removedMs, erasedMs;
    std::map<std::string, int64_t> invitedMs;
    inviteAllContacts = false;
    silentAutomaticInvites = false;
    silentInvites.clear();
    for (uint32_t i = 0; i < o.via.map.size; ++i) {
        const auto& kv = o.via.map.ptr[i];
        if (kv.key.type != msgpack::type::STR)
            continue;
        std::string_view key(kv.key.via.str.ptr, kv.key.via.str.size);
        if (key == ConversationMapKeys::ID)
            kv.val.convert(id);
        else if (key == ConversationMapKeys::CREATED)
            kv.val.convert(createdSec);
        else if (key == ConversationMapKeys::REMOVED)
            kv.val.convert(removedSec);
        else if (key == ConversationMapKeys::ERASED)
            kv.val.convert(erasedSec);
        else if (key == ConversationMapKeys::CREATED_MS)
            createdMs = kv.val.as<int64_t>();
        else if (key == ConversationMapKeys::REMOVED_MS)
            removedMs = kv.val.as<int64_t>();
        else if (key == ConversationMapKeys::ERASED_MS)
            erasedMs = kv.val.as<int64_t>();
        else if (key == ConversationMapKeys::MEMBERS)
            kv.val.convert(members);
        else if (key == ConversationMapKeys::LAST_DISPLAYED)
            kv.val.convert(lastDisplayed);
        else if (key == ConversationMapKeys::MODE)
            kv.val.convert(mode);
        else if (key == ConversationMapKeys::PARENT)
            kv.val.convert(parent);
        else if (key == ConversationMapKeys::INVITED)
            kv.val.convert(invitedMs);
        else if (key == ConversationMapKeys::INVITE_ALL_CONTACTS)
            kv.val.convert(inviteAllContacts);
        else if (key == ConversationMapKeys::SILENT_INVITES)
            kv.val.convert(silentInvites);
        else if (key == ConversationMapKeys::SILENT_AUTOMATIC_INVITES && kv.val.type == msgpack::type::BOOLEAN)
            silentAutomaticInvites = kv.val.as<bool>();
    }
    created = resolveTimePoint(createdMs, createdSec);
    removed = resolveTimePoint(removedMs, removedSec);
    erased = resolveTimePoint(erasedMs, erasedSec);
    invited.clear();
    for (const auto& [uri, ms] : invitedMs)
        invited[uri] = timePointFromMilliseconds(ms);
    std::erase_if(silentInvites, [this](const auto& uri) { return !invited.contains(uri); });
}

void
ConvInfo::msgpack_object(msgpack::object* o, msgpack::zone& z) const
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
        .msgpack_object(o, z);
}

// ConversationRequest
ConversationRequest::ConversationRequest(const Json::Value& json)
{
    received = timePointFromJson(json, ConversationMapKeys::RECEIVED_MS, ConversationMapKeys::RECEIVED);
    declined = timePointFromJson(json, ConversationMapKeys::DECLINED_MS, ConversationMapKeys::DECLINED);
    from = json[ConversationMapKeys::FROM].asString();
    conversationId = json[ConversationMapKeys::CONVERSATIONID].asString();
    auto& md = json[ConversationMapKeys::METADATAS];
    for (const auto& member : md.getMemberNames()) {
        metadatas.emplace(member, md[member].asString());
    }
    const auto& flag = json[ConversationMapKeys::SILENT];
    silent = flag.isBool() && flag.asBool();
}

Json::Value
ConversationRequest::toJson() const
{
    Json::Value json;
    json[ConversationMapKeys::CONVERSATIONID] = conversationId;
    json[ConversationMapKeys::FROM] = from;
    json[ConversationMapKeys::RECEIVED] = Json::Int64(toSecondsSinceEpoch(received));
    json[ConversationMapKeys::RECEIVED_MS] = Json::Int64(toMillisecondsSinceEpoch(received));
    if (silent)
        json[ConversationMapKeys::SILENT] = true;
    if (declined != TimePoint {}) {
        json[ConversationMapKeys::DECLINED] = Json::Int64(toSecondsSinceEpoch(declined));
        json[ConversationMapKeys::DECLINED_MS] = Json::Int64(toMillisecondsSinceEpoch(declined));
    }
    for (const auto& [key, value] : metadatas) {
        json[ConversationMapKeys::METADATAS][key] = value;
    }
    return json;
}

std::map<std::string, std::string>
ConversationRequest::toMap() const
{
    auto result = metadatas;
    if (silent)
        result[ConversationMapKeys::SILENT] = "true";
    else
        result.erase(ConversationMapKeys::SILENT);
    result[ConversationMapKeys::ID] = conversationId;
    result[ConversationMapKeys::FROM] = from;
    if (declined != TimePoint {})
        result[ConversationMapKeys::DECLINED] = std::to_string(toSecondsSinceEpoch(declined));
    result[ConversationMapKeys::RECEIVED] = std::to_string(toSecondsSinceEpoch(received));
    return result;
}

void
ConversationRequest::msgpack_unpack(const msgpack::object& o)
{
    if (o.type != msgpack::type::MAP)
        throw msgpack::type_error();
    int64_t receivedSec = 0, declinedSec = 0;
    std::optional<int64_t> receivedMs, declinedMs;
    silent = false;
    for (uint32_t i = 0; i < o.via.map.size; ++i) {
        const auto& kv = o.via.map.ptr[i];
        if (kv.key.type != msgpack::type::STR)
            continue;
        std::string_view key(kv.key.via.str.ptr, kv.key.via.str.size);
        if (key == ConversationMapKeys::FROM)
            kv.val.convert(from);
        else if (key == ConversationMapKeys::CONVERSATIONID)
            kv.val.convert(conversationId);
        else if (key == ConversationMapKeys::METADATAS)
            kv.val.convert(metadatas);
        else if (key == ConversationMapKeys::RECEIVED)
            kv.val.convert(receivedSec);
        else if (key == ConversationMapKeys::DECLINED)
            kv.val.convert(declinedSec);
        else if (key == ConversationMapKeys::RECEIVED_MS)
            receivedMs = kv.val.as<int64_t>();
        else if (key == ConversationMapKeys::DECLINED_MS)
            declinedMs = kv.val.as<int64_t>();
        else if (key == ConversationMapKeys::SILENT && kv.val.type == msgpack::type::BOOLEAN)
            silent = kv.val.as<bool>();
    }
    received = resolveTimePoint(receivedMs, receivedSec);
    declined = resolveTimePoint(declinedMs, declinedSec);
}

void
ConversationRequest::msgpack_object(msgpack::object* o, msgpack::zone& z) const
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
        .msgpack_object(o, z);
}

using MessageList = std::list<std::shared_ptr<libjami::SwarmMessage>>;

struct History
{
    // While loading the history, we need to avoid:
    // - reloading history (can just be ignored)
    // - adding new commits (should wait for history to be loaded)
    std::mutex mutex {};
    std::condition_variable cv {};
    bool loading {false};
    MessageList messageList {};
    std::map<std::string, std::shared_ptr<libjami::SwarmMessage>> quickAccess {};
    std::map<std::string, std::list<std::shared_ptr<libjami::SwarmMessage>>> pendingEditions {};
    std::map<std::string, std::list<std::map<std::string, std::string>>> pendingReactions {};
};

class Conversation::Impl
{
private:
#ifdef LIBJAMI_TEST
    // Allow the test-only Conversation constructor to forward to the private Impl constructor.
    friend class Conversation;
#endif
    Impl(std::unique_ptr<ConversationRepository>&& repository,
         const std::shared_ptr<JamiAccount>& account,
         std::vector<ConversationCommit>&& commits = {})
        : repository_(repository ? std::move(repository) : throw std::logic_error("Invalid repository"))
        , account_(account)
        , accountId_(account->getAccountID())
        , userId_(account->getUsername())
        , deviceId_(account->currentDeviceId())
        , swarmManager_(std::make_shared<SwarmManager>(
              NodeId(deviceId_),
              account->isMobile(),
              Manager::instance().getSeededRandomEngine(),
              [account = account_](const DeviceId& deviceId) {
                  if (auto acc = account.lock()) {
                      return acc->isConnectedWith(deviceId);
                  }
                  return false;
              },
              repository_->id(),
              [account = account_, conversationId = repository_->id(), deviceId = NodeId(deviceId_)]()
                  -> std::optional<MobileNodeInfo> {
                  auto acc = account.lock();
                  if (!acc || !acc->isMobile())
                      return std::nullopt;
                  const auto& identity = acc->identity();
                  if (!identity.first || !identity.second || !identity.second->issuer)
                      return std::nullopt;

                  const auto now = std::chrono::system_clock::now();
                  const auto certificateExpiry = identity.second->getExpiration();
                  const auto maximumExpiry = now + MAX_MOBILE_LEASE_DURATION;
                  const auto expiry = std::min(certificateExpiry, maximumExpiry);
                  if (expiry <= now)
                      return std::nullopt;

                  MobileLease lease {1,
                                     conversationId,
                                     identity.second->issuer->getId(),
                                     deviceId,
                                     toSecondsSinceEpoch(now),
                                     toSecondsSinceEpoch(expiry),
                                     {}};
                  lease.signature = identity.first->sign(mobileLeasePayload(lease));
                  return MobileNodeInfo {deviceId, std::move(lease)};
              },
              [this](const dht::InfoHash& issuerId) {
                  const auto members
                      = repository_->memberUris("", {MemberRole::INVITED, MemberRole::BANNED, MemberRole::LEFT});
                  return members.contains(issuerId.toString());
              },
              [account = account_](const NodeId& deviceId) -> std::shared_ptr<dht::crypto::Certificate> {
                  if (auto acc = account.lock())
                      return acc->certStore().getCertificate(deviceId.toString());
                  return {};
              },
              [account = account_](const NodeId& deviceId,
                                   std::function<void(const std::shared_ptr<dht::crypto::Certificate>&)>&& cb) {
                  if (auto acc = account.lock())
                      acc->findCertificate(deviceId, std::move(cb));
                  else
                      cb(nullptr);
              }))
        , transferManager_(std::make_shared<TransferManager>(accountId_,
                                                             "",
                                                             repository_->id(),
                                                             Manager::instance().getSeededRandomEngine()))
        , repoPath_(fileutils::get_data_dir() / accountId_ / "conversations" / repository_->id())
        , conversationDataPath_(fileutils::get_data_dir() / accountId_ / "conversation_data" / repository_->id())
        , fetchedPath_(conversationDataPath_ / ConversationDirectories::FETCHED)
        , sendingPath_(conversationDataPath_ / ConversationDirectories::SENDING)
        , preferencesPath_(conversationDataPath_ / ConversationDirectories::PREFERENCES)
        , statusPath_(conversationDataPath_ / ConversationDirectories::STATUS)
        , mobileNodesPath_(conversationDataPath_ / ConversationDirectories::MOBILE_NODES)
        , hostedCallsPath_(conversationDataPath_ / ConversationDirectories::HOSTED_CALLS)
        , activeCallsPath_(conversationDataPath_ / ConversationDirectories::ACTIVE_CALLS)
        , ioContext_(Manager::instance().ioContext())
        , typers_(std::make_shared<Typers>(account, repository_->id()))
    {
        if (!commits.empty())
            initActiveCalls(repository_->convCommitsToMap(commits));
        loadStatus();
        // Restore mobility knowledge: in a swarm made of mostly mobile
        // devices, gossip alone is unavailable after a restart (nobody is
        // connected), so the persisted list is the only way to know which
        // devices need a wake-up notification.
        loadMobileNodes();
        // Self-contained callback: the swarm manager can outlive this Impl
        // (its timers hold shared_from_this), so do not capture `this`.
        swarmManager_->onMobileNodeInfosChanged(
            [path = mobileNodesPath_](const std::vector<MobileNodeInfo>& mobileNodes) {
                std::lock_guard lk {dhtnet::fileutils::getFileLock(path)};
                std::ofstream file(path, std::ios::trunc | std::ios::binary);
                msgpack::pack(file, mobileNodes);
            });
        setupMemberCallback();
    }

    Impl(std::pair<std::unique_ptr<ConversationRepository>, std::vector<ConversationCommit>>&& repoAndCommits,
         const std::shared_ptr<JamiAccount>& account)
        : Impl(std::move(repoAndCommits.first), account, std::move(repoAndCommits.second))
    {}

public:
    Impl(const std::shared_ptr<JamiAccount>& account, ConversationMode mode, const std::string& otherMember = "")
        : Impl(ConversationRepository::createConversation(account, mode, otherMember), account)
    {}

    Impl(const std::shared_ptr<JamiAccount>& account, const std::string& conversationId)
        : Impl(std::make_unique<ConversationRepository>(account, conversationId), account)
    {}

    Impl(const std::shared_ptr<JamiAccount>& account, const std::string& remoteDevice, const std::string& conversationId)
        : Impl(ConversationRepository::cloneConversation(account, remoteDevice, conversationId), account)
    {}

    std::string toString() const
    {
        return fmt::format(FMT_COMPILE("[Account {}] [Conversation {}]"), accountId_, repository_->id());
    }

    std::vector<std::map<std::string, std::string>> getConnectivity() const
    {
        return swarmManager_->getRoutingTableInfo();
    }

    mutable std::string fmtStr_;

    ~Impl() { stopTracking(); }

    /**
     * If, for whatever reason, the daemon is stopped while hosting a conference,
     * we need to announce the end of this call when restarting.
     * To avoid to keep active calls forever.
     */
    std::vector<std::string> commitsEndedCalls();
    bool isAdmin() const;
    std::vector<std::string> changeMemberRole(const std::string& contactUri, bool promote);

    void announce(const std::string& commitId, bool commitFromSelf = false)
    {
        std::vector<std::string> vec;
        if (!commitId.empty())
            vec.emplace_back(commitId);
        announce(vec, commitFromSelf);
    }

    void announce(const std::vector<std::string>& commits, bool commitFromSelf = false)
    {
        std::vector<ConversationCommit> convcommits;
        convcommits.reserve(commits.size());
        for (const auto& cid : commits) {
            if (auto commit = repository_->getCommit(cid)) {
                convcommits.emplace_back(*commit);
            }
        }
        announce(repository_->convCommitsToMap(convcommits), commitFromSelf);
    }

    /**
     * Initialize activeCalls_ from the list of commits in the repository
     * @param commits Commits in reverse chronological order (i.e. from newest to oldest)
     */
    void initActiveCalls(const std::vector<std::map<std::string, std::string>>& commits) const
    {
        std::unordered_set<std::string> invalidHostUris;
        std::unordered_set<std::string> invalidCallIds;

        std::lock_guard lk(activeCallsMtx_);
        for (const auto& commit : commits) {
            if (commit.at(CommitKey::TYPE) == CommitType::MEMBER) {
                // Each commit of type MEMBER has an "action" field whose value can be one
                // of the following: "add", "join", "remove", "ban", "unban", "promote", "demote"
                // In the case of "remove" and "ban", we need to add the member's URI to
                // invalidHostUris to ensure that any call they may have started in the past
                // is no longer considered active.
                // For "add", "join" and "unban", there's no harm in adding the member's URI anyway,
                // since it's not possible to start hosting a call before joining the swarm (or
                // before getting unbanned in the case of previously banned members).
                // A role change keeps the member in the swarm, so their calls stay active.
                auto action = commit.find(CommitKey::ACTION);
                auto roleChange = action != commit.end()
                                  && (action->second == CommitAction::PROMOTE || action->second == CommitAction::DEMOTE);
                if (!roleChange)
                    invalidHostUris.emplace(commit.at(CommitKey::URI));
            } else if (commit.find(CommitKey::CONF_ID) != commit.end() && commit.find(CommitKey::URI) != commit.end()
                       && commit.find(CommitKey::DEVICE) != commit.end()) {
                // The commit indicates either the end or the beginning of a call
                // (depending on whether there is a "duration" field or not).
                auto convId = repository_->id();
                auto confId = commit.at(CommitKey::CONF_ID);
                auto uri = commit.at(CommitKey::URI);
                auto device = commit.at(CommitKey::DEVICE);

                if (commit.find(CommitKey::DURATION) == commit.end()
                    && invalidCallIds.find(confId) == invalidCallIds.end()
                    && invalidHostUris.find(uri) == invalidHostUris.end()) {
                    std::map<std::string, std::string> activeCall;
                    activeCall["id"] = confId;
                    activeCall["uri"] = uri;
                    activeCall["device"] = device;
                    activeCalls_.emplace_back(activeCall);
                    JAMI_LOG("swarm:{} new active call detected: {} (on device {}, account {})",
                             convId,
                             confId,
                             device,
                             uri);
                }
                // Even if the call was active, we still add its ID to invalidCallIds to make sure it
                // doesn't get added a second time. (This shouldn't happen normally, but in practice
                // there are sometimes multiple commits indicating the beginning of the same call.)
                invalidCallIds.emplace(confId);
            }
        }
        saveActiveCalls();
        emitSignal<libjami::ConfigurationSignal::ActiveCallsChanged>(accountId_, repository_->id(), activeCalls_);
    }

    /**
     * Update activeCalls_ via announced commits (in load or via new commits)
     * @param commit        Commit to check
     * @param eraseOnly     If we want to ignore added commits
     * @param emitSig    If we want to emit to client
     * @note eraseOnly is used by loadMessages. This is a fail-safe, this SHOULD NOT happen
     */
    void updateActiveCalls(const std::map<std::string, std::string>& commit,
                           bool eraseOnly = false,
                           bool emitSig = true) const
    {
        if (!repository_)
            return;
        if (commit.at(CommitKey::TYPE) == CommitType::MEMBER) {
            // In this case, we need to check if we are not removing a hosting member or device
            std::lock_guard lk(activeCallsMtx_);
            auto it = activeCalls_.begin();
            auto updateActives = false;
            while (it != activeCalls_.end()) {
                if (it->at("uri") == commit.at(CommitKey::URI) || it->at("device") == commit.at(CommitKey::URI)) {
                    JAMI_DEBUG("Removing {:s} from the active calls, because {:s} left",
                               it->at("id"),
                               commit.at(CommitKey::URI));
                    it = activeCalls_.erase(it);
                    updateActives = true;
                } else {
                    ++it;
                }
            }
            if (updateActives) {
                saveActiveCalls();
                if (emitSig)
                    emitSignal<libjami::ConfigurationSignal::ActiveCallsChanged>(accountId_,
                                                                                 repository_->id(),
                                                                                 activeCalls_);
            }
            return;
        }
        // Else, it's a call information
        if (commit.find(CommitKey::CONF_ID) != commit.end() && commit.find(CommitKey::URI) != commit.end()
            && commit.find(CommitKey::DEVICE) != commit.end()) {
            auto convId = repository_->id();
            auto confId = commit.at(CommitKey::CONF_ID);
            auto uri = commit.at(CommitKey::URI);
            auto device = commit.at(CommitKey::DEVICE);
            std::lock_guard lk(activeCallsMtx_);
            auto itActive = std::find_if(activeCalls_.begin(), activeCalls_.end(), [&](const auto& value) {
                return value.at("id") == confId && value.at("uri") == uri && value.at("device") == device;
            });
            if (commit.find(CommitKey::DURATION) == commit.end()) {
                if (itActive == activeCalls_.end() && !eraseOnly) {
                    JAMI_DEBUG("swarm:{:s} new current call detected: {:s} on device {:s}, account {:s}",
                               convId,
                               confId,
                               device,
                               uri);
                    activeCalls_.emplace_back(std::map<std::string, std::string> {
                        {"id", confId},
                        {"uri", uri},
                        {"device", device},
                    });
                    saveActiveCalls();
                    if (emitSig)
                        emitSignal<libjami::ConfigurationSignal::ActiveCallsChanged>(accountId_,
                                                                                     repository_->id(),
                                                                                     activeCalls_);
                }
            } else {
                if (itActive != activeCalls_.end()) {
                    itActive = activeCalls_.erase(itActive);
                    // Unlikely, but we must ensure that no duplicate exists
                    while (itActive != activeCalls_.end()) {
                        itActive = std::find_if(itActive, activeCalls_.end(), [&](const auto& value) {
                            return value.at("id") == confId && value.at("uri") == uri && value.at("device") == device;
                        });
                        if (itActive != activeCalls_.end()) {
                            JAMI_ERROR("Duplicate call found. (This is a bug)");
                            itActive = activeCalls_.erase(itActive);
                        }
                    }

                    if (eraseOnly) {
                        JAMI_WARNING("previous swarm:{:s} call finished detected: {:s} on device "
                                     "{:s}, account {:s}",
                                     convId,
                                     confId,
                                     device,
                                     uri);
                    } else {
                        JAMI_DEBUG("swarm:{:s} call finished: {:s} on device {:s}, account {:s}",
                                   convId,
                                   confId,
                                   device,
                                   uri);
                    }
                }
                saveActiveCalls();
                if (emitSig)
                    emitSignal<libjami::ConfigurationSignal::ActiveCallsChanged>(accountId_,
                                                                                 repository_->id(),
                                                                                 activeCalls_);
            }
        }
    }

    void announce(const std::vector<std::map<std::string, std::string>>& commits, bool commitFromSelf = false)
    {
        if (!repository_)
            return;
        auto convId = repository_->id();
        if (repository_->mode() == ConversationMode::DOCUMENT) {
            // A document's commits are not messages: nothing here goes to the
            // clients' conversation views or to the plugins. What a merge brought
            // in -- checkpoints, attachments, a rename -- is replayed into the
            // live CRDT session instead. Member events still feed the internal
            // callback so the swarm's view of who to sync with stays fresh.
            bool memberEvent = false;
            bool contentChanged = false;
            for (const auto& c : commits) {
                memberEvent |= c.at(CommitKey::TYPE) == CommitType::MEMBER;
                contentChanged |= c.at(CommitKey::TYPE) == CommitType::CHECKPOINT;
            }
            if (memberEvent && onMembersChanged_)
                onMembersChanged_(repository_->memberUris("", {}));
            // Nothing to replay for our own commits: what this device wrote came
            // out of the live session in the first place. From another thread:
            // announce() can run under writeMtx_ (a pull holds it) and the replay
            // asks the module for the conversation, which takes locks of its own.
            if (!commits.empty() && !commitFromSelf)
                dht::ThreadPool::io().run(
                    [w = account_, parentId = repository_->parentConversationId(), convId, contentChanged] {
                        if (auto acc = w.lock())
                            if (auto collab = acc->collaborativeEditing())
                                collab->onRepositoryUpdated(parentId, convId, contentChanged);
                    });
            return;
        }
        auto ok = !commits.empty();
        auto lastId = ok ? commits.rbegin()->at(ConversationMapKeys::ID) : "";
        addToHistory(loadedHistory_, commits, true, commitFromSelf);
        // A merge may have interleaved these commits with ones already shown.
        if (std::any_of(commits.begin(), commits.end(), [](const auto& c) {
                auto typeIt = c.find(CommitKey::TYPE);
                return typeIt != c.end() && typeIt->second == CommitType::MERGE;
            }))
            relinearizeAfterMerge(commits);
        if (ok) {
            bool announceMember = false;
            for (const auto& c : commits) {
                // Announce member events
                if (c.at(CommitKey::TYPE) == CommitType::MEMBER) {
                    if (c.find(CommitKey::URI) != c.end() && c.find(CommitKey::ACTION) != c.end()) {
                        const auto& uri = c.at(CommitKey::URI);
                        const auto& actionStr = c.at(CommitKey::ACTION);
                        auto event = libjami::MemberEvent::INVALID;
                        if (actionStr == CommitAction::ADD)
                            event = libjami::MemberEvent::ADD;
                        else if (actionStr == CommitAction::JOIN)
                            event = libjami::MemberEvent::JOIN;
                        else if (actionStr == CommitAction::REMOVE)
                            event = libjami::MemberEvent::REMOVE;
                        else if (actionStr == CommitAction::BAN)
                            event = libjami::MemberEvent::BAN;
                        else if (actionStr == CommitAction::UNBAN)
                            event = libjami::MemberEvent::UNBAN;
                        else if (actionStr == CommitAction::PROMOTE)
                            event = libjami::MemberEvent::PROMOTE;
                        else if (actionStr == CommitAction::DEMOTE)
                            event = libjami::MemberEvent::DEMOTE;
                        if (event == libjami::MemberEvent::BAN || event == libjami::MemberEvent::REMOVE) {
                            // In this case, a potential host was removed during a call.
                            updateActiveCalls(c);
                            typers_->removeTyper(uri);
                        }
                        if (event != libjami::MemberEvent::INVALID) {
                            announceMember = true;
                            emitSignal<libjami::ConversationSignal::ConversationMemberEvent>(accountId_,
                                                                                             convId,
                                                                                             uri,
                                                                                             static_cast<int>(event));
                        }
                    }
                } else if (c.at(CommitKey::TYPE) == CommitType::CALL_HISTORY) {
                    updateActiveCalls(c);
                }
#ifdef ENABLE_PLUGIN
                if (auto& pluginChatManager = Manager::instance().getJamiPluginManager().getChatServicesManager();
                    pluginChatManager.hasHandlers()) {
                    auto cm = std::make_shared<JamiMessage>(accountId_, convId, c.at("author") != userId_, c, false);
                    cm->isSwarm = true;
                    pluginChatManager.publishMessage(cm);

                    const auto editIt = c.find(CommitKey::EDIT);
                    const bool isEdit = editIt != c.end() && !editIt->second.empty();
                    const bool isText = c.at(CommitKey::TYPE) == CommitType::TEXT;

                    if (const auto idIt = c.find("id"); idIt != c.end() && (isEdit || isText)) {
                        const std::string msgId = idIt->second;

                        // Snapshot under lock.
                        libjami::SwarmMessage snap;
                        {
                            std::lock_guard const lk(loadedHistory_.mutex);
                            if (auto it = loadedHistory_.quickAccess.find(msgId);
                                it != loadedHistory_.quickAccess.end()) {
                                snap = *it->second;
                            }
                        }

                        if (!snap.id.empty()) {
                            // Transform outside lock.
                            std::vector<libjami::SwarmMessage> single {snap};
                            pluginChatManager.transformSwarmMessages(single, accountId_, convId);
                            auto& transformed = single[0];
                            const auto boIt = transformed.pluginData.find("bodyOverwrite");
                            const bool hasOverwrite = boIt != transformed.pluginData.end() && !boIt->second.empty();

                            // Write back + build signal under one lock, emit outside.
                            libjami::SwarmMessage signalMsg;
                            {
                                std::lock_guard const lk(loadedHistory_.mutex);
                                if (isEdit || hasOverwrite) {
                                    signalMsg = injectEditionOverwrites(msgId, hasOverwrite ? boIt->second : "");
                                } else {
                                    if (auto it = loadedHistory_.quickAccess.find(msgId);
                                        it != loadedHistory_.quickAccess.end()) {
                                        it->second->pluginData["bodyOverwrite"] = "";
                                    }
                                }
                            }
                            if (!signalMsg.id.empty() && !signalMsg.body.contains(CommitKey::REACT_TO)) {
                                emitSignal<libjami::ConversationSignal::SwarmMessageUpdated>(accountId_,
                                                                                             convId,
                                                                                             signalMsg);
                            }
                        }
                    }
                } else
#endif
                {
                    // No active handlers: still notify clients when an edit arrives.
                    if (const auto editIt = c.find(CommitKey::EDIT); editIt != c.end() && !editIt->second.empty()) {
                        libjami::SwarmMessage signalMsg;
                        {
                            std::lock_guard const lk(loadedHistory_.mutex);
                            if (auto originalIt = loadedHistory_.quickAccess.find(editIt->second);
                                originalIt != loadedHistory_.quickAccess.end()) {
                                signalMsg = *originalIt->second;
                            }
                        }
                        if (!signalMsg.id.empty() && !signalMsg.body.contains(CommitKey::REACT_TO)) {
                            emitSignal<libjami::ConversationSignal::SwarmMessageUpdated>(accountId_, convId, signalMsg);
                        }
                    }
                }
            }

            if (announceMember && onMembersChanged_) {
                onMembersChanged_(repository_->memberUris("", {}));
            }
        }
    }

    void loadStatus()
    {
        try {
            // read file
            auto file = fileutils::loadFile(statusPath_);
            // load values
            msgpack::object_handle oh = msgpack::unpack((const char*) file.data(), file.size());
            std::lock_guard lk {messageStatusMtx_};
            oh.get().convert(messagesStatus_);
        } catch (const std::exception& e) {
        }
    }
    void saveStatus()
    {
        std::ofstream file(statusPath_, std::ios::trunc | std::ios::binary);
        msgpack::pack(file, messagesStatus_);
    }

    void loadMobileNodes()
    {
        try {
            auto file = fileutils::loadFile(mobileNodesPath_);
            msgpack::object_handle oh = msgpack::unpack((const char*) file.data(), file.size());
            try {
                std::vector<MobileNodeInfo> nodes;
                oh.get().convert(nodes);
                swarmManager_->setMobileNodes(nodes);
            } catch (const std::exception&) {
                std::vector<NodeId> nodes;
                oh.get().convert(nodes);
                swarmManager_->setMobileNodes(nodes);
            }
        } catch (const std::exception& e) {
            return;
        }
    }

    void loadActiveCalls() const
    {
        try {
            // read file
            auto file = fileutils::loadFile(activeCallsPath_);
            // load values
            msgpack::object_handle oh = msgpack::unpack((const char*) file.data(), file.size());
            std::lock_guard lk {activeCallsMtx_};
            oh.get().convert(activeCalls_);
        } catch (const std::exception& e) {
            return;
        }
    }

    void saveActiveCalls() const
    {
        std::ofstream file(activeCallsPath_, std::ios::trunc | std::ios::binary);
        msgpack::pack(file, activeCalls_);
    }

    void loadHostedCalls() const
    {
        try {
            // read file
            auto file = fileutils::loadFile(hostedCallsPath_);
            // load values
            msgpack::object_handle oh = msgpack::unpack((const char*) file.data(), file.size());
            std::lock_guard lk {activeCallsMtx_};
            oh.get().convert(hostedCalls_);
        } catch (const std::exception& e) {
            return;
        }
    }

    void saveHostedCalls() const
    {
        std::ofstream file(hostedCallsPath_, std::ios::trunc | std::ios::binary);
        msgpack::pack(file, hostedCalls_);
    }

    void voteUnban(const std::string& contactUri, const std::string_view type, const OnDoneCb& cb);

    std::vector<std::map<std::string, std::string>> getMembers(bool includeInvited,
                                                               bool includeLeft,
                                                               bool includeBanned) const;

    std::vector<std::map<std::string, std::string>> getTrackedMembers() const;

    std::string_view memberBanType(const std::string& uri) const
    {
        auto crt = fmt::format("{}.crt", uri);
        auto bannedMember = repoPath_ / MemberPath::BANNED / MemberPath::MEMBERS / crt;
        if (std::filesystem::is_regular_file(bannedMember))
            return "members"sv;
        auto bannedAdmin = repoPath_ / MemberPath::BANNED / MemberPath::ADMINS / crt;
        if (std::filesystem::is_regular_file(bannedAdmin))
            return "admins"sv;
        auto bannedInvited = repoPath_ / MemberPath::BANNED / MemberPath::INVITED / uri;
        if (std::filesystem::is_regular_file(bannedInvited))
            return "invited"sv;
        return {};
    }

    bool isDeviceBanned(const std::string& deviceId) const
    {
        auto crt = fmt::format("{}.crt", deviceId);
        auto bannedDevice = repoPath_ / MemberPath::BANNED / MemberPath::DEVICES / crt;
        return std::filesystem::is_regular_file(bannedDevice);
    }

    std::shared_ptr<dhtnet::ChannelSocket> gitSocket(const DeviceId& deviceId) const
    {
        std::lock_guard lk(gitSocketMtx_);
        auto deviceSockets = gitSocketList_.find(deviceId);
        return (deviceSockets != gitSocketList_.end()) ? deviceSockets->second.get() : nullptr;
    }

    void addGitSocket(const DeviceId& deviceId, const std::shared_ptr<dhtnet::ChannelSocket>& socket)
    {
        GitSocket replaced;
        {
            std::lock_guard lk(gitSocketMtx_);
            auto& slot = gitSocketList_[deviceId];
            // Re-registering the channel we already own must not close it.
            if (slot.get() == socket)
                return;
            replaced = std::move(slot);
            slot = socket;
        }
        // Closing the replaced channel, if any, happens here, outside the lock.
    }
    void removeGitSocket(const DeviceId& deviceId, const std::shared_ptr<dhtnet::ChannelSocket>& expected = {})
    {
        GitSocket socket;
        {
            std::lock_guard lk(gitSocketMtx_);
            auto deviceSockets = gitSocketList_.find(deviceId);
            if (deviceSockets == gitSocketList_.end())
                return;
            // A dead channel must not evict the one that replaced it.
            if (expected && deviceSockets->second.get() != expected)
                return;
            socket = std::move(deviceSockets->second);
            gitSocketList_.erase(deviceSockets);
        }
        // Closing the channel outside the lock tells the peer to stop serving it, and wakes up
        // any fetch blocked reading from it, which would otherwise hold
        // ConversationRepository::opMtx_ until its read times out.
    }

    void disconnectFromDevice(const DeviceId& deviceId);

    /**
     * Remove all git sockets and all DRT nodes associated with the given peer.
     * This is used when a swarm member is banned to ensure that we stop syncing
     * with them or sending them message notifications.
     */
    void disconnectFromPeer(const std::string& peerUri);

    std::vector<std::map<std::string, std::string>> getMembers(bool includeInvited, bool includeLeft) const;

    std::function<void()> bootstrapCb_;
    std::mutex bootstrapMtx_ {};
#ifdef LIBJAMI_TEST
    std::function<void(std::string, BootstrapStatus)> bootstrapCbTest_;
#endif

    std::mutex writeMtx_ {};
    const std::unique_ptr<ConversationRepository> repository_;
    const std::weak_ptr<JamiAccount> account_;
    const std::string accountId_;
    const std::string userId_;
    const std::string deviceId_;
    const std::shared_ptr<SwarmManager> swarmManager_;
    std::atomic_bool isRemoving_ {false};
    std::vector<libjami::SwarmMessage> loadMessages(const LogOptions& options, History* optHistory = nullptr);
    void loadMissingBodyOverwrites();
    void reloadBodyOverwriteMessages();

    // Out-of-order calls are safe: only the latest edition's overwrite propagates to the original.
    void updateMessageBodyOverwrite(const std::string& messageId, std::string_view bodyOverwrite);
    // Must be called with loadedHistory_.mutex held.
    // Stores bodyOverwrite on messageId, propagates to original if edition, returns signal message.
    // Only propagates when messageId == originalMsg->latestEditionId, so out-of-order calls are safe.
    libjami::SwarmMessage injectEditionOverwrites(const std::string& messageId, std::string_view bodyOverwrite);

    void clearBodyOverwrites();
    void pull(const std::string& deviceId);

    // Avoid multiple fetch/merges at the same time.
    std::mutex pullcbsMtx_ {};
    // store current remote in fetch
    std::map<std::string, std::deque<std::pair<std::string, OnPullCb>>> fetchingRemotes_ {};
    const std::shared_ptr<TransferManager> transferManager_ {};
    const std::filesystem::path repoPath_ {};
    const std::filesystem::path conversationDataPath_ {};
    const std::filesystem::path fetchedPath_ {};

    // Manage last message displayed and status
    const std::filesystem::path sendingPath_ {};
    const std::filesystem::path preferencesPath_ {};
    const std::filesystem::path statusPath_ {};

    // Devices known to be mobile, persisted so that wake-up notifications
    // can be sent right after a restart, before any DRT gossip is received
    const std::filesystem::path mobileNodesPath_ {};

    OnMembersChanged onMembersChanged_ {};
    struct TrackedMember
    {
        std::set<DeviceId> devices;
        std::set<DeviceId> failedDevices;
        std::chrono::steady_clock::time_point trackedSince {std::chrono::steady_clock::now()};
        bool presenceReported {false};
    };
    std::map<std::string, TrackedMember> trackedMembers_;
    mutable std::mutex trackedMembersMtx_;
    bool isTracking_ {false};
    void setupMemberCallback();
    void startTracking(std::weak_ptr<Conversation> w);
    void stopTracking();
    void rotateTrackedMembers(const std::string& memberUri = "", const DeviceId& deviceId = {});
    void monitorConnection(std::weak_ptr<Conversation> w);
    void onConnectionFailed(const DeviceId& deviceId, const std::string& memberUri = "");
    void onDeviceOffline(const DeviceId& deviceId, const std::string& memberUri);

    uint64_t presenceDeviceListenerToken_ {0};

    // Manage hosted calls on this device
    std::filesystem::path hostedCallsPath_ {};
    mutable std::map<std::string, uint64_t /* start time */> hostedCalls_ {};
    // Manage active calls for this conversation (can be hosted by other devices)
    std::filesystem::path activeCallsPath_ {};
    mutable std::mutex activeCallsMtx_ {};
    mutable std::vector<std::map<std::string, std::string>> activeCalls_ {};

    mutable std::mutex gitSocketMtx_ {};
    GitSocketList gitSocketList_ {};

    // Bootstrap
    const std::shared_ptr<asio::io_context> ioContext_;

    /**
     * Loaded history represents the linearized history to show for clients
     */
    History loadedHistory_ {};
    std::vector<std::shared_ptr<libjami::SwarmMessage>> addToHistory(
        History& history,
        const std::vector<std::map<std::string, std::string>>& commits,
        bool messageReceived = false,
        bool commitFromSelf = false);

    void handleReaction(History& history, const std::shared_ptr<libjami::SwarmMessage>& sharedCommit) const;
    void handleEdition(History& history,
                       const std::shared_ptr<libjami::SwarmMessage>& sharedCommit,
                       bool messageReceived) const;
    bool handleMessage(History& history,
                       const std::shared_ptr<libjami::SwarmMessage>& sharedCommit,
                       bool messageReceived) const;
    void rectifyStatus(const std::shared_ptr<libjami::SwarmMessage>& message, History& history) const;
    /**
     * After a non fast-forward merge, reorder the newest part of loadedHistory_ so
     * that it matches the repository log order, and notify clients of moved messages.
     * @param commits Commits announced by the merge, in chronological order
     */
    void relinearizeAfterMerge(const std::vector<std::map<std::string, std::string>>& commits);
    /**
     * {uri, {
     *          {"fetch", "commitId"},
     *          {"fetched_ts", "timestamp"},
     *          {"read", "commitId"},
     *          {"read_ts", "timestamp"}
     *       }
     * }
     */
    mutable std::mutex messageStatusMtx_;
    std::function<void(const std::map<std::string, std::map<std::string, std::string>>&)> messageStatusCb_ {};
    std::map<std::string, std::map<std::string, std::string>> messagesStatus_ {};
    /**
     * Status: 0 = commited, 1 = fetched, 2 = read
     * This cache the curent status to add in the messages
     */
    // Note: only store int32_t cause it's easy to pass to dbus this way
    // memberToStatus serves as a cache for loading messages
    std::map<std::string, int32_t> memberToStatus;

    // futureStatus is used to store the status for receiving messages
    // (because we're not sure to fetch the commit before receiving a status change for this)
    std::map<std::string, std::map<std::string, int32_t>> futureStatus;
    // Update internal structures regarding status
    void updateStatus(const std::string& uri,
                      libjami::Account::MessageStates status,
                      const std::string& commitId,
                      const std::string& ts,
                      bool emit = false);

    std::shared_ptr<Typers> typers_;
};

/**
 * Stores bodyOverwrite on messageId, propagates to original if messageId is an edition commit,
 * and returns the message to signal (original if edition, messageId's message otherwise),
 * with each edition entry's "bodyOverwrite" injected from the corresponding commit's pluginData.
 * Must be called with loadedHistory_.mutex held.
 * @param messageId     ID of the edition commit or original message to update.
 * @param bodyOverwrite New overwrite value; empty string marks the message as processed with no overwrite.
 */
libjami::SwarmMessage
Conversation::Impl::injectEditionOverwrites(const std::string& messageId, const std::string_view bodyOverwrite)
{
    const auto it = loadedHistory_.quickAccess.find(messageId);
    if (it == loadedHistory_.quickAccess.end()) {
        return {};
    }

    libjami::SwarmMessage* signalTarget = it->second.get();

    if (const auto editIt = it->second->body.find(CommitKey::EDIT); editIt != it->second->body.end()) {
        it->second->pluginData["bodyOverwrite"] = bodyOverwrite;
        if (editIt->second.empty()) {
            return {};
        }
        const auto originalIt = loadedHistory_.quickAccess.find(editIt->second);
        if (originalIt == loadedHistory_.quickAccess.end()) {
            return {};
        }
        signalTarget = originalIt->second.get();
    } else if (it->second->editions.empty()) {
        it->second->pluginData["bodyOverwrite"] = bodyOverwrite;
    }

    if (const auto msgEditionIt = std::ranges::find_if(signalTarget->editions,
                                                       [&](const auto& e) {
                                                           const auto idIt = e.find("id");
                                                           return idIt != e.end() && idIt->second == messageId;
                                                       });
        msgEditionIt != signalTarget->editions.end()) {
        (*msgEditionIt)["bodyOverwrite"] = bodyOverwrite;
    }

    if (const auto latestEdIt = loadedHistory_.quickAccess.find(signalTarget->latestEditionId);
        latestEdIt != loadedHistory_.quickAccess.end()) {
        if (const auto latestEdBoIt = latestEdIt->second->pluginData.find("bodyOverwrite");
            latestEdBoIt != latestEdIt->second->pluginData.end() && !latestEdBoIt->second.empty()) {
            signalTarget->pluginData["bodyOverwrite"] = latestEdBoIt->second;
        }
    }
    return *signalTarget;
}

void
Conversation::Impl::setupMemberCallback()
{
    repository_->onMembersChanged([this](const std::set<std::string>& memberUris) {
        {
            std::lock_guard lk(trackedMembersMtx_);
            if (isTracking_) {
                if (auto acc = account_.lock()) {
                    for (auto it = trackedMembers_.begin(); it != trackedMembers_.end();) {
                        if (memberUris.find(it->first) == memberUris.end()) {
                            acc->presenceManager()->untrackBuddy(it->first);
                            it = trackedMembers_.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
            }
        }

        if (onMembersChanged_)
            onMembersChanged_(memberUris);
    });
}

void
Conversation::Impl::startTracking(std::weak_ptr<Conversation> w)
{
    auto acc = account_.lock();
    if (!acc)
        return;

    {
        std::lock_guard lk(trackedMembersMtx_);
        if (isTracking_)
            return;
        isTracking_ = true;
        presenceDeviceListenerToken_ = acc->presenceManager()->addDeviceListener(
            [w](const std::string& uri, const DeviceId& deviceId, bool online) {
                if (auto sthis = w.lock()) {
                    if (online) {
                        if (sthis->isMember(uri))
                            sthis->addKnownDevices({deviceId}, uri);
                    } else {
                        sthis->pimpl_->onDeviceOffline(deviceId, uri);
                    }
                }
            });
    }

    rotateTrackedMembers();
}

void
Conversation::Impl::stopTracking()
{
    // Collect data under trackedMembersMtx_, then release it before calling
    // into PresenceManager to avoid lock-ordering inversion with the
    // PresenceManager mutex (which is held when notifyListeners calls
    // addKnownDevices, which in turn acquires trackedMembersMtx_).
    uint64_t token = 0;
    std::vector<std::string> urisToUntrack;
    {
        std::lock_guard lk(trackedMembersMtx_);
        if (!isTracking_)
            return;
        isTracking_ = false;
        token = presenceDeviceListenerToken_;
        presenceDeviceListenerToken_ = 0;
        for (const auto& [uri, _] : trackedMembers_) {
            urisToUntrack.push_back(uri);
        }
        trackedMembers_.clear();
    }

    auto acc = account_.lock();
    if (!acc)
        return;

    if (token) {
        acc->presenceManager()->removeDeviceListener(token);
    }

    for (const auto& uri : urisToUntrack) {
        acc->presenceManager()->untrackBuddy(uri);
    }
}

void
Conversation::Impl::rotateTrackedMembers(const std::string& memberUri, const DeviceId& deviceId)
{
    auto acc = account_.lock();
    if (!acc)
        return;

    std::lock_guard lk(trackedMembersMtx_);
    if (!isTracking_)
        return;

    auto members = repository_->members();

    if (!memberUri.empty()) {
        auto it = trackedMembers_.find(memberUri);
        if (it == trackedMembers_.end())
            return;
        auto& info = it->second;
        if (deviceId) {
            JAMI_WARNING("{} [device {}] Rotating tracked members after connection failure", toString(), deviceId);
            info.failedDevices.insert(deviceId);
        } else {
            JAMI_WARNING("{} Rotating tracked members, {} has no device online", toString(), memberUri);
        }
        // std::includes() is vacuously true on an empty second range, so a
        // member whose devices are still unknown would be dropped on its very
        // first failure. That set is only filled by addKnownDevices() once
        // the presence manager reports the member online, while a failure
        // is reported for any device the DRT happens to try, so it is
        // routinely empty right after the member was picked. Give presence
        // time to answer; past that, an empty set means nobody is online
        // and the member is as good as fully failed.
        constexpr auto PRESENCE_GRACE = std::chrono::seconds(30);
        auto presencePending = info.devices.empty() && !info.presenceReported
                               && std::chrono::steady_clock::now() - info.trackedSince < PRESENCE_GRACE;
        if (!presencePending
            && std::includes(info.failedDevices.begin(),
                             info.failedDevices.end(),
                             info.devices.begin(),
                             info.devices.end())) {
            // Rotating only makes sense if another member can take the slot. In
            // a one-to-one conversation there is none: dropping the peer would
            // leave presence watched for nobody, so addKnownDevices() is never
            // called again and the swarm stays silent until the account reloads.
            auto replaceable = std::any_of(members.begin(), members.end(), [&](const auto& m) {
                return m.uri != memberUri && trackedMembers_.find(m.uri) == trackedMembers_.end();
            });
            if (replaceable) {
                acc->presenceManager()->untrackBuddy(it->first);
                trackedMembers_.erase(it);
            }
        }
    }

    size_t N = members.size();
    size_t K = std::min(N, 3 + (size_t) std::log2(N));

    // If we are already trying enough devices, don't rotate
    auto activeDevices = swarmManager_->getActiveNodesCount();
    if (activeDevices >= 2 * K)
        return;

    JAMI_WARNING("{} Refreshing tracked members: {}/{} active ({}/{} devices)",
                 toString(),
                 trackedMembers_.size(),
                 K,
                 activeDevices,
                 2 * K);

    // Add new members if we have space
    if (trackedMembers_.size() < K) {
        std::vector<std::string> candidates;
        candidates.reserve(N - trackedMembers_.size());
        for (const auto& m : members) {
            if (m.uri != memberUri && trackedMembers_.find(m.uri) == trackedMembers_.end()) {
                candidates.push_back(m.uri);
            }
        }
        if (!candidates.empty()) {
            std::vector<std::string> chosen;
            std::sample(candidates.begin(),
                        candidates.end(),
                        std::back_inserter(chosen),
                        K - trackedMembers_.size(),
                        Manager::instance().getSeededRandomEngine());
            for (const auto& uri : chosen) {
                acc->presenceManager()->trackBuddy(uri);
                trackedMembers_.emplace(uri, TrackedMember {});
            }
        }
    }
}

void
Conversation::Impl::onConnectionFailed(const DeviceId& deviceId, const std::string& memberUri)
{
    rotateTrackedMembers(memberUri, deviceId);
}

void
Conversation::Impl::onDeviceOffline(const DeviceId& deviceId, const std::string& memberUri)
{
    // A device that left is neither a target nor a failure to hold against its member.
    bool lastDevice = false;
    {
        std::lock_guard lk(trackedMembersMtx_);
        auto it = trackedMembers_.find(memberUri);
        if (it == trackedMembers_.end())
            return;
        it->second.presenceReported = true;
        it->second.devices.erase(deviceId);
        it->second.failedDevices.erase(deviceId);
        lastDevice = it->second.devices.empty();
    }
    // Nobody left to reach: watch someone else rather than wait for the DRT
    // to fail on ids it may never retry.
    if (lastDevice)
        rotateTrackedMembers(memberUri);
}

void
Conversation::Impl::monitorConnection(std::weak_ptr<Conversation> w)
{
    if (!swarmManager_->isConnected()) {
        startTracking(w);
    }

    swarmManager_->onConnectionChanged([w](bool ok) {
        dht::ThreadPool::io().run([w, ok] {
            if (auto sthis = w.lock()) {
                // Check the current connection state rather than relying on the
                // captured `ok` value, because the thread pool does not guarantee
                // execution order. Two rapid state changes (connected then
                // disconnected) could otherwise cause stopTracking to run after
                // startTracking, leaving the conversation untracked while the DRT
                // has no connected nodes.
                if (sthis->pimpl_->swarmManager_->isConnected()) {
                    sthis->pimpl_->stopTracking();
                } else {
                    sthis->pimpl_->startTracking(w);
                }
                if (ok) {
                    if (sthis->pimpl_->bootstrapCb_)
                        sthis->pimpl_->bootstrapCb_();
                }
#ifdef LIBJAMI_TEST
                if (sthis->pimpl_->bootstrapCbTest_)
                    sthis->pimpl_->bootstrapCbTest_(sthis->id(),
                                                    ok ? BootstrapStatus::SUCCESS : BootstrapStatus::FAILED);
#endif
            }
        });
    });
}

bool
Conversation::Impl::isAdmin() const
{
    auto adminsPath = repoPath_ / MemberPath::ADMINS;
    return std::filesystem::is_regular_file(fileutils::getFullPath(adminsPath, userId_ + ".crt"));
}

void
Conversation::Impl::disconnectFromDevice(const DeviceId& deviceId)
{
    swarmManager_->deleteNode({deviceId});

    GitSocket socket;
    {
        std::lock_guard lk(gitSocketMtx_);
        if (auto it = gitSocketList_.find(deviceId); it != gitSocketList_.end()) {
            socket = std::move(it->second);
            gitSocketList_.erase(it);
        }
    }
    // The channel is closed here, outside the lock.
}

void
Conversation::Impl::disconnectFromPeer(const std::string& peerUri)
{
    std::set<DeviceId> devicesToRemove;

    const auto nodes = swarmManager_->getAllNodes();
    for (const auto node : nodes)
        if (peerUri == repository_->uriFromDevice(node.toString()))
            devicesToRemove.emplace(node);

    {
        std::lock_guard lk(gitSocketMtx_);
        for (const auto& [deviceId, socket] : gitSocketList_) {
            auto cert = socket ? socket->peerCertificate() : nullptr;
            if ((cert && cert->issuer && cert->issuer->getId().toString() == peerUri)
                || peerUri == repository_->uriFromDevice(deviceId.toString())) {
                devicesToRemove.emplace(deviceId);
            }
        }
    }

    for (const auto& deviceId : devicesToRemove)
        disconnectFromDevice(deviceId);
}

std::vector<std::map<std::string, std::string>>
Conversation::Impl::getMembers(bool includeInvited, bool includeLeft, bool includeBanned) const
{
    std::vector<std::map<std::string, std::string>> result;
    auto members = repository_->members();
    std::lock_guard lk(messageStatusMtx_);
    for (const auto& member : members) {
        if (member.role == MemberRole::BANNED && !includeBanned) {
            continue;
        }
        if (member.role == MemberRole::INVITED && !includeInvited)
            continue;
        if (member.role == MemberRole::LEFT && !includeLeft)
            continue;
        auto mm = member.map();
        auto it = messagesStatus_.find(member.uri);
        if (it != messagesStatus_.end()) {
            auto readIt = it->second.find("read");
            if (readIt != it->second.end())
                mm[ConversationMapKeys::LAST_DISPLAYED] = readIt->second;
        }
        result.emplace_back(std::move(mm));
    }
    return result;
}

std::vector<std::map<std::string, std::string>>
Conversation::Impl::getTrackedMembers() const
{
    std::vector<std::map<std::string, std::string>> result;
    std::lock_guard lk(trackedMembersMtx_);
    for (const auto& [uri, member] : trackedMembers_) {
        std::map<std::string, std::string> map;
        map["uri"] = uri;
        std::string devicesStr;
        for (const auto& dev : member.devices) {
            if (!devicesStr.empty())
                devicesStr += ";";
            devicesStr += dev.toString();
        }
        map["devices"] = devicesStr;
        result.emplace_back(std::move(map));
    }
    return result;
}

std::vector<std::string>
Conversation::Impl::commitsEndedCalls()
{
    // Handle current calls
    std::vector<std::string> commits {};
    std::unique_lock lk(writeMtx_);
    std::unique_lock lkA(activeCallsMtx_);
    for (const auto& hostedCall : hostedCalls_) {
        // In this case, this means that we left
        // the conference while still hosting it, so activeCalls
        // will not be correctly updated
        // We don't need to send notifications there, as peers will sync with presence
        auto confId = hostedCall.first;
        auto now = std::chrono::system_clock::now();
        uint64_t nowConverted = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
        auto duration = (nowConverted > hostedCall.second) ? (nowConverted - hostedCall.second) * 1000 : 0;
        auto commitMessage = CommitMessage::conferenceHostingEnd(confId, deviceId_, userId_, duration);

        auto itActive = std::find_if(activeCalls_.begin(),
                                     activeCalls_.end(),
                                     [this, confId = hostedCall.first](const auto& value) {
                                         return value.at("id") == confId && value.at("uri") == userId_
                                                && value.at("device") == deviceId_;
                                     });
        if (itActive != activeCalls_.end())
            activeCalls_.erase(itActive);
        commits.emplace_back(repository_->commitMessage(commitMessage.toString()));
        JAMI_DEBUG("Removing hosted conference... {:s}", hostedCall.first);
    }
    hostedCalls_.clear();
    saveActiveCalls();
    saveHostedCalls();
    return commits;
}

std::vector<libjami::SwarmMessage>
Conversation::Impl::loadMessages(const LogOptions& options, History* optHistory)
{
    auto history = optHistory ? optHistory : &loadedHistory_;

    // history->mutex is locked by the caller
    if (!repository_ || history->loading) {
        return {};
    }
    history->loading = true;

    // By convention, if options.nbOfCommits is zero, then we
    // don't impose a limit on the number of commits returned.
    bool limitNbOfCommits = options.nbOfCommits > 0;

    auto startLogging = options.from == "";
    auto breakLogging = false;
    auto currentHistorySize = loadedHistory_.messageList.size();
    std::vector<std::string> replies;
    std::vector<std::shared_ptr<libjami::SwarmMessage>> msgList;
    repository_->log(
        /* preCondition */
        [&](const auto& id, const auto& author, const auto& commit) {
            if (options.skipMerge && git_commit_parentcount(commit.get()) > 1) {
                return CallbackResult::Skip;
            }
            if (id == options.to) {
                if (options.includeTo)
                    breakLogging = true; // For the next commit
            }
            if (replies.empty()) { // This avoid load until
                // NOTE: in the future, we may want to add "Reply-Body" in commit to avoid to load
                // until this commit
                if ((limitNbOfCommits
                     && (loadedHistory_.messageList.size() - currentHistorySize) == options.nbOfCommits))
                    return CallbackResult::Break; // Stop logging
                if (breakLogging)
                    return CallbackResult::Break; // Stop logging
                if (id == options.to && !options.includeTo) {
                    return CallbackResult::Break; // Stop logging
                }
            }

            if (!startLogging && options.from != "" && options.from == id)
                startLogging = true;
            if (!startLogging)
                return CallbackResult::Skip; // Start logging after this one

            if (options.fastLog) {
                if (options.authorUri != "") {
                    if (options.authorUri == repository_->uriFromDevice(author.email)) {
                        return CallbackResult::Break; // Found author, stop
                    }
                }
            }

            return CallbackResult::Ok; // Continue
        },
        /* emplaceCb */
        [&](auto&& cc) {
            if (limitNbOfCommits && (msgList.size() == options.nbOfCommits))
                return;
            auto optMessage = repository_->convCommitToMap(cc);
            if (!optMessage.has_value())
                return;
            auto message = optMessage.value();
            if (message.find(CommitKey::REPLY_TO) != message.end()) {
                auto it = std::find(replies.begin(), replies.end(), message.at(CommitKey::REPLY_TO));
                if (it == replies.end()) {
                    replies.emplace_back(message.at(CommitKey::REPLY_TO));
                }
            }
            auto it = std::find(replies.begin(), replies.end(), message.at("id"));
            if (it != replies.end()) {
                replies.erase(it);
            }
            std::shared_ptr<libjami::SwarmMessage> firstMsg;
            if ((history == &loadedHistory_) && msgList.empty() && !loadedHistory_.messageList.empty()) {
                firstMsg = *loadedHistory_.messageList.rbegin();
            }
            auto added = addToHistory(*history, {message}, false, false);
            if (!added.empty() && firstMsg) {
                emitSignal<libjami::ConversationSignal::SwarmMessageUpdated>(accountId_, repository_->id(), *firstMsg);
            }
            msgList.insert(msgList.end(), added.begin(), added.end());
        },
        /* postCondition */
        [&](auto, auto, auto) {
            // Stop logging if there was a limit set on the number of commits
            // to return and we reached it. This isn't strictly necessary since
            // the check at the beginning of `emplaceCb` ensures that we won't
            // return too many messages, but it prevents us from needlessly
            // iterating over a (potentially) large number of commits.
            return limitNbOfCommits && (msgList.size() == options.nbOfCommits);
        },
        options.from,
        options.logIfNotFound);

    history->loading = false;
    history->cv.notify_all();

    // Convert for client (remove ptr)
    std::vector<libjami::SwarmMessage> ret;
    ret.reserve(msgList.size());
    for (const auto& msg : msgList) {
        ret.emplace_back(*msg);
    }
    return ret;
}

void
Conversation::Impl::handleReaction(History& history, const std::shared_ptr<libjami::SwarmMessage>& sharedCommit) const
{
    auto it = history.quickAccess.find(sharedCommit->body.at(CommitKey::REACT_TO));
    auto peditIt = history.pendingEditions.find(sharedCommit->id);
    if (peditIt != history.pendingEditions.end()) {
        auto oldBody = sharedCommit->body;
        sharedCommit->body[CommitKey::BODY] = peditIt->second.front()->body[CommitKey::BODY];
        if (sharedCommit->body.at(CommitKey::BODY).empty())
            return;
        history.pendingEditions.erase(peditIt);
    }
    if (it != history.quickAccess.end()) {
        // A deleted message (its body, or tid for a file, has been emptied by an edition) displays
        // no reactions.
        const auto& target = it->second;
        const std::string& bodyKey = (target->type == CommitType::DATA_TRANSFER) ? CommitKey::TID : CommitKey::BODY;
        auto bodyIt = target->body.find(bodyKey);
        if (bodyIt != target->body.end() && bodyIt->second.empty())
            return;
        target->reactions.emplace_back(sharedCommit->body);
        emitSignal<libjami::ConversationSignal::ReactionAdded>(accountId_,
                                                               repository_->id(),
                                                               target->id,
                                                               sharedCommit->body);
    } else {
        history.pendingReactions[sharedCommit->body.at(CommitKey::REACT_TO)].emplace_back(sharedCommit->body);
    }
}

void
Conversation::Impl::handleEdition(History& history,
                                  const std::shared_ptr<libjami::SwarmMessage>& sharedCommit,
                                  bool messageReceived) const
{
    auto editId = sharedCommit->body.at(CommitKey::EDIT);
    auto it = history.quickAccess.find(editId);
    if (it != history.quickAccess.end()) {
        auto baseCommit = it->second;
        if (baseCommit) {
            auto itReact = baseCommit->body.find(CommitKey::REACT_TO);
            std::string toReplace = (baseCommit->type == CommitType::DATA_TRANSFER) ? CommitKey::TID : CommitKey::BODY;
            // An edition need not carry the field it replaces: retiring a
            // collaborative document says nothing but which commit it retires.
            // Absent means empty, which is what an edition to nothing already
            // means everywhere below.
            std::string body;
            if (auto itBody = sharedCommit->body.find(toReplace); itBody != sharedCommit->body.end())
                body = itBody->second;
            // Edit reaction
            if (itReact != baseCommit->body.end()) {
                baseCommit->body[toReplace] = body; // Replace body if pending
                it = history.quickAccess.find(itReact->second);
                auto itPending = history.pendingReactions.find(itReact->second);
                if (it != history.quickAccess.end()) {
                    baseCommit = it->second; // Base commit
                    auto itPreviousReact = std::find_if(baseCommit->reactions.begin(),
                                                        baseCommit->reactions.end(),
                                                        [&](const auto& reaction) {
                                                            return reaction.at("id") == editId;
                                                        });
                    if (itPreviousReact != baseCommit->reactions.end()) {
                        (*itPreviousReact)[toReplace] = body;
                        if (body.empty()) {
                            baseCommit->reactions.erase(itPreviousReact);
                            emitSignal<libjami::ConversationSignal::ReactionRemoved>(accountId_,
                                                                                     repository_->id(),
                                                                                     baseCommit->id,
                                                                                     editId);
                        }
                    }
                } else if (itPending != history.pendingReactions.end()) {
                    // Else edit if pending
                    auto itReaction = std::find_if(itPending->second.begin(),
                                                   itPending->second.end(),
                                                   [&](const auto& reaction) { return reaction.at("id") == editId; });
                    if (itReaction != itPending->second.end()) {
                        (*itReaction)[toReplace] = body;
                        if (body.empty())
                            itPending->second.erase(itReaction);
                    }
                } else {
                    // Add to pending edtions
                    messageReceived ? history.pendingEditions[editId].emplace_front(sharedCommit)
                                    : history.pendingEditions[editId].emplace_back(sharedCommit);
                }
            } else {
                // Normal message
                auto editionBody = it->second->body;
                // Tag the superseded body with the commit id that introduced it, so the
                // client can look up per-edition plugin overwrites via quickAccess.
                editionBody["id"] = it->second->latestEditionId.empty() ? it->second->id : it->second->latestEditionId;
                it->second->editions.emplace(it->second->editions.begin(), std::move(editionBody));
#ifdef ENABLE_PLUGIN
                if (const auto boIt = it->second->pluginData.find("bodyOverwrite");
                    boIt != it->second->pluginData.end()) {
                    it->second->editions.front()["bodyOverwrite"] = boIt->second;
                }
#endif
                it->second->body[toReplace] = sharedCommit->body[toReplace];
                it->second->latestEditionId = sharedCommit->id;
                if (toReplace == CommitKey::TID) {
                    // Avoid to replace fileId in client
                    it->second->body["fileId"] = "";
                }
                // Remove reactions
                if (sharedCommit->body.at(toReplace).empty())
                    it->second->reactions.clear();
            }
        }
    } else {
        messageReceived ? history.pendingEditions[editId].emplace_front(sharedCommit)
                        : history.pendingEditions[editId].emplace_back(sharedCommit);
    }
}

bool
Conversation::Impl::handleMessage(History& history,
                                  const std::shared_ptr<libjami::SwarmMessage>& sharedCommit,
                                  bool messageReceived) const
{
    if (messageReceived) {
        // For a received message, we place it at the beginning of the list
        if (!history.messageList.empty())
            sharedCommit->linearizedParent = (*history.messageList.begin())->id;
        history.messageList.emplace_front(sharedCommit);
    } else {
        // For a loaded message, we load from newest to oldest
        // So we change the parent of the last message.
        if (!history.messageList.empty())
            (*history.messageList.rbegin())->linearizedParent = sharedCommit->id;
        history.messageList.emplace_back(sharedCommit);
    }
    // Handle pending reactions/editions
    auto reactIt = history.pendingReactions.find(sharedCommit->id);
    if (reactIt != history.pendingReactions.end()) {
        for (const auto& commitBody : reactIt->second)
            sharedCommit->reactions.emplace_back(commitBody);
        history.pendingReactions.erase(reactIt);
    }
    auto peditIt = history.pendingEditions.find(sharedCommit->id);
    if (peditIt != history.pendingEditions.end()) {
        std::string toReplace = (sharedCommit->type == CommitType::DATA_TRANSFER) ? CommitKey::TID : CommitKey::BODY;
        // Pending editions are stored newest first: replay them oldest first, as handleEdition would.
        for (auto it = peditIt->second.rbegin(); it != peditIt->second.rend(); ++it) {
            const auto& editCommit = *it;
            // Retiring a collaborative document carries no body: absent means empty.
            std::string body;
            if (auto itBody = editCommit->body.find(toReplace); itBody != editCommit->body.end())
                body = itBody->second;
            auto editionBody = sharedCommit->body;
            editionBody["id"] = sharedCommit->latestEditionId.empty() ? sharedCommit->id
                                                                      : sharedCommit->latestEditionId;
            sharedCommit->editions.emplace(sharedCommit->editions.begin(), std::move(editionBody));
            sharedCommit->body[toReplace] = body;
            sharedCommit->latestEditionId = editCommit->id;
            if (toReplace == CommitKey::TID)
                sharedCommit->body["fileId"] = "";
            if (body.empty())
                sharedCommit->reactions.clear();
        }
        history.pendingEditions.erase(peditIt);
    }
    // Announce to client
    if (messageReceived)
        emitSignal<libjami::ConversationSignal::SwarmMessageReceived>(accountId_, repository_->id(), *sharedCommit);
    return !messageReceived;
}

void
Conversation::Impl::rectifyStatus(const std::shared_ptr<libjami::SwarmMessage>& message, History& history) const
{
    auto parentIt = history.quickAccess.find(message->linearizedParent);
    auto currentMessage = message;

    while (parentIt != history.quickAccess.end()) {
        const auto& parent = parentIt->second;
        for (const auto& [peer, value] : message->status) {
            auto parentStatusIt = parent->status.find(peer);
            if (parentStatusIt == parent->status.end() || parentStatusIt->second < value) {
                parent->status[peer] = value;
                emitSignal<libjami::ConfigurationSignal::AccountMessageStatusChanged>(accountId_,
                                                                                      repository_->id(),
                                                                                      peer,
                                                                                      parent->id,
                                                                                      value);
            } else if (parentStatusIt->second >= value) {
                break;
            }
        }
        currentMessage = parent;
        parentIt = history.quickAccess.find(parent->linearizedParent);
    }
}

void
Conversation::Impl::relinearizeAfterMerge(const std::vector<std::map<std::string, std::string>>& commits)
{
    auto& history = loadedHistory_;

    std::set<std::string> newIds;
    for (const auto& c : commits)
        newIds.emplace(c.at(ConversationMapKeys::ID));
    if (newIds.empty())
        return;

    // Walk the log from HEAD, in the order loadMessages() will use, until every
    // announced commit has been seen plus one more commit, the anchor. Everything
    // older than the anchor is left alone, so the anchor must also be older than
    // every message currently shown: commits sharing a timestamp are not guaranteed
    // to keep their relative order once the graph changes.
    auto& list = history.messageList;
    auto oldIt = list.begin();
    std::set<std::string> visited;
    std::vector<std::string> order; // newest first, merges excluded
    size_t remaining = newIds.size();
    bool anchorFound = false;
    repository_->log(
        [&](const auto& id, const auto&, const auto& commit) {
            if (git_commit_parentcount(commit.get()) <= 1)
                return CallbackResult::Ok;
            // A batch of merges alone can still reorder commits sharing a timestamp.
            if (newIds.erase(id))
                --remaining;
            return CallbackResult::Skip;
        },
        [&](auto&& cc) { order.emplace_back(std::move(cc.id)); },
        [&](const auto& id, const auto&, const auto& commit) {
            while (oldIt != list.end() && visited.count((*oldIt)->id))
                ++oldIt;
            // The anchor must follow the affected prefix, not be its last message.
            const bool isAnchor = remaining == 0 && oldIt == list.end() && commit.commitMsg.reactTo.empty()
                                  && commit.commitMsg.editedId.empty();
            visited.emplace(id);
            if (newIds.erase(id))
                --remaining;
            if (remaining != 0)
                return false;
            anchorFound = isAnchor;
            return anchorFound;
        },
        "",
        false);
    if (remaining != 0)
        return; // Should not happen: announced commits are always reachable from HEAD
    std::string anchorId;
    if (anchorFound) {
        anchorId = std::move(order.back());
        order.pop_back();
    }

    // Only displayed messages are part of the linear chain; reactions and edits are not.
    auto isChained = [](const libjami::SwarmMessage& m) {
        auto reactIt = m.body.find(CommitKey::REACT_TO);
        auto editIt = m.body.find(CommitKey::EDIT);
        return (reactIt == m.body.end() || reactIt->second.empty())
               && (editIt == m.body.end() || editIt->second.empty());
    };
    std::vector<std::shared_ptr<libjami::SwarmMessage>> chain; // oldest first
    chain.reserve(order.size());
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        auto q = history.quickAccess.find(*it);
        if (q != history.quickAccess.end() && isChained(*q->second))
            chain.emplace_back(q->second);
    }
    if (chain.empty())
        return;

    // These messages are the newest ones in the history: detach them from the front
    // and put them back in log order.
    std::set<const libjami::SwarmMessage*> detaching;
    for (const auto& msg : chain)
        detaching.emplace(msg.get());
    for (auto it = list.begin(); it != list.end() && !detaching.empty();) {
        if (detaching.erase(it->get()))
            it = list.erase(it);
        else
            ++it;
    }
    for (const auto& msg : chain)
        list.emplace_front(msg);

    // Announce the chain from the first message whose predecessor changed, oldest
    // first: a client that places a message right after its parent needs the whole
    // tail replayed, since a message may keep its parent while that parent moves.
    std::vector<libjami::SwarmMessage> moved;
    const std::string* parentId = &anchorId;
    for (const auto& msg : chain) {
        if (!moved.empty() || msg->linearizedParent != *parentId) {
            msg->linearizedParent = *parentId;
            moved.emplace_back(*msg);
        }
        parentId = &msg->id;
    }
    for (const auto& msg : moved)
        emitSignal<libjami::ConversationSignal::SwarmMessageUpdated>(accountId_, repository_->id(), msg);
}

std::vector<std::shared_ptr<libjami::SwarmMessage>>
Conversation::Impl::addToHistory(History& history,
                                 const std::vector<std::map<std::string, std::string>>& commits,
                                 bool messageReceived,
                                 bool commitFromSelf)
{
    //
    // NOTE: This function makes the following assumptions on its arguments:
    // - The messages in "history" are in reverse chronological order (newest message
    //   first, oldest message last).
    // - If messageReceived is true, then the commits in "commits" are assumed to be in
    //   chronological order (oldest to newest) and to be newer than the ones in "history".
    //   They are therefore inserted at the beginning of the message list.
    // - If messageReceived is false, then the commits in "commits" are assumed to be in
    //   reverse chronological order (newest to oldest) and to be older than the ones in
    //   "history". They are therefore appended at the end of the message list.
    //
    auto acc = account_.lock();
    if (!acc)
        return {};
    auto username = acc->getUsername();
    if (messageReceived && (&history == &loadedHistory_ && history.loading)) {
        std::unique_lock lk(history.mutex);
        history.cv.wait(lk, [&] { return !history.loading; });
    }

    // Only set messages' status on history for client
    bool needToSetMessageStatus = !commitFromSelf && &history == &loadedHistory_;

    std::vector<std::shared_ptr<libjami::SwarmMessage>> sharedCommits;
    // Apply the document removals of this batch before anything else in it.
    //
    // A removal is always newer than the announcement it retires, but the batch is
    // walked oldest first when messages come in and newest first when older ones
    // are paged back in. Acting in batch order would therefore recreate the
    // repository of every deleted document each time the user scrolls up.
    for (const auto& commit : commits) {
        auto typeIt = commit.find(CommitKey::TYPE);
        if (typeIt == commit.end() || typeIt->second != CommitType::COLLAB_DOC)
            continue;
        auto editIt = commit.find(CommitKey::EDIT);
        if (editIt == commit.end() || editIt->second.empty())
            continue;
        // A removal names no document of its own: which one it retires is read from
        // the announcement it edits, the only commit the swarm ties to its author.
        // Otherwise a member could retire somebody else's document.
        if (auto announcement = repository_->getCommit(editIt->second)) {
            const auto& docId = announcement->commitMsg.uri;
            if (!docId.empty())
                acc->collaborativeEditing()->onDocumentRemoved(repository_->id(), docId);
        }
    }
    for (const auto& commit : commits) {
        auto commitId = commit.at("id");
        if (history.quickAccess.find(commitId) != history.quickAccess.end())
            continue; // Already present
        auto typeIt = commit.find(CommitKey::TYPE);
        // Nothing to show for the client, skip
        if (typeIt != commit.end() && typeIt->second == CommitType::MERGE)
            continue;
        // A collaborative document is announced here, but its content lives in a
        // separate repository: make sure that repository exists locally so it can
        // be replicated. The commit itself falls through and is displayed like a
        // shared file.
        if (typeIt != commit.end() && typeIt->second == CommitType::COLLAB_DOC) {
            // Removals were applied above, before any announcement of this batch.
            auto editIt = commit.find(CommitKey::EDIT);
            bool isRemoval = editIt != commit.end() && !editIt->second.empty();
            if (!isRemoval) {
                if (auto uriIt = commit.find(CommitKey::URI); uriIt != commit.end() && !uriIt->second.empty())
                    acc->collaborativeEditing()->onDocumentAnnounced(repository_->id(), uriIt->second);
            }
        }

        auto sharedCommit = std::make_shared<libjami::SwarmMessage>();
        sharedCommit->fromMapStringString(commit);

        if (needToSetMessageStatus) {
            std::lock_guard lk(messageStatusMtx_);
            // Check if we already have status information for the commit.
            auto itFuture = futureStatus.find(sharedCommit->id);
            if (itFuture != futureStatus.end()) {
                sharedCommit->status = std::move(itFuture->second);
                futureStatus.erase(itFuture);
            }
        }
        sharedCommits.emplace_back(sharedCommit);
    }

    if (needToSetMessageStatus) {
        constexpr int32_t SENDING = static_cast<int32_t>(libjami::Account::MessageStates::SENDING);
        constexpr int32_t SENT = static_cast<int32_t>(libjami::Account::MessageStates::SENT);
        constexpr int32_t DISPLAYED = static_cast<int32_t>(libjami::Account::MessageStates::DISPLAYED);

        std::lock_guard lk(messageStatusMtx_);
        for (const auto& member : repository_->members()) {
            // For each member, we iterate over the commits to add in reverse chronological
            // order (i.e. from newest to oldest) and set their status from the point of view
            // of that member (as best we can given the information we have).
            //
            // The key assumption made in order to compute the status is that it can never decrease
            // (with respect to the ordering SENDING < SENT < DISPLAYED) as we go back in time. We
            // therefore start by setting the "status" variable below to the lowest possible value,
            // and increase it when we encounter a commit for which it is justified to do so.
            //
            // If messageReceived is true, then the commits we are adding are the most recent in the
            // conversation history, so the lowest possible value is SENDING.
            //
            // If messageReceived is false, then the commits we are adding are older than the ones
            // that are already in the history, so the lowest possible value is the status of the
            // oldest message in the history so far, which is stored in memberToStatus.
            auto status = SENDING;
            if (!messageReceived) {
                auto cache = memberToStatus[member.uri];
                if (cache > status)
                    status = cache;
            }
            auto& messagesStatus = messagesStatus_[member.uri];

            for (auto it = sharedCommits.rbegin(); it != sharedCommits.rend(); it++) {
                auto sharedCommit = *it;
                auto previousStatus = status;
                auto& commitStatus = sharedCommit->status[member.uri];

                // Compute status for the current commit.
                if (status < SENT && messagesStatus["fetched"] == sharedCommit->id) {
                    status = SENT;
                }
                if (messagesStatus["read"] == sharedCommit->id) {
                    status = DISPLAYED;
                }
                if (member.uri == sharedCommit->body.at("author")) {
                    status = DISPLAYED;
                }
                if (status < commitStatus) {
                    status = commitStatus;
                }

                // Store computed value.
                commitStatus = status;

                // Update messagesStatus_ if needed.
                if (previousStatus == SENDING && status >= SENT) {
                    messagesStatus["fetched"] = sharedCommit->id;
                }
                if (previousStatus <= SENT && status == DISPLAYED) {
                    messagesStatus["read"] = sharedCommit->id;
                }
            }

            if (!messageReceived) {
                // Update memberToStatus with the status of the last (i.e. oldest) added commit.
                memberToStatus[member.uri] = status;
            }
        }
    }

    std::vector<std::shared_ptr<libjami::SwarmMessage>> messages;
    for (const auto& sharedCommit : sharedCommits) {
        history.quickAccess[sharedCommit->id] = sharedCommit;

        auto reactToIt = sharedCommit->body.find(CommitKey::REACT_TO);
        auto editIt = sharedCommit->body.find(CommitKey::EDIT);
        if (reactToIt != sharedCommit->body.end() && !reactToIt->second.empty()) {
            handleReaction(history, sharedCommit);
        } else if (editIt != sharedCommit->body.end() && !editIt->second.empty()) {
            handleEdition(history, sharedCommit, messageReceived);
        } else if (handleMessage(history, sharedCommit, messageReceived)) {
            messages.emplace_back(sharedCommit);
        }
        rectifyStatus(sharedCommit, history);
    }

    return messages;
}

Conversation::Conversation(const std::shared_ptr<JamiAccount>& account,
                           ConversationMode mode,
                           const std::string& otherMember)
    : pimpl_ {new Impl {account, mode, otherMember}}
{}

Conversation::Conversation(const std::shared_ptr<JamiAccount>& account, const std::string& conversationId)
    : pimpl_ {new Impl {account, conversationId}}
{}

Conversation::Conversation(const std::shared_ptr<JamiAccount>& account,
                           const std::string& remoteDevice,
                           const std::string& conversationId)
    : pimpl_ {new Impl {account, remoteDevice, conversationId}}
{}

#ifdef LIBJAMI_TEST
Conversation::Conversation(std::unique_ptr<ConversationRepository>&& repository,
                           const std::shared_ptr<JamiAccount>& account,
                           std::vector<ConversationCommit>&& commits)
    : pimpl_ {new Impl {std::move(repository), account, std::move(commits)}}
{}
#endif

Conversation::~Conversation() {}

std::string
Conversation::id() const
{
    return pimpl_->repository_ ? pimpl_->repository_->id() : "";
}

void
Conversation::addMember(const std::string& contactUri, const OnDoneCb& cb, bool allowUnban)
{
    try {
        if (mode() == ConversationMode::ONE_TO_ONE) {
            // Only authorize to add left members
            auto initialMembers = getInitialMembers();
            auto it = std::find(initialMembers.begin(), initialMembers.end(), contactUri);
            if (it == initialMembers.end()) {
                JAMI_WARNING("Unable to add new member in one to one conversation");
                cb(false, "");
                return;
            }
        }
    } catch (const std::exception& e) {
        JAMI_WARNING("Unable to get mode: {}", e.what());
        cb(false, "");
        return;
    }
    if (isMember(contactUri, true)) {
        JAMI_WARNING("Unable to add member {} because it's already a member", contactUri);
        cb(false, "");
        return;
    }
    if (isMemberBanned(contactUri)) {
        if (allowUnban && pimpl_->isAdmin()) {
            dht::ThreadPool::io().run([w = weak(), contactUri = std::move(contactUri), cb = std::move(cb)] {
                if (auto sthis = w.lock()) {
                    auto members = sthis->pimpl_->repository_->members();
                    auto type = sthis->pimpl_->memberBanType(contactUri);
                    if (type.empty()) {
                        cb(false, {});
                        return;
                    }
                    sthis->pimpl_->voteUnban(contactUri, type, cb);
                }
            });
        } else {
            JAMI_WARNING("Unable to add member {} because this member is blocked", contactUri);
            cb(false, "");
        }
        return;
    }

    dht::ThreadPool::io().run([w = weak(), contactUri, cb, allowUnban] {
        if (auto sthis = w.lock()) {
            // Add member files and commit
            std::unique_lock lk(sthis->pimpl_->writeMtx_);
            std::string commit;
            if (allowUnban || (!sthis->isRemoving() && !sthis->isMemberBanned(contactUri)))
                commit = sthis->pimpl_->repository_->addMember(contactUri);
            if (not commit.empty())
                sthis->pimpl_->announce(commit, true);
            lk.unlock();
            if (cb)
                cb(!commit.empty(), commit);
        } else if (cb) {
            cb(false, {});
        }
    });
}

std::shared_ptr<dhtnet::ChannelSocket>
Conversation::gitSocket(const DeviceId& deviceId) const
{
    return pimpl_->gitSocket(deviceId);
}

void
Conversation::addGitSocket(const DeviceId& deviceId, const std::shared_ptr<dhtnet::ChannelSocket>& socket)
{
    pimpl_->addGitSocket(deviceId, socket);
}

void
Conversation::removeGitSocket(const DeviceId& deviceId, const std::shared_ptr<dhtnet::ChannelSocket>& expected)
{
    pimpl_->removeGitSocket(deviceId, expected);
}

void
Conversation::shutdownConnections()
{
    GitSocketList gitSockets;
    {
        std::lock_guard lk(pimpl_->gitSocketMtx_);
        gitSockets = std::move(pimpl_->gitSocketList_);
        pimpl_->gitSocketList_.clear();
    }
    // Closing the channels wakes up any fetch currently blocked reading from them.
    gitSockets.clear();
    if (pimpl_->swarmManager_)
        pimpl_->swarmManager_->shutdown();
}

void
Conversation::connectivityChanged()
{
    if (pimpl_->swarmManager_)
        pimpl_->swarmManager_->maintainBuckets();
}

std::vector<jami::DeviceId>
Conversation::getDeviceIdList() const
{
    return pimpl_->swarmManager_->getAllNodes();
}

std::shared_ptr<Typers>
Conversation::typers() const
{
    return pimpl_->typers_;
}

std::vector<std::map<std::string, std::string>>
Conversation::getConnectivity() const
{
    return pimpl_->getConnectivity();
}

void
Conversation::Impl::voteUnban(const std::string& contactUri, const std::string_view type, const OnDoneCb& cb)
{
    // Check if admin
    if (!isAdmin()) {
        JAMI_WARNING("You're not an admin of this repo. Unable to unblock {}", contactUri);
        cb(false, {});
        return;
    }

    // Vote for removal
    std::unique_lock lk(writeMtx_);
    auto voteCommit = repository_->voteUnban(contactUri, type);
    if (voteCommit.empty()) {
        JAMI_WARNING("Unbanning {} failed", contactUri);
        cb(false, "");
        return;
    }

    auto lastId = voteCommit;
    std::vector<std::string> commits;
    commits.emplace_back(voteCommit);

    // If admin, check vote
    auto resolveCommit = repository_->resolveVote(contactUri, type, CommitAction::UNBAN);
    if (!resolveCommit.empty()) {
        commits.emplace_back(resolveCommit);
        lastId = resolveCommit;
        JAMI_WARNING("Vote solved for unbanning {}.", contactUri);
    }
    announce(commits, true);
    lk.unlock();
    if (cb)
        cb(!lastId.empty(), lastId);
}

void
Conversation::removeMember(const std::string& contactUri, bool isDevice, const OnDoneCb& cb)
{
    dht::ThreadPool::io().run(
        [w = weak(), contactUri = std::move(contactUri), isDevice = std::move(isDevice), cb = std::move(cb)] {
            if (auto sthis = w.lock()) {
                // Check if admin
                if (!sthis->pimpl_->isAdmin()) {
                    JAMI_WARNING("You're not an admin of this repo. Unable to block {}", contactUri);
                    cb(false, {});
                    return;
                }

                // Get current user type
                std::string type;
                if (isDevice) {
                    type = "devices";
                } else {
                    auto members = sthis->pimpl_->repository_->members();
                    for (const auto& member : members) {
                        if (member.uri == contactUri) {
                            if (member.role == MemberRole::INVITED) {
                                type = "invited";
                            } else if (member.role == MemberRole::ADMIN) {
                                type = "admins";
                            } else if (member.role == MemberRole::MEMBER) {
                                type = "members";
                            }
                            break;
                        }
                    }
                    if (type.empty()) {
                        cb(false, {});
                        return;
                    }
                }

                // Vote for removal
                std::unique_lock lk(sthis->pimpl_->writeMtx_);
                auto voteCommit = sthis->pimpl_->repository_->voteKick(contactUri, type);
                if (voteCommit.empty()) {
                    JAMI_WARNING("Kicking {} failed", contactUri);
                    cb(false, "");
                    return;
                }

                auto lastId = voteCommit;
                std::vector<std::string> commits;
                commits.emplace_back(voteCommit);

                // If admin, check vote
                auto resolveCommit = sthis->pimpl_->repository_->resolveVote(contactUri, type, CommitAction::BAN);
                if (!resolveCommit.empty()) {
                    commits.emplace_back(resolveCommit);
                    lastId = resolveCommit;
                    JAMI_WARNING("Vote solved for {}. {} banned", contactUri, isDevice ? "Device" : "Member");
                    if (isDevice)
                        sthis->pimpl_->disconnectFromDevice(DeviceId(contactUri));
                    else
                        sthis->pimpl_->disconnectFromPeer(contactUri);
                }

                sthis->pimpl_->announce(commits, true);
                lk.unlock();
                cb(!lastId.empty(), lastId);
            }
        });
}

std::vector<std::string>
Conversation::Impl::changeMemberRole(const std::string& contactUri, bool promote)
{
    if (!promote && contactUri == userId_) {
        auto commit = repository_->stepDown();
        if (commit.empty())
            return {};
        return {std::move(commit)};
    }
    std::string_view action = promote ? CommitAction::PROMOTE : CommitAction::DEMOTE;
    std::vector<std::string> commits;
    auto vote = repository_->voteRoleChange(contactUri, action);
    if (!vote.empty())
        commits.emplace_back(std::move(vote));
    // Pending votes may suffice without a new one, for example after an admin left
    auto resolution = repository_->resolveVote(contactUri, promote ? "members" : "admins", std::string(action));
    if (!resolution.empty()) {
        JAMI_WARNING("Vote solved for {}. Role of {} changed", action, contactUri);
        commits.emplace_back(std::move(resolution));
    }
    return commits;
}

void
Conversation::changeMemberRole(const std::string& contactUri, bool promote, const OnDoneCb& cb)
{
    dht::ThreadPool::io().run([w = weak(), contactUri, promote, cb] {
        auto sthis = w.lock();
        if (!sthis)
            return;
        if (!sthis->pimpl_->isAdmin()) {
            JAMI_WARNING("You're not an admin of this repo. Unable to change the role of {}", contactUri);
            if (cb)
                cb(false, {});
            return;
        }

        std::unique_lock lk(sthis->pimpl_->writeMtx_);
        auto commits = sthis->pimpl_->changeMemberRole(contactUri, promote);
        if (commits.empty()) {
            JAMI_WARNING("No vote added and no role changed for {}", contactUri);
            lk.unlock();
            if (cb)
                cb(false, {});
            return;
        }
        auto lastId = commits.back();
        sthis->pimpl_->announce(commits, true);
        lk.unlock();
        if (cb)
            cb(true, lastId);
    });
}

void
Conversation::setApprovalThreshold(const std::string& threshold, const OnDoneCb& cb)
{
    dht::ThreadPool::io().run([w = weak(), threshold, cb] {
        auto sthis = w.lock();
        if (!sthis)
            return;
        if (!sthis->pimpl_->isAdmin()) {
            JAMI_WARNING("You're not an admin of this repo. Unable to change the approval threshold");
            if (cb)
                cb(false, {});
            return;
        }

        auto& repo = sthis->pimpl_->repository_;
        std::unique_lock lk(sthis->pimpl_->writeMtx_);
        std::vector<std::string> commits;
        auto voteCommit = repo->voteApprovalThreshold(threshold);
        if (!voteCommit.empty())
            commits.emplace_back(std::move(voteCommit));
        // Pending votes may suffice without a new one, for example after an admin left
        auto resolveCommit = repo->resolveApprovalThreshold(threshold);
        auto applied = !resolveCommit.empty();
        if (applied)
            commits.emplace_back(std::move(resolveCommit));
        if (commits.empty()) {
            JAMI_WARNING("No vote added and no approval threshold changed to {}", threshold);
            lk.unlock();
            if (cb)
                cb(false, {});
            return;
        }
        auto lastId = commits.back();
        sthis->pimpl_->announce(commits, true);
        lk.unlock();
        if (cb)
            cb(true, lastId);
        if (applied && repo->mode() != ConversationMode::DOCUMENT)
            emitSignal<libjami::ConversationSignal::ConversationProfileUpdated>(sthis->pimpl_->accountId_,
                                                                                repo->id(),
                                                                                repo->infos());
    });
}

std::vector<std::map<std::string, std::string>>
Conversation::votes() const
{
    return pimpl_->repository_->votes();
}

std::vector<std::map<std::string, std::string>>
Conversation::getMembers(bool includeInvited, bool includeLeft, bool includeBanned) const
{
    return pimpl_->getMembers(includeInvited, includeLeft, includeBanned);
}

std::vector<std::map<std::string, std::string>>
Conversation::getTrackedMembers() const
{
    return pimpl_->getTrackedMembers();
}

std::set<std::string>
Conversation::memberUris(std::string_view filter, const std::set<MemberRole>& filteredRoles) const
{
    return pimpl_->repository_->memberUris(filter, filteredRoles);
}

std::vector<NodeId>
Conversation::peersToSyncWith() const
{
    auto s = pimpl_->swarmManager_->getConnectedNodes();
    std::lock_guard lk(pimpl_->gitSocketMtx_);
    for (const auto& [deviceId, _] : pimpl_->gitSocketList_)
        if (std::find(s.cbegin(), s.cend(), deviceId) == s.cend())
            s.emplace_back(deviceId);
    return s;
}

std::vector<MobileNodeTarget>
Conversation::mobileNodesToNotify() const
{
    std::vector<MobileNodeTarget> targets;
    auto account = pimpl_->account_.lock();
    if (!account)
        return targets;
    for (const auto& info : pimpl_->swarmManager_->getMobileNodeInfosToNotify()) {
        const auto deviceId = info.id.toString();
        auto uri = uriFromDevice(deviceId);
        // A verified lease binds the device to its issuer, so the account URI is
        // already known without touching the certificate.
        if (uri.empty() && info.lease)
            uri = info.lease->issuer_id.toString();
        if (uri.empty()) {
            auto cert = account->certStore().getCertificate(deviceId);
            if (cert && cert->issuer)
                uri = cert->issuer->getId().toString();
        }
        if (!uri.empty() && isPeerAuthorized(uri, deviceId, false))
            targets.emplace_back(MobileNodeTarget {info.id, std::move(uri)});
    }
    return targets;
}

bool
Conversation::isBootstrapped() const
{
    return pimpl_->swarmManager_->isConnected();
}

std::string
Conversation::uriFromDevice(const std::string& deviceId) const
{
    return pimpl_->repository_->uriFromDevice(deviceId);
}

std::map<std::string, std::vector<DeviceId>>
Conversation::memberDevices() const
{
    return pimpl_->repository_->devices();
}

void
Conversation::monitor()
{
    pimpl_->swarmManager_->getRoutingTable().printRoutingTable();
}

std::string
Conversation::join()
{
    std::lock_guard lk(pimpl_->writeMtx_);
    auto commit = pimpl_->repository_->join();
    if (!commit.empty())
        pimpl_->isRemoving_ = false;
    return commit;
}

bool
Conversation::isMember(const std::string& uri, bool includeInvited) const
{
    auto uriCrt = uri + ".crt"sv;
    if (std::filesystem::is_regular_file(pimpl_->repoPath_ / MemberPath::ADMINS / uriCrt)
        || std::filesystem::is_regular_file(pimpl_->repoPath_ / MemberPath::MEMBERS / uriCrt)) {
        return true;
    }
    if (includeInvited) {
        if (std::filesystem::is_regular_file(pimpl_->repoPath_ / MemberPath::INVITED / uri)) {
            return true;
        }
        if (mode() == ConversationMode::ONE_TO_ONE) {
            for (const auto& member : getInitialMembers()) {
                if (member == uri)
                    return true;
            }
        }
    }
    return false;
}

bool
Conversation::isMemberBanned(const std::string& uri) const
{
    return !pimpl_->memberBanType(uri).empty();
}

bool
Conversation::isDeviceBanned(const std::string& deviceId) const
{
    return pimpl_->isDeviceBanned(deviceId);
}

std::vector<std::string>
Conversation::permissions(const std::string& uri) const
{
    return pimpl_->repository_->permissions(uri);
}

bool
Conversation::isPeerAuthorized(const std::string& uri, const std::string& deviceId, bool includeInvited) const
{
    return !isMemberBanned(uri) && !isDeviceBanned(deviceId) && isMember(uri, includeInvited);
}

bool
Conversation::isPeerCertificateAuthorized(const dht::crypto::Certificate& certificate) const
{
    if (!certificate.issuer)
        return false;

    const auto memberUri = certificate.issuer->getId().toString();
    const auto deviceId = certificate.getLongId().toString();
    return isPeerAuthorized(memberUri, deviceId, false)
           && pimpl_->repository_->isDeviceCertificateFromMember(certificate);
}

void
Conversation::createCommit(CommitMessage&& message, OnCommitCb&& onCommit, OnDoneCb&& cb)
{
    if (!message.replyTo.empty()) {
        if (!pimpl_->repository_->hasCommit(message.replyTo)) {
            JAMI_ERROR("Replying to invalid commit {}", message.replyTo);
            return;
        }
    }
    dht::ThreadPool::io().run(
        [w = weak(), message = std::move(message), onCommit = std::move(onCommit), cb = std::move(cb)] {
            if (auto sthis = w.lock()) {
                std::unique_lock lk(sthis->pimpl_->writeMtx_);
                auto commit = sthis->pimpl_->repository_->commitMessage(message.toString());
                lk.unlock();
                if (onCommit)
                    onCommit(commit);
                sthis->pimpl_->announce(commit, true);
                if (cb)
                    cb(!commit.empty(), commit);
            }
        });
}

bool
Conversation::hasCommit(const std::string& commitId) const
{
    return pimpl_->repository_->hasCommit(commitId);
}

std::optional<ConversationCommit>
Conversation::getCommit(const std::string& commitId) const
{
    return pimpl_->repository_->getCommit(commitId);
}

namespace {
/**
 * Announcement commit ids retired by a removal, from a full conversation log.
 *
 * Which document a removal retires is read from the announcement it edits, never from
 * the removal itself: the swarm only checks that an edition carries the author of the
 * commit it edits, so trusting an id carried by the removal would let a member retire
 * a document somebody else created.
 */
std::set<std::string>
retiredAnnouncements(const std::vector<std::map<std::string, std::string>>& commits)
{
    std::set<std::string> retired;
    for (const auto& commit : commits) {
        auto typeIt = commit.find(CommitKey::TYPE);
        if (typeIt == commit.end() || typeIt->second != CommitType::COLLAB_DOC)
            continue;
        if (auto editIt = commit.find(CommitKey::EDIT); editIt != commit.end() && !editIt->second.empty())
            retired.emplace(editIt->second);
    }
    return retired;
}
} // namespace

std::vector<std::map<std::string, std::string>>
Conversation::collaborativeDocuments() const
{
    if (!pimpl_->repository_)
        return {};
    // Read straight from git so documents are found even when their announcing commit
    // is not (or no longer) in the loaded message window.
    LogOptions options;
    options.skipMerge = true;
    auto commits = pimpl_->repository_->convCommitsToMap(pimpl_->repository_->log(options));
    auto retired = retiredAnnouncements(commits);
    std::vector<std::map<std::string, std::string>> result;
    for (auto& commit : commits) {
        auto typeIt = commit.find(CommitKey::TYPE);
        if (typeIt == commit.end() || typeIt->second != CommitType::COLLAB_DOC)
            continue;
        auto uriIt = commit.find(CommitKey::URI);
        if (uriIt == commit.end() || uriIt->second.empty())
            continue;
        auto idIt = commit.find("id");
        if (idIt != commit.end() && retired.count(idIt->second) != 0)
            continue;
        // A document is addressed by its own id everywhere -- opening, renaming,
        // removing -- so that is what "id" carries here; the commit's own id only
        // says which timeline interaction announced it.
        result.push_back({{"id", uriIt->second},
                          {"announcement", idIt != commit.end() ? idIt->second : ""},
                          {"displayName", commit[CommitKey::DISPLAY_NAME]},
                          {"mimeType", commit[CommitKey::MIME_TYPE]},
                          {"author", commit["author"]},
                          {"timestamp", commit["timestamp"]}});
    }
    return result;
}

void
Conversation::loadMessages(const OnLoadMessages& cb, const LogOptions& options)
{
    if (!cb)
        return;
    dht::ThreadPool::io().run([w = weak(), cb = std::move(cb), options] {
        if (auto sthis = w.lock()) {
            std::unique_lock lk(sthis->pimpl_->loadedHistory_.mutex);
            auto result = sthis->pimpl_->loadMessages(options);
            lk.unlock();
            cb(std::move(result));
        }
    });
}

void
Conversation::Impl::loadMissingBodyOverwrites()
{
#ifdef ENABLE_PLUGIN
    auto& pluginChatManager = Manager::instance().getJamiPluginManager().getChatServicesManager();
    if (!pluginChatManager.hasHandlers()) {
        return;
    }

    const auto& convId = repository_->id();

    // Collect all TEXT commits (originals and editions) missing a bodyOverwrite.
    std::vector<libjami::SwarmMessage> batch;
    {
        std::lock_guard const lk(loadedHistory_.mutex);
        for (const auto& msg : loadedHistory_.quickAccess | std::views::values) {
            if (msg->type == CommitType::TEXT
                && ((msg->editions.empty() && !msg->pluginData.contains("bodyOverwrite"))
                    || (!msg->editions.empty() && !msg->editions.back().contains("bodyOverwrite")))) {
                batch.push_back(*msg);
            }
        }
    }

    if (batch.empty()) {
        return;
    }

    // Single plugin call for all messages at once.
    pluginChatManager.transformSwarmMessages(batch, accountId_, convId);

    // Write results back, deduplicate by signal-message id (multiple editions → same original).
    std::map<std::string, libjami::SwarmMessage> signalMap;
    {
        std::lock_guard const lk(loadedHistory_.mutex);
        for (const auto& transformed : batch) {
            const auto boIt = transformed.pluginData.find("bodyOverwrite");
            if (boIt == transformed.pluginData.end() || boIt->second.empty()) {
                if (const auto it = loadedHistory_.quickAccess.find(transformed.id);
                    it != loadedHistory_.quickAccess.end()) {
                    it->second->pluginData["bodyOverwrite"] = "";
                }
                continue;
            }
            if (auto signalMsg = injectEditionOverwrites(transformed.id, boIt->second); !signalMsg.id.empty()) {
                signalMap[signalMsg.id] = std::move(signalMsg);
            }
        }
    }
    for (const auto& msg : signalMap | std::views::values) {
        emitSignal<libjami::ConversationSignal::SwarmMessageUpdated>(accountId_, convId, msg);
    }
#endif
}

void
Conversation::loadMissingBodyOverwrites() const
{
    pimpl_->loadMissingBodyOverwrites();
}

void
Conversation::Impl::reloadBodyOverwriteMessages()
{
#ifdef ENABLE_PLUGIN
    // Clear all bodyOverwrite* entries so loadMissingBodyOverwrites() reload all body overwrites.
    {
        std::lock_guard const lk(loadedHistory_.mutex);
        for (const auto& msg : loadedHistory_.quickAccess | std::views::values) {
            if (msg->editions.empty()) {
                msg->pluginData.erase("bodyOverwrite");
            } else {
                msg->pluginData.erase("bodyOverwrite");
                for (auto& edition : msg->editions) {
                    edition.erase("bodyOverwrite");
                }
            }
        }
    }
    loadMissingBodyOverwrites();
#endif
}

void
Conversation::reloadBodyOverwriteMessages() const
{
    pimpl_->reloadBodyOverwriteMessages();
}

void
Conversation::Impl::updateMessageBodyOverwrite(const std::string& messageId, const std::string_view bodyOverwrite)
{
#ifdef ENABLE_PLUGIN
    const auto& convId = repository_->id();
    libjami::SwarmMessage signalMsg;
    {
        std::lock_guard const lk(loadedHistory_.mutex);
        signalMsg = injectEditionOverwrites(messageId, bodyOverwrite);
    }
    if (!signalMsg.id.empty()) {
        emitSignal<libjami::ConversationSignal::SwarmMessageUpdated>(accountId_, convId, signalMsg);
    }
#endif
}

void
Conversation::updateMessageBodyOverwrite(const std::string& messageId, const std::string& bodyOverwrite) const
{
    pimpl_->updateMessageBodyOverwrite(messageId, bodyOverwrite);
}

void
Conversation::Impl::clearBodyOverwrites()
{
#ifdef ENABLE_PLUGIN
    const auto convId = repository_->id();
    std::map<std::string, libjami::SwarmMessage> signalMap;
    {
        std::lock_guard const lk(loadedHistory_.mutex);
        // Track which message ids need a signal: their own overwrite was cleared,
        // or one of their edition commits' overwrite was cleared.
        for (const auto& [id, msg] : loadedHistory_.quickAccess) {
            if (msg->editions.empty()) {
                msg->pluginData.erase("bodyOverwrite");
                if (!msg->body.contains(CommitKey::EDIT)) {
                    signalMap[id] = *msg;
                }
            } else {
                msg->pluginData.erase("bodyOverwrite");
                for (auto& edition : msg->editions) {
                    edition.erase("bodyOverwrite");
                }
                signalMap[id] = *msg;
            }
        }
    }
    for (const auto& msg : signalMap | std::views::values) {
        emitSignal<libjami::ConversationSignal::SwarmMessageUpdated>(accountId_, convId, msg);
    }
#endif
}

void
Conversation::clearBodyOverwrites() const
{
    pimpl_->clearBodyOverwrites();
}

void
Conversation::clearCache()
{
    std::lock_guard lk(pimpl_->loadedHistory_.mutex);
    pimpl_->loadedHistory_.messageList.clear();
    pimpl_->loadedHistory_.quickAccess.clear();
    pimpl_->loadedHistory_.pendingEditions.clear();
    pimpl_->loadedHistory_.pendingReactions.clear();
    {
        std::lock_guard lk(pimpl_->messageStatusMtx_);
        pimpl_->memberToStatus.clear();
    }
}

std::string
Conversation::lastCommitId() const
{
    {
        std::lock_guard lk(pimpl_->loadedHistory_.mutex);
        if (!pimpl_->loadedHistory_.messageList.empty())
            return (*pimpl_->loadedHistory_.messageList.begin())->id;
    }
    LogOptions options;
    options.nbOfCommits = 1;
    options.skipMerge = true;
    History optHistory;
    std::scoped_lock lock(pimpl_->writeMtx_, optHistory.mutex);
    auto res = pimpl_->loadMessages(options, &optHistory);
    if (res.empty())
        return {};
    return (*optHistory.messageList.begin())->id;
}

bool
Conversation::pull(const std::string& deviceId, OnPullCb&& cb, std::string commitId)
{
    std::lock_guard lk(pimpl_->pullcbsMtx_);
    auto [it, notInProgress] = pimpl_->fetchingRemotes_.emplace(deviceId,
                                                                std::deque<std::pair<std::string, OnPullCb>>());
    auto& pullcbs = it->second;
    auto itPull = std::find_if(pullcbs.begin(), pullcbs.end(), [&](const auto& elem) {
        return std::get<0>(elem) == commitId;
    });
    if (itPull != pullcbs.end()) {
        JAMI_DEBUG("{} Ignoring request to pull from {:s} with commit {:s}: pull already in progress",
                   pimpl_->toString(),
                   deviceId,
                   commitId);
        cb(false);
        return false;
    }
    JAMI_DEBUG("{} [device {}] Pulling '{:s}'", pimpl_->toString(), deviceId, commitId);
    pullcbs.emplace_back(std::move(commitId), std::move(cb));
    if (notInProgress)
        dht::ThreadPool::io().run([w = weak(), deviceId] {
            if (auto sthis_ = w.lock())
                sthis_->pimpl_->pull(deviceId);
        });
    return true;
}

void
Conversation::Impl::pull(const std::string& deviceId)
{
    auto& repo = repository_;

    std::string commitId;
    OnPullCb cb;
    while (true) {
        {
            std::lock_guard lk(pullcbsMtx_);
            auto it = fetchingRemotes_.find(deviceId);
            if (it == fetchingRemotes_.end()) {
                JAMI_ERROR("Could not find device {:s} in fetchingRemotes", deviceId);
                break;
            }
            auto& pullcbs = it->second;
            if (pullcbs.empty()) {
                fetchingRemotes_.erase(it);
                break;
            }
            auto& elem = pullcbs.front();
            commitId = std::move(std::get<0>(elem));
            cb = std::move(std::get<1>(elem));
            pullcbs.pop_front();
        }
        // If recently fetched, the commit can already be there, so no need to do complex operations
        if (commitId != "" && repo->hasCommit(commitId)) {
            cb(true);
            continue;
        }
        // Pull from remote
        auto fetched = repo->fetch(deviceId);
        if (!fetched) {
            cb(false);
            continue;
        }

        auto oldHead = repo->getHead();

        std::unique_lock lk(writeMtx_);
        auto commits = repo->mergeHistory(deviceId,
                                          [this](const std::string& peerUri) { this->disconnectFromPeer(peerUri); });
        if (!commits.empty()) {
            announce(commits);
        }
        lk.unlock();

        bool commitFound = false;
        if (commitId != "") {
            // If `commitId` is non-empty, then we were attempting to pull a specific commit.
            // We need to check if we actually got it; the fact that the fetch above was
            // successful doesn't guarantee that we did.
            for (const auto& commit : commits) {
                if (commit.at("id") == commitId) {
                    commitFound = true;
                    break;
                }
            }
        } else {
            commitFound = true;
        }
        if (!commitFound)
            JAMI_WARNING("Successfully fetched from device {} but didn't receive expected commit {}",
                         deviceId,
                         commitId);
        // WARNING: If its argument is `true`, this callback will attempt to send a message notification
        //          for commit `commitId` to other members of the swarm. It's important that we only
        //          send these notifications if we actually have the commit. Otherwise, we can end up
        //          in a situation where the members of the swarm keep sending notifications to each
        //          other for a commit that none of them have (note that we are unable to rule this out, as
        //          nothing prevents a malicious user from intentionally sending a notification with
        //          a fake commit ID).
        if (cb)
            cb(commitFound);

        // Announce if profile changed
        if (!commits.empty()) {
            auto diffStats = repo->diffStats("HEAD", oldHead);
            auto changedFiles = repo->changedFiles(diffStats);
            auto changed = [&](std::string_view file) {
                return std::find(changedFiles.begin(), changedFiles.end(), file) != changedFiles.end();
            };
            if (changed("profile.vcf") || changed(ApprovalThreshold::FILE_PATH)) {
                emitSignal<libjami::ConversationSignal::ConversationProfileUpdated>(accountId_,
                                                                                    repo->id(),
                                                                                    repo->infos());
            }
        }
    }
    // Merge the packs the fetches stored, if they are too many. This runs once
    // the pulls are done, and without any lock, so that nobody waits for it.
    repo->repack();
}

void
Conversation::sync(const std::string& member, const std::string& deviceId, OnPullCb&& cb, std::string commitId)
{
    pull(deviceId, std::move(cb), commitId);
    dht::ThreadPool::io().run([member, deviceId, w = weak_from_this()] {
        auto sthis = w.lock();
        if (!sthis)
            return;
        // For waiting request, downloadFile
        for (const auto& wr : sthis->dataTransfer()->waitingRequests()) {
            sthis->downloadFile(wr.interactionId, wr.fileId, wr.path, member, deviceId);
        }
    });
}

std::map<std::string, std::string>
Conversation::generateInvitation(TimePoint sent, bool silent) const
{
    // Invite the new member to the conversation
    Json::Value root;
    auto& metadata = root[ConversationMapKeys::METADATAS];
    for (const auto& [k, v] : infos()) {
        if (v.size() >= 64000) {
            JAMI_WARNING("Cutting invite because the SIP message will be too long");
            continue;
        }
        metadata[k] = v;
    }
    root[ConversationMapKeys::CONVERSATIONID] = id();
    root[ConversationMapKeys::RECEIVED] = Json::Int64(toSecondsSinceEpoch(sent));
    root[ConversationMapKeys::RECEIVED_MS] = Json::Int64(toMillisecondsSinceEpoch(sent));
    if (silent)
        root[ConversationMapKeys::SILENT] = true;
    return {{"application/invite+json", json::toString(root)}};
}

std::string
Conversation::leave()
{
    std::lock_guard lk(pimpl_->writeMtx_);
    const bool follower = mode() == ConversationMode::FEED && !pimpl_->isAdmin();
    auto commit = pimpl_->repository_->leave();
    if (!commit.empty() || !follower)
        setRemovingFlag();
    return commit;
}

void
Conversation::setRemovingFlag()
{
    pimpl_->isRemoving_ = true;
}

bool
Conversation::isRemoving()
{
    return pimpl_->isRemoving_;
}

void
Conversation::erase()
{
    if (pimpl_->conversationDataPath_ != "")
        dhtnet::fileutils::removeAll(pimpl_->conversationDataPath_, true);
    if (!pimpl_->repository_)
        return;
    std::lock_guard lk(pimpl_->writeMtx_);
    pimpl_->repository_->erase();
}

ConversationMode
Conversation::mode() const
{
    return pimpl_->repository_->mode();
}

std::string
Conversation::parentConversationId() const
{
    return pimpl_->repository_->parentConversationId();
}

std::string
Conversation::documentMimeType() const
{
    return pimpl_->repository_->documentMimeType();
}

namespace {
// The base64 update lines of every checkpoint commit in a document log,
// oldest first, i.e. in the order the updates must be replayed.
std::vector<std::string>
collectUpdates(const std::vector<ConversationCommit>& commits)
{
    std::vector<std::string> updates;
    for (auto it = commits.rbegin(); it != commits.rend(); ++it) {
        if (it->commitMsg.type != CommitType::CHECKPOINT)
            continue;
        for (const auto& line : split_string(it->commitMsg.body, '\n'))
            if (!line.empty())
                updates.emplace_back(line);
    }
    return updates;
}
} // namespace

std::vector<std::string>
Conversation::documentUpdates() const
{
    LogOptions options;
    options.skipMerge = true;
    return collectUpdates(pimpl_->repository_->log(options));
}

std::optional<std::vector<std::string>>
Conversation::documentUpdatesAt(const std::string& commitId) const
{
    if (!getCommit(commitId))
        return std::nullopt;
    LogOptions options;
    options.from = commitId;
    options.skipMerge = true;
    return collectUpdates(pimpl_->repository_->log(options));
}

std::vector<std::map<std::string, std::string>>
Conversation::documentHistory(size_t max) const
{
    LogOptions options;
    options.skipMerge = true;
    auto commits = pimpl_->repository_->log(options);
    std::vector<std::map<std::string, std::string>> result;
    for (const auto& commit : commits) {
        if (commit.commitMsg.type != CommitType::CHECKPOINT)
            continue;
        size_t deltas = 0;
        for (const auto& line : split_string(commit.commitMsg.body, '\n'))
            if (!line.empty())
                ++deltas;
        result.emplace_back(std::map<std::string, std::string> {
            {"id", commit.id},
            {"author", commit.authorId},
            {"device", commit.author.email},
            {"timestamp", std::to_string(commit.timestamp)},
            {"deltas", std::to_string(deltas)},
        });
        if (max != 0 && result.size() >= max)
            break;
    }
    return result;
}

std::pair<std::string, std::string>
Conversation::addDocumentAttachment(const std::vector<uint8_t>& data)
{
    std::unique_lock lk(pimpl_->writeMtx_);
    auto headBefore = pimpl_->repository_->getHead();
    auto attachmentId = pimpl_->repository_->addAttachment(data);
    if (attachmentId.empty())
        return {};
    auto head = pimpl_->repository_->getHead();
    if (head == headBefore)
        return {attachmentId, {}}; // Same content already attached, nothing new to announce
    pimpl_->announce(head, true);
    return {attachmentId, head};
}

std::vector<uint8_t>
Conversation::documentAttachment(const std::string& attachmentId) const
{
    return pimpl_->repository_->attachment(attachmentId);
}

std::vector<std::string>
Conversation::documentAttachmentIds() const
{
    return pimpl_->repository_->attachmentIds();
}

std::vector<std::string>
Conversation::getInitialMembers() const
{
    return pimpl_->repository_->getInitialMembers();
}

bool
Conversation::isInitialMember(const std::string& uri) const
{
    auto members = getInitialMembers();
    return std::find(members.begin(), members.end(), uri) != members.end();
}

void
Conversation::updateInfos(const std::map<std::string, std::string>& map, const OnDoneCb& cb)
{
    auto update = [w = weak(), map, cb] {
        if (auto sthis = w.lock()) {
            auto& repo = sthis->pimpl_->repository_;
            std::unique_lock lk(sthis->pimpl_->writeMtx_);
            auto commit = repo->updateInfos(map);
            sthis->pimpl_->announce(commit, true);
            lk.unlock();
            if (cb)
                cb(!commit.empty(), commit);
            if (repo->mode() == ConversationMode::DOCUMENT)
                return; // A document is not a conversation for the client; a rename
                        // is reported through CollaborativeDocumentRenamed instead
            emitSignal<libjami::ConversationSignal::ConversationProfileUpdated>(sthis->pimpl_->accountId_,
                                                                                repo->id(),
                                                                                repo->infos());
        }
    };
    // Feed creation sends invitations immediately after updating the profile.
    // There is no intervening repository add to precede sending the metadata.
    if (mode() == ConversationMode::FEED)
        update();
    else
        dht::ThreadPool::io().run(std::move(update));
}

std::map<std::string, std::string>
Conversation::infos() const
{
    return pimpl_->repository_->infos();
}

void
Conversation::updatePreferences(const std::map<std::string, std::string>& map)
{
    const auto& filePath = pimpl_->preferencesPath_;
    auto prefs = map;
    auto itLast = prefs.find(LAST_MODIFIED);
    if (itLast != prefs.end()) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(filePath, ec)) {
            auto lastModified = fileutils::lastWriteTimeInSeconds(filePath);
            try {
                if (lastModified >= to_int<uint64_t>(itLast->second))
                    return;
            } catch (...) {
                return;
            }
        }
        prefs.erase(itLast);
    }

    std::ofstream file(filePath, std::ios::trunc | std::ios::binary);
    msgpack::pack(file, prefs);
    emitSignal<libjami::ConversationSignal::ConversationPreferencesUpdated>(pimpl_->accountId_, id(), std::move(prefs));
}

std::map<std::string, std::string>
Conversation::preferences(bool includeLastModified) const
{
    try {
        std::map<std::string, std::string> preferences;
        const auto& filePath = pimpl_->preferencesPath_;
        auto file = fileutils::loadFile(filePath);
        msgpack::object_handle oh = msgpack::unpack((const char*) file.data(), file.size());
        oh.get().convert(preferences);
        if (includeLastModified)
            preferences[LAST_MODIFIED] = std::to_string(fileutils::lastWriteTimeInSeconds(filePath));
        return preferences;
    } catch (const std::exception& e) {
    }
    return {};
}

std::vector<uint8_t>
Conversation::vCard() const
{
    try {
        return fileutils::loadFile(pimpl_->repoPath_ / "profile.vcf");
    } catch (...) {
    }
    return {};
}

std::shared_ptr<TransferManager>
Conversation::dataTransfer() const
{
    return pimpl_->transferManager_;
}

bool
Conversation::onFileChannelRequest(const std::string& member,
                                   const std::string& fileId,
                                   std::filesystem::path& path,
                                   std::string& sha3sum) const
{
    if (!isMember(member))
        return false;

    if (!isValidFileId(fileId)) {
        JAMI_WARNING("[Account {:s}] {} requested file with invalid id {}", pimpl_->accountId_, member, fileId);
        return false;
    }
    auto sep = fileId.find('_');
    auto interactionId = fileId.substr(0, sep);
    auto commit = getCommit(interactionId);
    if (commit == std::nullopt || commit->commitMsg.tid.empty() || commit->commitMsg.sha3sum.empty()
        || commit->commitMsg.type != CommitType::DATA_TRANSFER) {
        JAMI_WARNING("[Account {:s}] {} requested invalid file transfer commit {}",
                     pimpl_->accountId_,
                     member,
                     interactionId);
        return false;
    }
    // The commit is the only source of truth for the file name
    if (fileId != getFileId(interactionId, commit->commitMsg.tid, commit->commitMsg.displayName)) {
        JAMI_WARNING("[Account {:s}] {} requested file {} not matching commit {}",
                     pimpl_->accountId_,
                     member,
                     fileId,
                     interactionId);
        return false;
    }

    path = dataTransfer()->path(fileId);
    sha3sum = commit->commitMsg.sha3sum;

    return true;
}

bool
Conversation::downloadFile(const std::string& interactionId,
                           const std::string& fileId,
                           const std::string& path,
                           const std::string&,
                           const std::string& deviceId)
{
    auto commit = getCommit(interactionId);
    if (commit == std::nullopt || commit->commitMsg.type != CommitType::DATA_TRANSFER) {
        JAMI_ERROR("Commit doesn't exists or is not a file transfer {} (Conversation: {}) ", interactionId, id());
        return false;
    }
    auto tid = commit->commitMsg.tid;
    auto sha3sum = commit->commitMsg.sha3sum;
    auto totalSize = commit->commitMsg.totalSize;
    auto fileAuthorDevice = DeviceId(commit->author.email); // The device that shared the file

    if (tid.empty() || sha3sum.empty() || totalSize < 0) {
        JAMI_ERROR("Invalid file transfer commit (missing tid, size or sha3)");
        return false;
    }
    if (!isValidFileId(fileId) || fileId != getFileId(interactionId, tid, commit->commitMsg.displayName)) {
        JAMI_ERROR("File id {} does not match file transfer commit {}", fileId, interactionId);
        return false;
    }
    if (!path.empty() && std::filesystem::path(path).is_relative()) {
        JAMI_ERROR("Refusing relative file transfer destination {}", path);
        return false;
    }

    // Be sure to not lock conversation
    dht::ThreadPool::io().run([w = weak(), deviceId, fileId, interactionId, sha3sum, path, totalSize, fileAuthorDevice] {
        auto shared = w.lock();
        if (!shared)
            return;
        auto transferManager = shared->dataTransfer();
        const auto emitTransferEvent = [accountId = shared->pimpl_->accountId_,
                                        conversationId = shared->id(),
                                        interactionId,
                                        fileId](libjami::DataTransferEventCode code) {
            emitSignal<libjami::DataTransferSignal::DataTransferEvent>(accountId,
                                                                       conversationId,
                                                                       interactionId,
                                                                       fileId,
                                                                       uint32_t(code));
        };
        switch (transferManager->waitForTransfer(fileId, interactionId, sha3sum, path, totalSize)) {
        case TransferManager::WaitResult::complete:
            JAMI_LOG("Ignoring request to download available file: {}", fileId);
            emitTransferEvent(libjami::DataTransferEventCode::finished);
            return;
        case TransferManager::WaitResult::conflict:
            emitTransferEvent(libjami::DataTransferEventCode::invalid_pathname);
            return;
        case TransferManager::WaitResult::waiting:
            break;
        }
        auto acc = shared->pimpl_->account_.lock();
        if (!acc)
            return;
        // Resume from the partial file left by a previous attempt, if any
        auto destination = path.empty() ? transferManager->path(fileId) : std::filesystem::path(path);
        std::error_code ec;
        auto start = std::filesystem::file_size(transferManager->temporaryPath(fileId, destination), ec);
        if (ec || start == static_cast<decltype(start)>(-1))
            start = 0;
        size_t end = 0;
        acc->askForFileChannel(shared->id(), deviceId, interactionId, fileId, fileAuthorDevice, start, end);
    });
    return true;
}

void
Conversation::hasFetched(const std::string& deviceId, const std::string& commitId)
{
    dht::ThreadPool::io().run([w = weak(), deviceId, commitId]() {
        auto sthis = w.lock();
        if (!sthis)
            return;
        // Update fetched for Uri
        auto uri = sthis->uriFromDevice(deviceId);
        if (uri.empty() || uri == sthis->pimpl_->userId_)
            return;
        // When a user fetches a commit, the message is sent for this person
        sthis->pimpl_->updateStatus(uri,
                                    libjami::Account::MessageStates::SENT,
                                    commitId,
                                    std::to_string(std::time(nullptr)),
                                    true);
    });
}

void
Conversation::Impl::updateStatus(const std::string& uri,
                                 libjami::Account::MessageStates st,
                                 const std::string& commitId,
                                 const std::string& ts,
                                 bool emit)
{
    // This method can be called if peer send us a status or if another device sync. Emit will be true if a peer
    // send us a status and will emit to other connected devices.
    LogOptions options;
    std::map<std::string, std::map<std::string, std::string>> newStatus;
    {
        // Update internal structures.
        std::lock_guard lk(messageStatusMtx_);
        auto& status = messagesStatus_[uri];
        auto& oldStatus = status[st == libjami::Account::MessageStates::SENT ? "fetched" : "read"];
        if (oldStatus == commitId)
            return; // Nothing to do
        options.to = oldStatus;
        options.from = commitId;
        oldStatus = commitId;
        status[st == libjami::Account::MessageStates::SENT ? "fetched_ts" : "read_ts"] = ts;
        saveStatus();
        if (emit)
            newStatus[uri].insert(status.begin(), status.end());
    }
    if (emit && messageStatusCb_) {
        messageStatusCb_(newStatus);
    }
    // Update messages status for all commit between the old and new one
    options.logIfNotFound = false;
    options.fastLog = true;
    History optHistory;
    std::unique_lock lk(optHistory.mutex); // Avoid to announce messages while updating status.
    auto res = loadMessages(options, &optHistory);
    std::unique_lock mlk(messageStatusMtx_);
    std::vector<std::pair<std::string, int32_t>> statusToUpdate;
    if (res.size() == 0) {
        // In this case, commit is not received yet, so we cache it
        futureStatus[commitId][uri] = static_cast<int32_t>(st);
    }
    for (const auto& [cid, _] : optHistory.quickAccess) {
        auto message = loadedHistory_.quickAccess.find(cid);
        if (message != loadedHistory_.quickAccess.end()) {
            // Update message and emit to client,
            if (static_cast<int32_t>(st) > message->second->status[uri]) {
                message->second->status[uri] = static_cast<int32_t>(st);
                statusToUpdate.emplace_back(cid, static_cast<int32_t>(st));
            }
        } else {
            // In this case, commit is not loaded by client, so we cache it
            // No need to emit to client, they will get a correct status on load.
            futureStatus[cid][uri] = static_cast<int32_t>(st);
        }
    }
    mlk.unlock();
    lk.unlock();
    for (const auto& [cid, status] : statusToUpdate)
        emitSignal<libjami::ConfigurationSignal::AccountMessageStatusChanged>(accountId_,
                                                                              repository_->id(),
                                                                              uri,
                                                                              cid,
                                                                              static_cast<int>(status));
}

bool
Conversation::setMessageDisplayed(const std::string& uri, const std::string& interactionId)
{
    std::lock_guard lk(pimpl_->messageStatusMtx_);
    if (pimpl_->messagesStatus_[uri]["read"] == interactionId)
        return false; // Nothing to do
    dht::ThreadPool::io().run([w = weak(), uri, interactionId]() {
        auto sthis = w.lock();
        if (!sthis)
            return;
        sthis->pimpl_->updateStatus(uri,
                                    libjami::Account::MessageStates::DISPLAYED,
                                    interactionId,
                                    std::to_string(std::time(nullptr)),
                                    true);
    });
    return true;
}

std::map<std::string, std::map<std::string, std::string>>
Conversation::messageStatus() const
{
    std::lock_guard lk(pimpl_->messageStatusMtx_);
    return pimpl_->messagesStatus_;
}

void
Conversation::updateMessageStatus(const std::map<std::string, std::map<std::string, std::string>>& messageStatus)
{
    std::unique_lock lk(pimpl_->messageStatusMtx_);
    std::vector<std::tuple<libjami::Account::MessageStates, std::string, std::string, std::string>> stVec;
    for (const auto& [uri, status] : messageStatus) {
        auto& oldMs = pimpl_->messagesStatus_[uri];
        if (status.find("fetched_ts") != status.end() && status.at("fetched") != oldMs["fetched"]) {
            if (oldMs["fetched_ts"].empty() || std::stol(oldMs["fetched_ts"]) <= std::stol(status.at("fetched_ts"))) {
                stVec.emplace_back(libjami::Account::MessageStates::SENT,
                                   uri,
                                   status.at("fetched"),
                                   status.at("fetched_ts"));
            }
        }
        if (status.find("read_ts") != status.end() && status.at("read") != oldMs["read"]) {
            if (oldMs["read_ts"].empty() || std::stol(oldMs["read_ts"]) <= std::stol(status.at("read_ts"))) {
                stVec.emplace_back(libjami::Account::MessageStates::DISPLAYED,
                                   uri,
                                   status.at("read"),
                                   status.at("read_ts"));
            }
        }
    }
    lk.unlock();

    for (const auto& [status, uri, commitId, ts] : stVec) {
        pimpl_->updateStatus(uri, status, commitId, ts);
    }
}

void
Conversation::onMessageStatusChanged(
    const std::function<void(const std::map<std::string, std::map<std::string, std::string>>&)>& cb)
{
    std::unique_lock lk(pimpl_->messageStatusMtx_);
    pimpl_->messageStatusCb_ = cb;
}

#ifdef LIBJAMI_TEST
void
Conversation::onBootstrapStatus(const std::function<void(std::string, BootstrapStatus)>& cb)
{
    std::lock_guard lock(pimpl_->bootstrapMtx_);
    pimpl_->bootstrapCbTest_ = cb;
}

std::vector<libjami::SwarmMessage>
Conversation::loadMessagesSync(const LogOptions& options)
{
    std::lock_guard lk(pimpl_->loadedHistory_.mutex);
    auto result = pimpl_->loadMessages(options);
    return result;
}

void
Conversation::announce(const std::vector<std::map<std::string, std::string>>& commits, bool commitFromSelf)
{
    pimpl_->announce(commits, commitFromSelf);
}

void
Conversation::announce(const std::string& commitId, bool commitFromSelf)
{
    pimpl_->announce(commitId, commitFromSelf);
}
#endif

void
Conversation::bootstrap(std::function<void()> onBootstrapped, const std::vector<DeviceId>& knownDevices)
{
    std::lock_guard lock(pimpl_->bootstrapMtx_);
    if (!pimpl_ || !pimpl_->repository_ || !pimpl_->swarmManager_)
        return;
    // Bootstrap the DRT from currently known devices. Since the per-device
    // presence monitoring (monitorConnection/startTracking below), callers do
    // not pass any device list here: candidates are injected as members get
    // online, through addKnownDevices() with devices reported by the
    // PresenceManager (i.e. announced on the DHT), and rotated on connection
    // failure. The knownDevices parameter remains for callers/tests that
    // already hold a list of live devices.
    // If a connection succeeds, onConnectionChanged will be called with ok=true
    pimpl_->bootstrapCb_ = std::move(onBootstrapped);
    std::vector<DeviceId> devices = knownDevices;

    if (!devices.empty()) {
        JAMI_DEBUG("{} Bootstrap with {} device(s)", pimpl_->toString(), devices.size());
        pimpl_->swarmManager_->setKnownNodes(devices);
    }

    pimpl_->monitorConnection(weak_from_this());

    // If is shutdown, the conversation was re-added, causing no new nodes to be connected, but just a classic
    // connectivity change
    if (pimpl_->swarmManager_->isShutdown()) {
        pimpl_->swarmManager_->restart();
        pimpl_->swarmManager_->maintainBuckets();
    } else if (!pimpl_->swarmManager_->isConnected()) {
        // A swarm manager that is up but holds no connected node will never get
        // one on its own: setKnownNodes() only acts on ids it has never seen
        // before, so members it already knows are simply skipped.
        //
        // A mobile client reaches that state every time it leaves and returns
        // to the foreground: setAccountActive() leaves established connections
        // alone by default, so the swarm manager is not shut down, yet the
        // links die with the network. Bootstrapping then finds nothing to do,
        // and the conversation stays silent until the process is restarted.
        pimpl_->swarmManager_->maintainBuckets();
    }
}

void
Conversation::addKnownDevices(const std::vector<DeviceId>& devices, const std::string& memberUri)
{
    if (devices.empty())
        return;
    if (!memberUri.empty()) {
        // JAMI_WARNING("{} Adding {} known devices for member {}", pimpl_->toString(), devices.size(), memberUri);
        std::lock_guard lk(pimpl_->trackedMembersMtx_);
        auto it = pimpl_->trackedMembers_.find(memberUri);
        if (it != pimpl_->trackedMembers_.end()) {
            it->second.presenceReported = true;
            it->second.devices.insert(devices.begin(), devices.end());
            // Presence only reports a device once it was absent, so a failure
            // recorded before this announce says nothing about the device now.
            for (const auto& device : devices)
                it->second.failedDevices.erase(device);
        }
    } else {
        JAMI_ERROR("{} Adding {} known devices without member URI", pimpl_->toString(), devices.size());
    }
    pimpl_->swarmManager_->setKnownNodes(devices);
}

void
Conversation::connectNode(const DeviceId& deviceId)
{
    pimpl_->swarmManager_->connectNode(deviceId);
}

std::vector<std::string>
Conversation::commitsEndedCalls()
{
    pimpl_->loadActiveCalls();
    pimpl_->loadHostedCalls();
    auto commits = pimpl_->commitsEndedCalls();
    if (!commits.empty()) {
        // Announce to client
        dht::ThreadPool::io().run([w = weak(), commits] {
            if (auto sthis = w.lock())
                sthis->pimpl_->announce(commits, true);
        });
    }
    return commits;
}

void
Conversation::onMembersChanged(OnMembersChanged&& cb)
{
    pimpl_->onMembersChanged_ = std::move(cb);
}

void
Conversation::onNeedSocket(NeedSocketCb needSocket)
{
    pimpl_->swarmManager_->needSocketCb_ = [needSocket = std::move(needSocket),
                                            w = weak()](const std::string& deviceId, ChannelCb&& cb, bool noNewSocket) {
        if (auto sthis = w.lock()) {
            auto wrappedCb = [cb = std::move(cb), w, deviceId](const std::shared_ptr<dhtnet::ChannelSocket>& socket) {
                if (auto sthis = w.lock()) {
                    if (!socket) {
                        if (auto acc = sthis->pimpl_->account_.lock()) {
                            auto cert = acc->certStore().getCertificate(deviceId);
                            if (cert && cert->issuer) {
                                sthis->pimpl_->onConnectionFailed(DeviceId(deviceId), cert->issuer->getId().toString());
                            } else {
                                JAMI_WARNING("{} Unable to get member URI from device ID {}",
                                             sthis->pimpl_->toString(),
                                             deviceId);
                            }
                        } else {
                            return false;
                        }
                    }
                }
                return cb(socket);
            };
            needSocket(sthis->id(), deviceId, std::move(wrappedCb), "application/im-gitmessage-id", noNewSocket);
        }
    };
}

void
Conversation::addSwarmChannel(std::shared_ptr<dhtnet::ChannelSocket> channel)
{
    auto deviceId = channel->deviceId();
    // Transmit avatar if necessary
    // We do this here, because at this point we know both sides are connected and in
    // the same conversation
    // addSwarmChannel is a bit more complex, but it should be the best moment to do this.
    auto cert = channel->peerCertificate();
    if (!cert || !cert->issuer)
        return;
    auto member = cert->issuer->getId().toString();
    // The TLS handshake authenticated this certificate: pin it so that any mobile
    // lease this device gossips can be verified without a lookup.
    if (auto account = pimpl_->account_.lock())
        account->certStore().pinCertificate(cert);
    pimpl_->swarmManager_->addChannel(std::move(channel));
    dht::ThreadPool::io().run([member, deviceId, a = pimpl_->account_, w = weak_from_this()] {
        auto sthis = w.lock();
        if (auto account = a.lock()) {
            account->sendProfile(sthis->id(), member, deviceId.toString());
        }
    });
}

uint32_t
Conversation::countInteractions(const std::string& toId, const std::string& fromId, const std::string& authorUri) const
{
    LogOptions options;
    options.to = toId;
    options.from = fromId;
    options.authorUri = authorUri;
    options.logIfNotFound = false;
    options.fastLog = true;
    History history;
    std::lock_guard lk(history.mutex);
    auto res = pimpl_->loadMessages(options, &history);
    return res.size();
}

void
Conversation::search(uint32_t req, const Filter& filter, const std::shared_ptr<std::atomic_int>& flag) const
{
    // Because logging a conversation can take quite some time,
    // do it asynchronously
    dht::ThreadPool::io().run([w = weak(), req, filter, flag] {
        if (auto sthis = w.lock()) {
            History history;
            std::vector<std::map<std::string, std::string>> commits {};
            // std::regex_constants::ECMAScript is the default flag.
            auto re = std::regex(filter.regexSearch,
                                 filter.caseSensitive ? std::regex_constants::ECMAScript : std::regex_constants::icase);
            sthis->pimpl_->repository_->log(
                [&](const std::string& /*id*/, const GitAuthor& author, const GitCommit& commit) {
                    if (!filter.author.empty() && filter.author != sthis->uriFromDevice(author.email)) {
                        // Filter author
                        return CallbackResult::Skip;
                    }
                    auto commitTime = git_commit_time(commit.get());
                    if (filter.before && filter.before < commitTime) {
                        // Only get commits before this date
                        return CallbackResult::Skip;
                    }
                    if (filter.after && filter.after > commitTime) {
                        // Only get commits before this date
                        if (git_commit_parentcount(commit.get()) <= 1)
                            return CallbackResult::Break;
                        else
                            return CallbackResult::Skip; // Because we are sorting it with
                                                         // GIT_SORT_TOPOLOGICAL | GIT_SORT_TIME
                    }

                    return CallbackResult::Ok; // Continue
                },
                [&](ConversationCommit&& cc) {
                    if (auto optMessage = sthis->pimpl_->repository_->convCommitToMap(cc))
                        sthis->pimpl_->addToHistory(history, {optMessage.value()}, false, false);
                },
                [&](const std::string& id, const GitAuthor&, ConversationCommit&) {
                    if (id == filter.lastId)
                        return true;
                    return false;
                },
                "",
                false);
            // Search on generated history
            for (auto& message : history.messageList) {
                auto contentType = message->type;
                auto isSearchable = contentType == CommitType::TEXT || contentType == CommitType::DATA_TRANSFER;
                if (filter.type.empty() && !isSearchable) {
                    // Not searchable, at least for now
                    continue;
                } else if (contentType == filter.type || filter.type.empty()) {
                    if (isSearchable) {
                        // If it's a text match the body, else the display name
                        auto body = contentType == CommitType::TEXT ? message->body.at(CommitKey::BODY)
                                                                    : message->body.at(CommitKey::DISPLAY_NAME);
                        std::smatch body_match;
                        if (std::regex_search(body, body_match, re)) {
                            auto commit = message->body;
                            commit["id"] = message->id;
                            commit[CommitKey::TYPE] = message->type;
                            commits.emplace_back(commit);
                        }
                    } else {
                        // Matching type, just add it to the results
                        commits.emplace_back(message->body);
                    }

                    if (filter.maxResult != 0 && commits.size() == filter.maxResult)
                        break;
                }
            }

            if (commits.size() > 0)
                emitSignal<libjami::ConversationSignal::MessagesFound>(req,
                                                                       sthis->pimpl_->accountId_,
                                                                       sthis->id(),
                                                                       std::move(commits));
            // If we're the latest thread, inform client that the search is finished
            if ((*flag)-- == 1 /* decrement return the old value */) {
                emitSignal<libjami::ConversationSignal::MessagesFound>(
                    req, sthis->pimpl_->accountId_, std::string {}, std::vector<std::map<std::string, std::string>> {});
            }
        }
    });
}

void
Conversation::hostConference(CommitMessage&& message, OnDoneCb&& cb)
{
    if (message.confId.empty()) {
        JAMI_ERROR("{}Malformed commit: no confId", pimpl_->toString());
        return;
    }

    auto now = std::chrono::system_clock::now();
    auto nowSecs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    {
        std::lock_guard lk(pimpl_->activeCallsMtx_);
        pimpl_->hostedCalls_[message.confId] = nowSecs;
        pimpl_->saveHostedCalls();
    }

    createCommit(std::move(message), {}, std::move(cb));
}

bool
Conversation::isHosting(const std::string& confId) const
{
    auto info = infos();
    if (info["rdvDevice"] == pimpl_->deviceId_ && info["rdvHost"] == pimpl_->userId_)
        return true; // We are the current device Host
    std::lock_guard lk(pimpl_->activeCallsMtx_);
    return pimpl_->hostedCalls_.find(confId) != pimpl_->hostedCalls_.end();
}

void
Conversation::removeActiveConference(CommitMessage&& message, OnDoneCb&& cb)
{
    if (message.confId.empty()) {
        JAMI_ERROR("{}Malformed commit: no confId", pimpl_->toString());
        return;
    }

    auto erased = false;
    {
        std::lock_guard lk(pimpl_->activeCallsMtx_);
        erased = pimpl_->hostedCalls_.erase(message.confId);
    }
    if (erased) {
        pimpl_->saveHostedCalls();
        createCommit(std::move(message), {}, std::move(cb));
    } else
        cb(false, "");
}

std::vector<std::map<std::string, std::string>>
Conversation::currentCalls() const
{
    std::lock_guard lk(pimpl_->activeCallsMtx_);
    return pimpl_->activeCalls_;
}
} // namespace jami

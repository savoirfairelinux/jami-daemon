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

#include "conversationrepository.h"

#include "account_const.h"
#include "base64.h"
#include "jamiaccount.h"
#include "fileutils.h"
#include "gittransport.h"
#include "string_utils.h"
#include "client/jami_signal.h"
#include "vcard.h"
#include "json_utils.h"
#include "fileutils.h"
#include "logger.h"
#include "jami/conversation_interface.h"

#include <opendht/crypto.h>

#include <git2/blob.h>
#include <git2/buffer.h>
#include <git2/commit.h>
#include <git2/deprecated.h>
#include <git2/refs.h>
#include <git2/object.h>
#include <git2/indexer.h>
#include <git2/remote.h>
#include <git2/merge.h>
#include <git2/diff.h>
#include <git2/sys/odb_backend.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iterator>
#include <ctime>
#include <fstream>
#include <future>
#include <json/json.h>
#include <regex>
#include <set>
#include <exception>
#include <optional>
#include <memory>
#include <cstdint>
#include <utility>

using namespace std::string_view_literals;
constexpr auto DIFF_REGEX = " +\\| +[0-9]+.*"sv;
constexpr size_t MAX_FETCH_SIZE {256 * 1024 * 1024}; // 256Mb
// Packs a conversation may hold before the smallest are merged, like git's gc.autoPackLimit
constexpr std::size_t MAX_PACKS {50};
// Packs merged together at most. Looking an object up goes through all the
// packs being merged, so this bounds the cost of a merge, even in a
// repository that holds thousands of them.
constexpr std::size_t REPACK_BATCH {64};

namespace jami {

#ifdef LIBJAMI_TEST
bool ConversationRepository::DISABLE_RESET = false;
bool ConversationRepository::FETCH_FROM_LOCAL_REPOS = false;
#endif

static const std::regex regex_display_name("<|>");

inline std::string_view
as_view(const git_blob* blob)
{
    return std::string_view(static_cast<const char*>(git_blob_rawcontent(blob)), git_blob_rawsize(blob));
}
/**
 * Check that a certificate stored under devices/<deviceId>.crt is the certificate of
 * that device: the file name must be the id of the embedded public key.
 */
inline bool
isCertificateOfDevice(const dht::crypto::Certificate& cert, std::string_view deviceId)
{
    return cert.getLongId().to_view() == deviceId;
}

/**
 * Check that deviceCert was issued by the holder of memberCert's key, i.e. that its
 * signature verifies with memberCert's public key, and that memberCert is the
 * certificate of memberUri.
 * @note Issuer chains embedded in the certificates are ignored (they are not
 * authenticated) and validity periods are checked against the commit time by the caller.
 */
bool
isDeviceOfMember(const dht::crypto::Certificate& deviceCert,
                 const dht::crypto::Certificate& memberCert,
                 std::string_view memberUri)
{
    if (not deviceCert.cert or not memberCert.cert)
        return false;
    if (memberCert.getId().toString() != memberUri)
        return false;
    unsigned result = 0;
    auto err = gnutls_x509_crt_verify(deviceCert.cert, &memberCert.cert, 1, GNUTLS_VERIFY_DISABLE_TIME_CHECKS, &result);
    return err == GNUTLS_E_SUCCESS and not(result & GNUTLS_CERT_INVALID);
}

inline std::string_view
as_view(const GitObject& blob)
{
    return as_view(reinterpret_cast<git_blob*>(blob.get()));
}

class ConversationRepository::Impl
{
public:
    Impl(const std::shared_ptr<JamiAccount>& account, const std::string& id)
        : account_(account)
        , id_(id)
        , accountId_(account->getAccountID())
        , userId_(account->getUsername())
        , deviceId_(account->currentDeviceId())
    {
        if (!isValidConversationId(id_))
            throw std::logic_error(fmt::format("Invalid conversation id: {}", id_));
        conversationDataPath_ = fileutils::get_data_dir() / accountId_ / "conversation_data" / id_;
        membersCache_ = conversationDataPath_ / "members";
        checkLocks();
        loadMembers();
        if (members_.empty()) {
            initMembers();
        }
    }

    void checkLocks()
    {
        auto repo = repository();
        if (!repo)
            throw std::logic_error("Invalid git repository");

        std::filesystem::path repoPath = git_repository_path(repo.get());
        std::error_code ec;

        auto indexPath = std::filesystem::path(repoPath / "index.lock");
        if (std::filesystem::exists(indexPath, ec)) {
            JAMI_WARNING("[Account {}] [Conversation {}] Conversation is locked, removing lock {}",
                         accountId_,
                         id_,
                         indexPath);
            std::filesystem::remove(indexPath, ec);
            if (ec)
                JAMI_ERROR("[Account {}] [Conversation {}] Unable to remove lock {}: {}",
                           accountId_,
                           id_,
                           indexPath,
                           ec.message());
        }

        auto refPath = std::filesystem::path(repoPath / "refs" / "heads" / "main.lock");
        if (std::filesystem::exists(refPath)) {
            JAMI_WARNING("[Account {}] [Conversation {}] Conversation is locked, removing lock {}",
                         accountId_,
                         id_,
                         refPath);
            std::filesystem::remove(refPath, ec);
            if (ec)
                JAMI_ERROR("[Account {}] [Conversation {}] Unable to remove lock {}: {}",
                           accountId_,
                           id_,
                           refPath,
                           ec.message());
        }

        auto remotePath = std::filesystem::path(repoPath / "refs" / "remotes");
        for (const auto& fileIt : std::filesystem::directory_iterator(remotePath, ec)) {
            auto refPath = fileIt.path() / "main.lock";
            if (std::filesystem::exists(refPath, ec)) {
                JAMI_WARNING("[Account {}] [Conversation {}] Conversation is locked for remote {}, removing lock",
                             accountId_,
                             id_,
                             fileIt.path().filename());
                std::filesystem::remove(refPath, ec);
                if (ec)
                    JAMI_ERROR("[Account {}] [Conversation {}] Unable to remove lock {}: {}",
                               accountId_,
                               id_,
                               refPath,
                               ec.message());
            }
        }

        auto err = git_repository_state_cleanup(repo.get());
        if (err < 0) {
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to clean up the repository: {}",
                       accountId_,
                       id_,
                       git_error_last()->message);
        }
    }

    void loadMembers()
    {
        try {
            // read file
            auto file = fileutils::loadFile(membersCache_);
            // load values
            msgpack::object_handle oh = msgpack::unpack((const char*) file.data(), file.size());
            std::lock_guard lk {membersMtx_};
            oh.get().convert(members_);
        } catch (const std::exception& e) {
        }
    }
    // Note: membersMtx_ needs to be locked when calling saveMembers
    void saveMembers()
    {
        std::ofstream file(membersCache_, std::ios::trunc | std::ios::binary);
        msgpack::pack(file, members_);

        if (onMembersChanged_) {
            std::set<std::string> memberUris;
            for (const auto& member : members_) {
                memberUris.emplace(member.uri);
            }
            onMembersChanged_(memberUris);
        }
    }

    OnMembersChanged onMembersChanged_ {};

    // NOTE! We use temporary GitRepository to avoid keeping the file opened
    // TODO: check why git_remote_fetch() leaves pack-data opened
    GitRepository repository() const
    {
        auto path = fmt::format("{}/{}/conversations/{}", fileutils::get_data_dir().string(), accountId_, id_);
        git_repository* repo = nullptr;
        auto err = git_repository_open(&repo, path.c_str());
        if (err < 0) {
            JAMI_ERROR("Unable to open Git repository: {} ({})", path, git_error_last()->message);
            return nullptr;
        }
        return GitRepository(std::move(repo));
    }

    std::string getDisplayName() const
    {
        auto shared = account_.lock();
        if (!shared)
            return {};
        auto name = shared->getDisplayName();
        if (name.empty())
            name = deviceId_;
        return std::regex_replace(name, regex_display_name, "");
    }

    GitSignature signature();
    bool mergeFastforward(const git_oid* target_oid, int is_unborn);
    std::string createMergeCommit(git_index* index, const std::string& wanted_ref);

    bool validCommits(const std::vector<ConversationCommit>& commits) const;
    bool checkValidUserDiff(const std::string& userDevice,
                            const std::string& commitId,
                            const std::string& parentId) const;
    bool checkValidCheckpoint(const std::string& userDevice,
                              const std::string& commitId,
                              const std::string& parentId) const;
    bool checkVote(const std::string& userDevice,
                   const std::string& commitId,
                   const std::string& parentId,
                   const CommitMessage& message) const;
    bool isValidUserAtCommit(const std::string& userDevice,
                             const std::string& commitId,
                             const git_buf& sig,
                             const git_buf& sig_data) const;
    bool checkInitialCommit(const std::string& userDevice,
                            const std::string& commitId,
                            const CommitMessage& commitMsg) const;
    bool checkValidAdd(const std::string& userDevice,
                       const std::string& uriMember,
                       const std::string& commitid,
                       const std::string& parentId) const;
    bool checkValidJoins(const std::string& userDevice,
                         const std::string& uriMember,
                         const std::string& commitid,
                         const std::string& parentId) const;
    bool checkValidRemove(const std::string& userDevice,
                          const std::string& uriMember,
                          const std::string& commitid,
                          const std::string& parentId) const;
    bool checkValidVoteResolution(const std::string& userDevice,
                                  const std::string& uriMember,
                                  const std::string& commitId,
                                  const std::string& parentId,
                                  const std::string& voteType) const;
    // A member commit that promotes a member to admin or demotes an admin to member
    bool checkValidRoleChange(const std::string& userDevice,
                              const std::string& uriMember,
                              const std::string& commitId,
                              const std::string& parentId,
                              const std::string& action) const;
    // A policy commit that applies a new approval threshold
    bool checkValidApprovalChange(const std::string& userDevice,
                                  const std::string& commitId,
                                  const std::string& parentId,
                                  const std::string& token) const;
    bool checkValidProfileUpdate(const std::string& userDevice,
                                 const std::string& commitid,
                                 const std::string& parentId) const;
    bool checkValidMergeCommit(const std::string& mergeId, const std::vector<std::string>& parents) const;
    std::optional<std::set<std::string_view>> getDeltaPathsFromDiff(const GitDiff& diff) const;
    bool hasPermissionAtTree(const std::string& uri, const GitTree& tree, Permission permission) const;
    // Whether member `uri` may create a commit with `message` that changes `parentTree` into `tree`
    bool isAuthorizedCommit(const std::string& uri,
                            const GitTree& parentTree,
                            const GitTree& tree,
                            const CommitMessage& message) const;
    bool isAuthorizedRemoteCommit(const std::string& userDevice, const ConversationCommit& commit) const;

    bool add(const std::string& path);
    void addUserDevice();
    void resetHard();
    // Verify that the device in the repository is still valid
    bool validateDevice();
    std::string commit(const std::string& msg, bool verifyDevice = true);
    std::string commitMessage(const std::string& msg, bool verifyDevice = true);
    bool hasLocalPermission(Permission permission) const;
    ConversationMode mode() const;

    // NOTE! GitDiff needs to be deleted before repo
    GitDiff diff(git_repository* repo, const std::string& idNew, const std::string& idOld) const;
    std::string diffStats(const std::string& newId, const std::string& oldId) const;
    std::string diffStats(const GitDiff& diff) const;

    std::vector<ConversationCommit> behind(const std::string& from) const;
    void forEachCommit(PreConditionCb&& preCondition,
                       std::function<void(ConversationCommit&&)>&& emplaceCb,
                       PostConditionCb&& postCondition,
                       const std::string& from = "",
                       bool logIfNotFound = true) const;
    std::vector<ConversationCommit> log(const LogOptions& options) const;

    GitObject fileAtTree(const std::string& path, const GitTree& tree) const;
    GitObject memberCertificate(std::string_view memberUri, const GitTree& tree) const;
    // Read admin URIs from admins/<uri>.crt in the tree.
    std::set<std::string> adminUrisAtTree(const GitTree& tree) const;
    // Use the default for a missing token and return nullopt for an invalid one.
    std::optional<ApprovalThreshold> approvalThresholdAtTree(const GitTree& tree) const;
    // Count admins and read the threshold at the parent tree for validation,
    // or at HEAD for local resolution.
    bool isApproved(const std::set<std::string>& voters, const GitTree& tree) const;
    // NOTE! GitDiff needs to be deleted before repo
    GitTree treeAtCommit(git_repository* repo, const std::string& commitId) const;

    std::vector<std::string> getInitialMembers() const;

    bool resolveBan(const std::string_view type, const std::string& uri);
    bool resolveUnban(const std::string_view type, const std::string& uri);
    // Move the certificate, commit the member commit and update the members cache. On any failure,
    // restore HEAD's files, including the vote files the caller removed, and return an empty string.
    std::string resolveRoleChange(std::string_view action, const std::string& uri, const GitTree& head);
    // Add the local user's vote file and commit it. Return an empty string on any failure, or if
    // the vote is already stored at HEAD.
    std::string commitVote(const std::string& relativeVoteDirectory, const GitTree& head, const CommitMessage& message);
    std::string applyApprovalThreshold(const std::string& threshold, const GitRepository& repo, const GitTree& parent);

    std::weak_ptr<JamiAccount> account_;
    const std::string id_;
    const std::string accountId_;
    const std::string userId_;
    const std::string deviceId_;
    mutable std::optional<ConversationMode> mode_ {};

    // Members utils
    mutable std::mutex membersMtx_ {};
    std::vector<ConversationMember> members_ {};

    std::vector<ConversationMember> members() const
    {
        std::lock_guard lk(membersMtx_);
        return members_;
    }

    std::filesystem::path conversationDataPath_ {};
    std::filesystem::path membersCache_ {};

    std::map<std::string, std::vector<DeviceId>> devices(bool ignoreExpired = true) const
    {
        auto acc = account_.lock();
        auto repo = repository();
        if (!repo or !acc)
            return {};
        std::map<std::string, std::vector<DeviceId>> memberDevices;
        std::filesystem::path repoPath = git_repository_workdir(repo.get());
        std::error_code ec;
        for (const auto& fileIt : std::filesystem::directory_iterator(repoPath / "devices", ec)) {
            try {
                auto cert = std::make_shared<dht::crypto::Certificate>(fileutils::loadFile(fileIt.path()));
                if (!cert)
                    continue;
                if (ignoreExpired && cert->getExpiration() < std::chrono::system_clock::now())
                    continue;
                auto issuerUid = cert->getIssuerUID();
                if (issuerUid.empty())
                    continue;
                // Only trust the issuer UID once the device is proven to be certified by that member
                auto memberFile = repoPath / "members" / fmt::format("{}.crt", issuerUid);
                auto adminFile = repoPath / "admins" / fmt::format("{}.crt", issuerUid);
                auto parentCert = std::make_shared<dht::crypto::Certificate>(
                    fileutils::loadFile(std::filesystem::is_regular_file(memberFile, ec) ? memberFile : adminFile));
                if (!isDeviceOfMember(*cert, *parentCert, issuerUid)) {
                    JAMI_WARNING("[Account {}] [Conversation {}] Device {} is not certified by {}, ignoring",
                                 accountId_,
                                 id_,
                                 cert->getLongId(),
                                 issuerUid);
                    continue;
                }
                if (!acc->certStore().getCertificate(issuerUid)) {
                    if (ignoreExpired || parentCert->getExpiration() < std::chrono::system_clock::now())
                        acc->certStore().pinCertificate(parentCert,
                                                        true); // Pin certificate to local store if not already done
                }
                if (!acc->certStore().getCertificate(cert->getPublicKey().getLongId().toString())) {
                    cert->issuer = parentCert;
                    acc->certStore().pinCertificate(cert,
                                                    true); // Pin certificate to local store if not already done
                }
                memberDevices[issuerUid].emplace_back(cert->getPublicKey().getLongId());

            } catch (const std::exception&) {
            }
        }
        return memberDevices;
    }

    bool isDeviceCertificateFromMember(const dht::crypto::Certificate& certificate) const
    {
        auto repo = repository();
        if (!repo || !certificate.issuer)
            return false;

        const auto memberUri = certificate.issuer->getId().toString();
        const auto repoPath = std::filesystem::path(git_repository_workdir(repo.get()));
        auto memberPath = repoPath / MemberPath::MEMBERS / fmt::format("{}.crt", memberUri);
        if (!std::filesystem::is_regular_file(memberPath))
            memberPath = repoPath / MemberPath::ADMINS / fmt::format("{}.crt", memberUri);
        if (!std::filesystem::is_regular_file(memberPath))
            return false;

        try {
            auto storedMemberCertificate = dht::crypto::Certificate(fileutils::loadFile(memberPath));
            return isDeviceOfMember(certificate, storedMemberCertificate, memberUri);
        } catch (const std::exception& e) {
            JAMI_WARNING("Unable to validate device certificate {} against member {}: {}",
                         certificate.getLongId(),
                         memberUri,
                         e.what());
            return false;
        }
    }

    bool hasCommit(const std::string& commitId) const
    {
        auto repo = repository();
        if (!repo)
            return false;

        git_oid oid;
        if (git_oid_fromstr(&oid, commitId.c_str()) < 0)
            return false;
        git_commit* commitPtr = nullptr;
        if (git_commit_lookup(&commitPtr, repo.get(), &oid) < 0)
            return false;
        git_commit_free(commitPtr);
        return true;
    }

    ConversationCommit parseCommit(git_repository* repo, const git_commit* commit) const;

    std::optional<ConversationCommit> getCommit(const std::string& commitId) const
    {
        auto repo = repository();
        if (!repo)
            return std::nullopt;

        git_oid oid;
        if (git_oid_fromstr(&oid, commitId.c_str()) < 0)
            return std::nullopt;

        git_commit* commitPtr = nullptr;
        if (git_commit_lookup(&commitPtr, repo.get(), &oid) < 0)
            return std::nullopt;
        GitCommit commit {commitPtr};

        return parseCommit(repo.get(), commit.get());
    }

    bool resolveConflicts(git_index* index, const std::string& other_id);

    std::set<std::string> memberUris(std::string_view filter, const std::set<MemberRole>& filteredRoles) const
    {
        std::lock_guard lk(membersMtx_);
        std::set<std::string> ret;
        for (const auto& member : members_) {
            if ((filteredRoles.find(member.role) != filteredRoles.end())
                or (not filter.empty() and filter == member.uri))
                continue;
            ret.emplace(member.uri);
        }
        return ret;
    }

    void initMembers();

    std::optional<std::map<std::string, std::string>> convCommitToMap(const ConversationCommit& commit) const;

    /**
     * Retrieve the user related to a device using the account's certificate store.
     * @note deviceToUri_ is used to cache result and avoid always loading the certificate
     * @note Only verified bindings are returned: either the certificate store knows the
     * device certificate with its (verified) issuer, or the device certificate found in the
     * repository is signed by the member certificate it claims as issuer.
     */
    std::string uriFromDevice(const std::string& deviceId, const std::string& commitId = "") const
    {
        // Check if we have the device in cache.
        std::lock_guard lk(deviceToUriMtx_);
        auto it = deviceToUri_.find(deviceId);
        if (it != deviceToUri_.end())
            return it->second;

        auto acc = account_.lock();
        if (!acc)
            return {};

        std::string uri;
        auto cert = acc->certStore().getCertificate(deviceId);
        if (cert && cert->issuer && isCertificateOfDevice(*cert, deviceId)) {
            // Do not trust the pinned chain blindly, it may come from an unverified bundle.
            auto issuerId = cert->issuer->getId().toString();
            if (isDeviceOfMember(*cert, *cert->issuer, issuerId))
                uri = std::move(issuerId);
        }
        if (uri.empty()) {
            if (!commitId.empty()) {
                uri = uriFromDeviceAtCommit(deviceId, commitId);
            } else {
                // Not pinned, so load certificate from the repository's head
                auto repo = repository();
                if (!repo)
                    return {};
                git_oid head;
                if (git_reference_name_to_id(&head, repo.get(), "HEAD") < 0)
                    return {};
                uri = uriFromDeviceAtCommit(deviceId, git_oid_tostr_s(&head));
            }
        }
        if (uri.empty())
            return {};

        deviceToUri_.insert({deviceId, uri});
        return uri;
    }
    mutable std::mutex deviceToUriMtx_;
    mutable std::map<std::string, std::string> deviceToUri_;

    /**
     * Retrieve the user related to a device using certificate directly from the repository at a
     * specific commit. The device certificate must be signed by the member (or admin)
     * certificate present in the same tree, otherwise the device is not resolved.
     * @note Prefer uriFromDevice() if possible as it uses the cache.
     */
    std::string uriFromDeviceAtCommit(const std::string& deviceId, const std::string& commitId) const
    {
        auto repo = repository();
        if (!repo)
            return {};
        auto tree = treeAtCommit(repo.get(), commitId);
        if (!tree)
            return {};
        auto deviceFile = fmt::format("devices/{}.crt", deviceId);
        auto blob_device = fileAtTree(deviceFile, tree);
        if (!blob_device) {
            JAMI_ERROR("{} announced but not found", deviceId);
            return {};
        }
        try {
            auto deviceCert = dht::crypto::Certificate(as_view(blob_device));
            auto uri = verifiedUriFromDeviceCert(deviceCert, deviceId, tree);
            if (uri.empty())
                JAMI_ERROR("[Account {}] [Conversation {}] Device certificate {} is not issued by a member of the "
                           "conversation",
                           accountId_,
                           id_,
                           deviceId);
            return uri;
        } catch (const std::exception& e) {
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to load certificate for device {}: {}",
                       accountId_,
                       id_,
                       deviceId,
                       e.what());
            return {};
        }
    }

    /**
     * Resolve the member owning a device certificate found in a tree, verifying the
     * signature of the device certificate with the member certificate stored in the tree.
     * @return the member URI, or an empty string if the chain is unable to be verified
     */
    std::string verifiedUriFromDeviceCert(const dht::crypto::Certificate& deviceCert,
                                          std::string_view deviceId,
                                          const GitTree& tree) const
    {
        if (!isCertificateOfDevice(deviceCert, deviceId))
            return {};
        auto uri = deviceCert.getIssuerUID();
        if (uri.empty()) {
            if (deviceCert.issuer)
                uri = deviceCert.issuer->getId().toString();
            if (uri.empty())
                return {};
        }
        auto blob_member = memberCertificate(uri, tree);
        if (!blob_member)
            return {};
        try {
            auto memberCert = dht::crypto::Certificate(as_view(blob_member));
            if (!isDeviceOfMember(deviceCert, memberCert, uri))
                return {};
        } catch (const std::exception&) {
            return {};
        }
        return uri;
    }

    /**
     * Verify that a certificate modification is correct
     * @param certContent   Content of the new certificate
     * @param userUri       Account we want for this certificate
     * @param tree          Tree of the commit the certificate is taken from (used to
     *                      retrieve the member certificate signing a device certificate)
     * @param deviceId      If not empty, the certificate is the device certificate of this
     *                      device and MUST be signed by userUri's member certificate.
     *                      Otherwise, it's the member certificate of userUri.
     * @param oldCert       Previous certificate. getId() should return the same id as the new
     *                      certificate.
     */
    bool verifyCertificate(std::string_view certContent,
                           const std::string& userUri,
                           const GitTree& tree,
                           std::string_view deviceId,
                           std::string_view oldCert = ""sv) const
    {
        try {
            auto cert = dht::crypto::Certificate(certContent);
            if (not deviceId.empty()) {
                if (!isCertificateOfDevice(cert, deviceId)) {
                    JAMI_ERROR("Certificate stored for device {} belongs to another key", deviceId);
                    return false;
                }
                // The device certificate MUST be issued by the member it's attributed to.
                // Its issuer DN is not authenticated, so only the signature is trusted.
                auto blob_member = memberCertificate(userUri, tree);
                if (!blob_member) {
                    JAMI_ERROR("No member certificate found for {}", userUri);
                    return false;
                }
                auto memberCert = dht::crypto::Certificate(as_view(blob_member));
                if (!isDeviceOfMember(cert, memberCert, userUri)) {
                    JAMI_ERROR("Device certificate {} is not signed by {}", deviceId, userUri);
                    return false;
                }
            } else if (cert.getId().toString() != userUri) {
                JAMI_ERROR("Certificate with a bad ID {}", cert.getId().toString());
                return false;
            }
            if (!oldCert.empty()) {
                auto previousCert = dht::crypto::Certificate(oldCert);
                if (cert.getId() != previousCert.getId()) {
                    JAMI_ERROR("Certificate with a bad ID {}", cert.getId().toString());
                    return false;
                }
            }
            return true;
        } catch (const std::exception& e) {
            JAMI_ERROR("Unable to parse certificate for {}: {}", deviceId.empty() ? userUri : deviceId, e.what());
            return false;
        }
    }

    std::mutex opMtx_; // Mutex for operations
    std::mutex repackMtx_;
    // A fetch stored a pack since the last repack()
    std::atomic_bool packFetched_ {false};
};

/////////////////////////////////////////////////////////////////////////////////

/**
 * Creates an empty repository
 * @param path       Path of the new repository
 * @return The libgit2's managed repository
 */
GitRepository
create_empty_repository(const std::string& path)
{
    git_repository* repo = nullptr;
    git_repository_init_options opts;
    git_repository_init_options_init(&opts, GIT_REPOSITORY_INIT_OPTIONS_VERSION);
    opts.flags |= GIT_REPOSITORY_INIT_MKPATH;
    opts.initial_head = "main";
    if (git_repository_init_ext(&repo, path.c_str(), &opts) < 0) {
        JAMI_ERROR("Unable to create a git repository in {}", path);
    }
    return GitRepository(std::move(repo));
}

/**
 * Add all files to index
 * @param   repo
 * @return  if operation is successful
 */
bool
git_add_all(git_repository* repo)
{
    // git add -A
    git_index* index_ptr = nullptr;
    if (git_repository_index(&index_ptr, repo) < 0) {
        JAMI_ERROR("Unable to open repository index");
        return false;
    }
    GitIndex index {index_ptr};
    git_strarray array {nullptr, 0};
    git_index_add_all(index.get(), &array, 0, nullptr, nullptr);
    git_index_write(index.get());
    git_strarray_dispose(&array);
    return true;
}

/**
 * Adds initial files. This adds the certificate of the account in the /admins directory
 * the device's key in /devices and the CRLs in /CRLs.
 * @param   repo      The repository
 * @return  if files were added successfully
 */
bool
add_initial_files(GitRepository& repo,
                  const std::shared_ptr<JamiAccount>& account,
                  ConversationMode mode,
                  const std::string& otherMember = "")
{
    auto deviceId = account->currentDeviceId();
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto adminsPath = repoPath / MemberPath::ADMINS;
    auto devicesPath = repoPath / MemberPath::DEVICES;
    auto invitedPath = repoPath / MemberPath::INVITED;
    auto crlsPath = repoPath / "CRLs" / deviceId;

    if (!dhtnet::fileutils::recursive_mkdir(adminsPath, 0700)) {
        JAMI_ERROR("Error when creating {}. Abort create conversations", adminsPath);
        return false;
    }

    auto cert = account->identity().second;
    auto deviceCert = cert->toString(false);
    auto parentCert = cert->issuer;
    if (!parentCert) {
        JAMI_ERROR("Parent cert is null");
        return false;
    }

    // /admins
    auto adminPath = adminsPath / fmt::format("{}.crt", parentCert->getId().toString());
    std::ofstream file(adminPath, std::ios::trunc | std::ios::binary);
    if (!file.is_open()) {
        JAMI_ERROR("Unable to write data to {}", adminPath);
        return false;
    }
    file << parentCert->toString(true);
    file.close();

    if (!dhtnet::fileutils::recursive_mkdir(devicesPath, 0700)) {
        JAMI_ERROR("Error when creating {}. Abort create conversations", devicesPath);
        return false;
    }

    // /devices
    auto devicePath = devicesPath / fmt::format("{}.crt", deviceId);
    file = std::ofstream(devicePath, std::ios::trunc | std::ios::binary);
    if (!file.is_open()) {
        JAMI_ERROR("Unable to write data to {}", devicePath);
        return false;
    }
    file << deviceCert;
    file.close();

    if (!dhtnet::fileutils::recursive_mkdir(crlsPath, 0700)) {
        JAMI_ERROR("Error when creating {}. Abort create conversations", crlsPath);
        return false;
    }

    // /CRLs
    for (const auto& crl : account->identity().second->getRevocationLists()) {
        if (!crl)
            continue;
        auto crlPath = crlsPath / deviceId / (dht::toHex(crl->getNumber()) + ".crl");
        std::ofstream file(crlPath, std::ios::trunc | std::ios::binary);
        if (!file.is_open()) {
            JAMI_ERROR("Unable to write data to {}", crlPath);
            return false;
        }
        file << crl->toString();
        file.close();
    }

    // /invited for one to one
    if (mode == ConversationMode::ONE_TO_ONE) {
        if (!dhtnet::fileutils::recursive_mkdir(invitedPath, 0700)) {
            JAMI_ERROR("Error when creating {}.", invitedPath);
            return false;
        }
        auto invitedMemberPath = invitedPath / otherMember;
        if (std::filesystem::is_regular_file(invitedMemberPath)) {
            JAMI_WARNING("Member {} already present", otherMember);
            return false;
        }

        std::ofstream file(invitedMemberPath, std::ios::trunc | std::ios::binary);
        if (!file.is_open()) {
            JAMI_ERROR("Unable to write data to {}", invitedMemberPath);
            return false;
        }
    }

    if (!git_add_all(repo.get())) {
        return false;
    }

    JAMI_LOG("Initial files added in {}", repoPath);
    return true;
}

/**
 * Sign and create the initial commit
 * @param repo          The Git repository
 * @param account       The account who signs
 * @param message       The initial commit message
 * @return              The first commit hash or empty if failed
 */
std::string
initial_commit(GitRepository& repo, const std::shared_ptr<JamiAccount>& account, const CommitMessage& message)
{
    auto deviceId = std::string(account->currentDeviceId());
    auto name = account->getDisplayName();
    if (name.empty())
        name = deviceId;
    name = std::regex_replace(name, regex_display_name, "");

    git_signature* sig_ptr = nullptr;
    git_index* index_ptr = nullptr;
    git_oid tree_id, commit_id;
    git_tree* tree_ptr = nullptr;

    // Sign commit's buffer
    if (git_signature_new(&sig_ptr, name.c_str(), deviceId.c_str(), std::time(nullptr), 0) < 0) {
        if (git_signature_new(&sig_ptr, deviceId.c_str(), deviceId.c_str(), std::time(nullptr), 0) < 0) {
            JAMI_ERROR("Unable to create a commit signature.");
            return {};
        }
    }
    GitSignature sig {sig_ptr};

    if (git_repository_index(&index_ptr, repo.get()) < 0) {
        JAMI_ERROR("Unable to open the repository index");
        return {};
    }
    GitIndex index {index_ptr};

    if (git_index_write_tree(&tree_id, index.get()) < 0) {
        JAMI_ERROR("Unable to write initial tree from index");
        return {};
    }

    if (git_tree_lookup(&tree_ptr, repo.get(), &tree_id) < 0) {
        JAMI_ERROR("Unable to look up the initial tree");
        return {};
    }
    GitTree tree {tree_ptr};

    git_buf to_sign = {};
    if (git_commit_create_buffer(
            &to_sign, repo.get(), sig.get(), sig.get(), nullptr, message.toString().c_str(), tree.get(), 0, nullptr)
        < 0) {
        JAMI_ERROR("Unable to create initial buffer");
        return {};
    }

    std::string signed_str = base64::encode(account->identity().first->sign((const uint8_t*) to_sign.ptr, to_sign.size));

    // git commit -S
    if (git_commit_create_with_signature(&commit_id, repo.get(), to_sign.ptr, signed_str.c_str(), "signature") < 0) {
        git_buf_dispose(&to_sign);
        JAMI_ERROR("Unable to sign the initial commit");
        return {};
    }
    git_buf_dispose(&to_sign);

    // Move commit to main branch
    git_commit* commit = nullptr;
    if (git_commit_lookup(&commit, repo.get(), &commit_id) == 0) {
        git_reference* ref = nullptr;
        git_branch_create(&ref, repo.get(), "main", commit, true);
        git_commit_free(commit);
        git_reference_free(ref);
    }

    auto commit_str = git_oid_tostr_s(&commit_id);
    if (commit_str)
        return commit_str;
    return {};
}

//////////////////////////////////

GitSignature
ConversationRepository::Impl::signature()
{
    auto name = getDisplayName();
    if (name.empty()) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to create a commit signature: no name set", accountId_, id_);
        return nullptr;
    }

    git_signature* sig_ptr = nullptr;
    // Sign commit's buffer
    if (git_signature_new(&sig_ptr, name.c_str(), deviceId_.c_str(), std::time(nullptr), 0) < 0) {
        // Maybe the display name is invalid (like " ") - try without
        int err = git_signature_new(&sig_ptr, deviceId_.c_str(), deviceId_.c_str(), std::time(nullptr), 0);
        if (err < 0) {
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to create a commit signature: {}", accountId_, id_, err);
            return nullptr;
        }
    }
    return GitSignature(sig_ptr);
}

std::string
ConversationRepository::Impl::createMergeCommit(git_index* index, const std::string& wanted_ref)
{
    if (!validateDevice()) {
        JAMI_ERROR("[Account {}] [Conversation {}] Invalid device. Not migrated?", accountId_, id_);
        return {};
    }
    // The merge will occur between current HEAD and wanted_ref
    git_reference* head_ref_ptr = nullptr;
    auto repo = repository();
    if (!repo || git_repository_head(&head_ref_ptr, repo.get()) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to get HEAD reference", accountId_, id_);
        return {};
    }
    GitReference head_ref {head_ref_ptr};

    // Maybe that's a ref, so DWIM it
    git_reference* merge_ref_ptr = nullptr;
    git_reference_dwim(&merge_ref_ptr, repo.get(), wanted_ref.c_str());
    GitReference merge_ref {merge_ref_ptr};

    GitSignature sig {signature()};

    // Prepare a standard merge commit message
    const char* msg_target = nullptr;
    if (merge_ref) {
        git_branch_name(&msg_target, merge_ref.get());
    } else {
        msg_target = wanted_ref.c_str();
    }

    auto commitMsg = fmt::format("Merge {} '{}'", merge_ref ? "branch" : "commit", msg_target);

    // Set up our parent commits
    GitCommit parents[2];
    git_commit* parent = nullptr;
    if (git_reference_peel((git_object**) &parent, head_ref.get(), GIT_OBJ_COMMIT) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to peel HEAD reference", accountId_, id_);
        return {};
    }
    parents[0] = GitCommit(parent);
    git_oid commit_id;
    if (git_oid_fromstr(&commit_id, wanted_ref.c_str()) < 0) {
        return {};
    }
    git_annotated_commit* annotated_ptr = nullptr;
    if (git_annotated_commit_lookup(&annotated_ptr, repo.get(), &commit_id) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up commit {}", accountId_, id_, wanted_ref);
        return {};
    }
    GitAnnotatedCommit annotated {annotated_ptr};
    if (git_commit_lookup(&parent, repo.get(), git_annotated_commit_id(annotated.get())) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up commit {}", accountId_, id_, wanted_ref);
        return {};
    }
    parents[1] = GitCommit(parent);

    // Prepare our commit tree
    git_oid tree_oid;
    git_tree* tree_ptr = nullptr;
    if (git_index_write_tree_to(&tree_oid, index, repo.get()) < 0) {
        const git_error* err = giterr_last();
        if (err)
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to write index: {}", accountId_, id_, err->message);
        return {};
    }
    if (git_tree_lookup(&tree_ptr, repo.get(), &tree_oid) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up tree", accountId_, id_);
        return {};
    }
    GitTree tree {tree_ptr};

    // Commit
    git_buf to_sign = {};
    // The last argument of git_commit_create_buffer is of type
    // 'const git_commit **' in all versions of libgit2 except 1.8.0,
    // 1.8.1 and 1.8.3, in which it is of type 'git_commit *const *'.
#if LIBGIT2_VER_MAJOR == 1 && LIBGIT2_VER_MINOR == 8 \
    && (LIBGIT2_VER_REVISION == 0 || LIBGIT2_VER_REVISION == 1 || LIBGIT2_VER_REVISION == 3)
    git_commit* const parents_ptr[2] {parents[0].get(), parents[1].get()};
#else
    const git_commit* parents_ptr[2] {parents[0].get(), parents[1].get()};
#endif
    if (git_commit_create_buffer(
            &to_sign, repo.get(), sig.get(), sig.get(), nullptr, commitMsg.c_str(), tree.get(), 2, &parents_ptr[0])
        < 0) {
        const git_error* err = giterr_last();
        if (err)
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to create commit buffer: {}",
                       accountId_,
                       id_,
                       err->message);
        return {};
    }

    auto account = account_.lock();
    if (!account)
        return {};
    // git commit -S
    auto to_sign_vec = std::vector<uint8_t>(to_sign.ptr, to_sign.ptr + to_sign.size);
    auto signed_buf = account->identity().first->sign(to_sign_vec);
    std::string signed_str = base64::encode(signed_buf);
    git_oid commit_oid;
    if (git_commit_create_with_signature(&commit_oid, repo.get(), to_sign.ptr, signed_str.c_str(), "signature") < 0) {
        git_buf_dispose(&to_sign);
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to sign commit", accountId_, id_);
        return {};
    }
    git_buf_dispose(&to_sign);

    auto commit_str = git_oid_tostr_s(&commit_oid);
    if (commit_str) {
        JAMI_LOG("[Account {}] [Conversation {}] New merge commit added with id: {}", accountId_, id_, commit_str);
        // Move commit to main branch
        git_reference* ref_ptr = nullptr;
        if (git_reference_create(&ref_ptr, repo.get(), "refs/heads/main", &commit_oid, true, nullptr) < 0) {
            const git_error* err = giterr_last();
            if (err) {
                JAMI_ERROR("[Account {}] [Conversation {}] Unable to move commit to main: {}",
                           accountId_,
                           id_,
                           err->message);
                emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_, id_, ECOMMIT, err->message);
            }
            return {};
        }
        git_reference_free(ref_ptr);
    }

    // We're done merging. Clean up the repository state and index
    git_repository_state_cleanup(repo.get());

    git_object* target_ptr = nullptr;
    if (git_object_lookup(&target_ptr, repo.get(), &commit_oid, GIT_OBJ_COMMIT) != 0) {
        const git_error* err = giterr_last();
        if (err)
            JAMI_ERROR("[Account {}] [Conversation {}] failed to look up OID {}: {}",
                       accountId_,
                       id_,
                       git_oid_tostr_s(&commit_oid),
                       err->message);
        return {};
    }
    GitObject target {target_ptr};

    git_reset(repo.get(), target.get(), GIT_RESET_HARD, nullptr);

    return commit_str ? commit_str : "";
}

bool
ConversationRepository::Impl::mergeFastforward(const git_oid* target_oid, int is_unborn)
{
    // Initialize target
    git_reference* target_ref_ptr = nullptr;
    auto repo = repository();
    if (!repo) {
        JAMI_ERROR("[Account {}] [Conversation {}] No repository found", accountId_, id_);
        return false;
    }
    if (is_unborn) {
        git_reference* head_ref_ptr = nullptr;
        // HEAD reference is unborn, lookup manually so we don't try to resolve it
        if (git_reference_lookup(&head_ref_ptr, repo.get(), "HEAD") < 0) {
            JAMI_ERROR("[Account {}] [Conversation {}] failed to look up HEAD ref", accountId_, id_);
            return false;
        }
        GitReference head_ref {head_ref_ptr};

        // Grab the reference HEAD should be pointing to
        const auto* symbolic_ref = git_reference_symbolic_target(head_ref.get());

        // Create our main reference on the target OID
        if (git_reference_create(&target_ref_ptr, repo.get(), symbolic_ref, target_oid, 0, nullptr) < 0) {
            const git_error* err = giterr_last();
            if (err)
                JAMI_ERROR("[Account {}] [Conversation {}] failed to create main reference: {}",
                           accountId_,
                           id_,
                           err->message);
            return false;
        }

    } else if (git_repository_head(&target_ref_ptr, repo.get()) < 0) {
        // HEAD exists, just look up and resolve
        JAMI_ERROR("[Account {}] [Conversation {}] failed to get HEAD reference", accountId_, id_);
        return false;
    }
    GitReference target_ref {target_ref_ptr};

    // Look up the target object
    git_object* target_ptr = nullptr;
    if (git_object_lookup(&target_ptr, repo.get(), target_oid, GIT_OBJ_COMMIT) != 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] failed to look up OID {}",
                   accountId_,
                   id_,
                   git_oid_tostr_s(target_oid));
        return false;
    }
    GitObject target {target_ptr};

    // Checkout the result so the workdir is in the expected state
    git_checkout_options ff_checkout_options;
    git_checkout_init_options(&ff_checkout_options, GIT_CHECKOUT_OPTIONS_VERSION);
    ff_checkout_options.checkout_strategy = GIT_CHECKOUT_SAFE;
    if (git_checkout_tree(repo.get(), target.get(), &ff_checkout_options) != 0) {
        if (auto err = git_error_last())
            JAMI_ERROR("[Account {}] [Conversation {}] failed to checkout HEAD reference: {}",
                       accountId_,
                       id_,
                       err->message);
        else
            JAMI_ERROR("[Account {}] [Conversation {}] failed to checkout HEAD reference: unknown error",
                       accountId_,
                       id_);
        return false;
    }

    // Move the target reference to the target OID
    git_reference* new_target_ref;
    if (git_reference_set_target(&new_target_ref, target_ref.get(), target_oid, nullptr) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] failed to move HEAD reference", accountId_, id_);
        return false;
    }
    git_reference_free(new_target_ref);

    return true;
}

bool
ConversationRepository::Impl::add(const std::string& path)
{
    auto repo = repository();
    if (!repo)
        return false;
    git_index* index_ptr = nullptr;
    if (git_repository_index(&index_ptr, repo.get()) < 0) {
        JAMI_ERROR("Unable to open repository index");
        return false;
    }
    GitIndex index {index_ptr};
    if (git_index_add_bypath(index.get(), path.c_str()) != 0) {
        const git_error* err = giterr_last();
        if (err)
            JAMI_ERROR("Error when adding file: {}", err->message);
        return false;
    }
    return git_index_write(index.get()) == 0;
}

bool
ConversationRepository::Impl::checkValidUserDiff(const std::string& userDevice,
                                                 const std::string& commitId,
                                                 const std::string& parentId) const
{
    // Retrieve tree for recent commit
    auto repo = repository();
    if (!repo)
        return false;
    // Here, we check that a file device is modified or not.
    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    if (changedFiles.size() == 0)
        return true;

    // If a certificate is modified (in the changedFiles), it MUST be a certificate from the user
    // Retrieve userUri
    auto treeNew = treeAtCommit(repo.get(), commitId);
    auto userUri = uriFromDevice(userDevice, commitId);
    if (userUri.empty())
        return false;

    std::string userDeviceFile = fmt::format("devices/{}.crt", userDevice);
    std::string adminsFile = fmt::format("admins/{}.crt", userUri);
    std::string membersFile = fmt::format("members/{}.crt", userUri);
    auto treeOld = treeAtCommit(repo.get(), parentId);
    if (not treeNew or not treeOld)
        return false;
    for (const auto& changedFile : changedFiles) {
        if (changedFile == adminsFile || changedFile == membersFile) {
            // In this case, we should verify it's not added (normal commit, not a member change)
            // but only updated
            auto oldFile = fileAtTree(changedFile, treeOld);
            if (!oldFile) {
                JAMI_ERROR("Invalid file modified: {}", changedFile);
                return false;
            }
            auto newFile = fileAtTree(changedFile, treeNew);
            if (!newFile || !verifyCertificate(as_view(newFile), userUri, treeNew, "", as_view(oldFile))) {
                JAMI_ERROR("Invalid certificate {}", changedFile);
                return false;
            }
        } else if (changedFile == userDeviceFile) {
            // In this case, device is added or modified (certificate expiration)
            auto oldFile = fileAtTree(changedFile, treeOld);
            std::string_view oldCert;
            if (oldFile)
                oldCert = as_view(oldFile);
            auto newFile = fileAtTree(changedFile, treeNew);
            if (!newFile || !verifyCertificate(as_view(newFile), userUri, treeNew, userDevice, oldCert)) {
                JAMI_ERROR("Invalid certificate {}", changedFile);
                return false;
            }
        } else {
            // Invalid file detected
            JAMI_ERROR("Invalid add file detected: {} {}", changedFile, (int) mode());
            return false;
        }
    }

    return true;
}

bool
ConversationRepository::Impl::checkValidCheckpoint(const std::string& userDevice,
                                                   const std::string& commitId,
                                                   const std::string& parentId) const
{
    // Checkpoints carry CRDT updates in the commit message and exist only in
    // document repositories. The author's membership is verified afterwards by
    // isValidUserAtCommit(), like for any other commit; what is checked here is
    // that the tree is either untouched or only adds content-addressed
    // attachments, so a checkpoint can never alter certificates or metadata.
    // The one exception is the author's own device certificate, which is added
    // alongside a device's first commit exactly as for any other commit type.
    auto repo = repository();
    if (!repo)
        return false;
    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    if (changedFiles.empty())
        return true;
    auto userUri = uriFromDevice(userDevice, commitId);
    if (userUri.empty())
        return false;
    std::string userDeviceFile = fmt::format("devices/{}.crt", userDevice);
    auto treeNew = treeAtCommit(repo.get(), commitId);
    auto treeOld = treeAtCommit(repo.get(), parentId);
    if (not treeNew or not treeOld)
        return false;
    for (const auto& changedFile : changedFiles) {
        if (changedFile.starts_with("attachments/")) {
            // The entry's name must be the git oid of its own content: two
            // admissible attachments sharing a name then necessarily hold the
            // same bytes, so concurrent additions can never conflict.
            auto blob = fileAtTree(changedFile, treeNew);
            if (!blob) {
                JAMI_ERROR("Attachment removed in checkpoint commit {}: {}", commitId, changedFile);
                return false;
            }
            auto name = changedFile.substr(std::string_view("attachments/").size());
            if (name != git_oid_tostr_s(git_object_id(blob.get()))) {
                JAMI_ERROR("Attachment not content-addressed in commit {}: {}", commitId, changedFile);
                return false;
            }
            continue;
        }
        if (changedFile == userDeviceFile) {
            auto newFile = fileAtTree(changedFile, treeNew);
            if (!newFile) {
                JAMI_ERROR("Device certificate removed in checkpoint commit {}: {}", commitId, changedFile);
                return false;
            }
            auto oldFile = fileAtTree(changedFile, treeOld);
            std::string_view oldCert;
            if (oldFile)
                oldCert = as_view(oldFile);
            if (!verifyCertificate(as_view(newFile), userUri, treeNew, userDevice, oldCert)) {
                JAMI_ERROR("Invalid certificate {}", changedFile);
                return false;
            }
            continue;
        }
        JAMI_ERROR("Invalid file in checkpoint commit {}: {}", commitId, changedFile);
        return false;
    }
    return true;
}

bool
ConversationRepository::Impl::checkVote(const std::string& userDevice,
                                        const std::string& commitId,
                                        const std::string& parentId,
                                        const CommitMessage& message) const
{
    // Check that maximum deviceFile and a vote is added
    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    if (changedFiles.size() == 0) {
        return true;
    } else if (changedFiles.size() > 2) {
        return false;
    }
    // If modified, it's the first commit of a device, we check
    // that the file wasn't there previously. And the vote MUST be added
    std::string deviceFile = "";
    std::string votedFile = "";
    for (const auto& changedFile : changedFiles) {
        // NOTE: libgit2 return a diff with /, not DIR_SEPARATOR_DIR
        if (changedFile == fmt::format("devices/{}.crt", userDevice)) {
            deviceFile = changedFile;
        } else if (changedFile.find("votes") == 0) {
            // Only one vote is checked below, so a second vote file is refused
            if (!votedFile.empty()) {
                JAMI_ERROR("More than one vote file in commit {}", commitId);
                return false;
            }
            votedFile = changedFile;
        } else {
            // Invalid file detected
            JAMI_ERROR("Invalid vote file detected: {}", changedFile);
            return false;
        }
    }

    if (votedFile.empty()) {
        JAMI_WARNING("No vote detected for commit {}", commitId);
        return false;
    }

    auto repo = repository();
    if (!repo)
        return false;
    auto treeNew = treeAtCommit(repo.get(), commitId);
    auto treeOld = treeAtCommit(repo.get(), parentId);
    if (not treeNew or not treeOld)
        return false;

    auto userUri = uriFromDevice(userDevice, commitId);
    if (userUri.empty())
        return false;

    // Check that vote file is empty and wasn't modified
    if (fileAtTree(votedFile, treeOld)) {
        JAMI_ERROR("Invalid voted file modified: {:s}", votedFile);
        return false;
    }
    auto vote = fileAtTree(votedFile, treeNew);
    if (!vote) {
        JAMI_ERROR("No vote file found for: {:s}", userUri);
        return false;
    }
    auto voteContent = as_view(vote);
    if (!voteContent.empty()) {
        JAMI_ERROR("Vote file not empty: {:s}", votedFile);
        return false;
    }

    // A vote for an approval threshold names the proposed token in its path and its message
    if (message.action == CommitAction::APPROVAL) {
        static const std::regex regex_approval("votes/approval/(percent/[0-9]+)/(\\w+)");
        std::smatch approval_match;
        if (!std::regex_match(votedFile, approval_match, regex_approval)) {
            JAMI_WARNING("Invalid approval vote path: {}", votedFile);
            return false;
        }
        auto token = approval_match[1].str();
        if (!ApprovalThreshold::parse(token) || token != message.threshold) {
            JAMI_ERROR("Approval vote {} does not match its threshold {}", votedFile, message.threshold);
            return false;
        }
        if (approval_match[2].str() != userUri) {
            JAMI_ERROR("Admin voted for other user: {:s} vs {:s}", userUri, approval_match[2].str());
            return false;
        }
        return true;
    }

    // Check votedFile path
    static const std::regex regex_votes("votes.(\\w+).(members|devices|admins|invited).(\\w+).(\\w+)");
    std::svmatch base_match;
    if (!std::regex_match(votedFile, base_match, regex_votes) or base_match.size() != 5) {
        JAMI_WARNING("Invalid votes path: {}", votedFile);
        return false;
    }

    std::string_view matchedUri = svsub_match_view(base_match[4]);
    if (matchedUri != userUri) {
        JAMI_ERROR("Admin voted for other user: {:s} vs {:s}", userUri, matchedUri);
        return false;
    }
    std::string_view votedUri = svsub_match_view(base_match[3]);
    std::string_view type = svsub_match_view(base_match[2]);
    std::string_view voteType = svsub_match_view(base_match[1]);
    if (message.action.empty()) {
        // Votes without an action predate role changes, and only ban or unban
        if (voteType != "ban" && voteType != "unban") {
            JAMI_ERROR("Unrecognized vote {:s}", voteType);
            return false;
        }
    } else if (message.action == CommitAction::PROMOTE || message.action == CommitAction::DEMOTE) {
        if (voteType != message.action || votedUri != message.uri) {
            JAMI_ERROR("Vote path {} does not match its {} vote for {}", votedFile, message.action, message.uri);
            return false;
        }
        // A promotion targets a member and a demotion an admin
        std::string_view roleType = message.action == CommitAction::PROMOTE ? "members" : "admins";
        if (type != roleType || !fileAtTree(fmt::format("{}/{}.crt", roleType, votedUri), treeOld)) {
            JAMI_ERROR("No {} certificate found for {} vote: {:s}", roleType, message.action, votedUri);
            return false;
        }
    } else {
        JAMI_ERROR("Unrecognized vote action {:s}", message.action);
        return false;
    }

    // Check that peer voted is only other device or other member
    if (type != "devices") {
        if (votedUri == userUri) {
            JAMI_ERROR("Detected vote for self: {:s}", votedUri);
            return false;
        }
        if (voteType == "ban") {
            // file in members or admin or invited
            auto invitedFile = fmt::format("invited/{}", votedUri);
            if (!memberCertificate(votedUri, treeOld) && !fileAtTree(invitedFile, treeOld)) {
                JAMI_ERROR("No member file found for vote: {:s}", votedUri);
                return false;
            }
        }
    } else {
        // Check not current device
        if (votedUri == userDevice) {
            JAMI_ERROR("Detected vote for self: {:s}", votedUri);
            return false;
        }
        // File in devices
        deviceFile = fmt::format("devices/{}.crt", votedUri);
        if (!fileAtTree(deviceFile, treeOld)) {
            JAMI_ERROR("No device file found for vote: {:s}", votedUri);
            return false;
        }
    }

    return true;
}

bool
ConversationRepository::Impl::checkValidAdd(const std::string& userDevice,
                                            const std::string& uriMember,
                                            const std::string& commitId,
                                            const std::string& parentId) const
{
    auto repo = repository();
    if (not repo)
        return false;

    // std::string repoPath = git_repository_workdir(repo.get());
    if (mode() == ConversationMode::ONE_TO_ONE) {
        auto initialMembers = getInitialMembers();
        auto it = std::find(initialMembers.begin(), initialMembers.end(), uriMember);
        if (it == initialMembers.end()) {
            JAMI_ERROR("Invalid add in one to one conversation: {}", uriMember);
            return false;
        }
    }

    auto userUri = uriFromDevice(userDevice, commitId);
    if (userUri.empty())
        return false;

    // Check that only /invited/uri.crt is added & deviceFile & CRLs
    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    if (changedFiles.size() == 0) {
        return false;
    } else if (changedFiles.size() > 3) {
        return false;
    }

    // Check that user added is not sender
    if (userUri == uriMember) {
        JAMI_ERROR("Member tried to add self: {}", userUri);
        return false;
    }

    // If modified, it's the first commit of a device, we check
    // that the file wasn't there previously. And the member MUST be added
    // NOTE: libgit2 return a diff with /, not DIR_SEPARATOR_DIR
    std::string deviceFile = "";
    std::string invitedFile = "";
    std::string crlFile = std::string("CRLs/") + userUri;
    for (const auto& changedFile : changedFiles) {
        if (changedFile == std::string("devices/") + userDevice + ".crt") {
            deviceFile = changedFile;
        } else if (changedFile == std::string("invited/") + uriMember) {
            invitedFile = changedFile;
        } else if (changedFile == crlFile) {
            // Nothing to do
        } else {
            // Invalid file detected
            JAMI_ERROR("Invalid add file detected: {}", changedFile);
            return false;
        }
    }

    auto treeOld = treeAtCommit(repo.get(), parentId);
    if (not treeOld)
        return false;

    auto treeNew = treeAtCommit(repo.get(), commitId);
    auto blob_invite = fileAtTree(invitedFile, treeNew);
    if (!blob_invite) {
        JAMI_ERROR("Invitation not found for commit {}", commitId);
        return false;
    }

    auto invitation = as_view(blob_invite);
    if (!invitation.empty()) {
        JAMI_ERROR("Invitation not empty for commit {}", commitId);
        return false;
    }

    // Check that user not in /banned
    std::string bannedFile = fmt::format("{}/{}/{}.crt",
                                         MemberPath::BANNED.string(),
                                         MemberPath::MEMBERS.string(),
                                         uriMember);
    if (fileAtTree(bannedFile, treeOld)) {
        JAMI_ERROR("Tried to add banned member: {}", bannedFile);
        return false;
    }

    return true;
}

bool
ConversationRepository::Impl::checkValidJoins(const std::string& userDevice,
                                              const std::string& uriMember,
                                              const std::string& commitId,
                                              const std::string& parentId) const
{
    // Check no other files changed
    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    auto invitedFile = fmt::format("invited/{}", uriMember);
    auto membersFile = fmt::format("members/{}.crt", uriMember);
    auto deviceFile = fmt::format("devices/{}.crt", userDevice);

    for (auto& file : changedFiles) {
        if (file != invitedFile && file != membersFile && file != deviceFile) {
            JAMI_ERROR("Unwanted file {} found", file);
            return false;
        }
    }

    // Retrieve tree for commits
    auto repo = repository();
    assert(repo);
    auto treeNew = treeAtCommit(repo.get(), commitId);
    auto treeOld = treeAtCommit(repo.get(), parentId);
    if (not treeNew or not treeOld)
        return false;

    // Check /invited
    if (fileAtTree(invitedFile, treeNew)) {
        JAMI_ERROR("{} invited not removed", uriMember);
        return false;
    }
    if (!fileAtTree(invitedFile, treeOld)) {
        JAMI_ERROR("{} invited not found", uriMember);
        return false;
    }

    // Check /members added
    if (!fileAtTree(membersFile, treeNew)) {
        JAMI_ERROR("{} members not found", uriMember);
        return false;
    }
    if (fileAtTree(membersFile, treeOld)) {
        JAMI_ERROR("{} members found too soon", uriMember);
        return false;
    }

    // Check /devices added
    if (!fileAtTree(deviceFile, treeNew)) {
        JAMI_ERROR("{} devices not found", uriMember);
        return false;
    }

    // Check certificate
    auto blob_device = fileAtTree(deviceFile, treeNew);
    if (!blob_device) {
        JAMI_ERROR("{} announced but not found", deviceFile);
        return false;
    }
    auto blob_member = fileAtTree(membersFile, treeNew);
    if (!blob_member) {
        JAMI_ERROR("{} announced but not found", userDevice);
        return false;
    }
    try {
        auto deviceCert = dht::crypto::Certificate(as_view(blob_device));
        auto memberCert = dht::crypto::Certificate(as_view(blob_member));
        if (!isCertificateOfDevice(deviceCert, userDevice) || !isDeviceOfMember(deviceCert, memberCert, uriMember)) {
            JAMI_ERROR("Incorrect device certificate {} for user {}", userDevice, uriMember);
            return false;
        }
    } catch (const std::exception& e) {
        JAMI_ERROR("Unable to parse certificates for {} joining with {}: {}", uriMember, userDevice, e.what());
        return false;
    }

    return true;
}

bool
ConversationRepository::Impl::checkValidRemove(const std::string& userDevice,
                                               const std::string& uriMember,
                                               const std::string& commitId,
                                               const std::string& parentId) const
{
    // Retrieve tree for recent commit
    auto repo = repository();
    if (!repo)
        return false;
    auto treeOld = treeAtCommit(repo.get(), parentId);
    if (not treeOld)
        return false;

    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    // NOTE: libgit2 return a diff with /, not DIR_SEPARATOR_DIR
    std::string deviceFile = fmt::format("devices/{}.crt", userDevice);
    std::string adminFile = fmt::format("admins/{}.crt", uriMember);
    std::string memberFile = fmt::format("members/{}.crt", uriMember);
    std::string crlFile = fmt::format("CRLs/{}", uriMember);
    std::string invitedFile = fmt::format("invited/{}", uriMember);
    std::vector<std::string> devicesRemoved;

    // Check that no weird file is added nor removed
    static const std::regex regex_devices("devices.(\\w+)\\.crt");
    std::smatch base_match;
    for (const auto& f : changedFiles) {
        if (f == deviceFile || f == adminFile || f == memberFile || f == crlFile || f == invitedFile) {
            // Ignore
            continue;
        } else if (std::regex_match(f, base_match, regex_devices)) {
            if (base_match.size() == 2)
                devicesRemoved.emplace_back(base_match[1]);
        } else {
            JAMI_ERROR("Unwanted changed file detected: {}", f);
            return false;
        }
    }

    // Check that removed devices are for removed member (or directly uriMember)
    for (const auto& deviceUri : devicesRemoved) {
        deviceFile = fmt::format("devices/{}.crt", deviceUri);
        auto blob_device = fileAtTree(deviceFile, treeOld);
        if (!blob_device) {
            JAMI_ERROR("Device not found added ({})", deviceFile);
            return false;
        }
        auto userUri = uriFromDeviceAtCommit(deviceUri, parentId);

        if (uriMember != userUri and uriMember != deviceUri /* If device is removed */) {
            JAMI_ERROR("Device removed but not for removed user ({})", deviceFile);
            return false;
        }
    }

    return true;
}

bool
ConversationRepository::Impl::checkValidVoteResolution(const std::string& userDevice,
                                                       const std::string& uriMember,
                                                       const std::string& commitId,
                                                       const std::string& parentId,
                                                       const std::string& voteType) const
{
    // Retrieve tree for recent commit
    auto repo = repository();
    if (!repo)
        return false;
    auto treeOld = treeAtCommit(repo.get(), parentId);
    if (not treeOld)
        return false;

    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    // NOTE: libgit2 return a diff with /, not DIR_SEPARATOR_DIR
    std::string deviceFile = fmt::format("devices/{}.crt", userDevice);
    std::string adminFile = fmt::format("admins/{}.crt", uriMember);
    std::string memberFile = fmt::format("members/{}.crt", uriMember);
    std::string crlFile = fmt::format("CRLs/{}", uriMember);
    std::string invitedFile = fmt::format("invited/{}", uriMember);
    std::set<std::string> voters;
    std::vector<std::string> devicesRemoved;
    std::vector<std::string> bannedFiles;
    // Check that no weird file is added nor removed

    const std::regex regex_votes("votes." + voteType + ".(members|devices|admins|invited).(\\w+).(\\w+)");
    static const std::regex regex_devices("devices.(\\w+)\\.crt");
    static const std::regex regex_banned("banned.(members|devices|admins).(\\w+)\\.crt");
    static const std::regex regex_banned_invited("banned.(invited).(\\w+)");
    std::smatch base_match;
    for (const auto& f : changedFiles) {
        if (f == deviceFile || f == adminFile || f == memberFile || f == crlFile || f == invitedFile) {
            // Ignore
            continue;
        } else if (std::regex_match(f, base_match, regex_votes)) {
            if (base_match.size() != 4 or base_match[2] != uriMember) {
                JAMI_ERROR("Invalid vote file detected: {}", f);
                return false;
            }
            voters.emplace(base_match[3]);
            // Check that votes were not added here
            if (!fileAtTree(f, treeOld)) {
                JAMI_ERROR("invalid vote added ({})", f);
                return false;
            }
        } else if (std::regex_match(f, base_match, regex_devices)) {
            if (base_match.size() == 2)
                devicesRemoved.emplace_back(base_match[1]);
        } else if (std::regex_match(f, base_match, regex_banned)
                   || std::regex_match(f, base_match, regex_banned_invited)) {
            bannedFiles.emplace_back(f);
            if (base_match.size() != 3 or base_match[2] != uriMember) {
                JAMI_ERROR("Invalid banned file detected : {}", f);
                return false;
            }
        } else {
            JAMI_ERROR("Unwanted changed file detected: {}", f);
            return false;
        }
    }

    // Check that removed devices are for removed member (or directly uriMember)
    for (const auto& deviceUri : devicesRemoved) {
        deviceFile = fmt::format("devices/{}.crt", deviceUri);
        if (voteType == "ban") {
            // If we ban a device, it should be there before
            if (!fileAtTree(deviceFile, treeOld)) {
                JAMI_ERROR("Device not found added ({})", deviceFile);
                return false;
            }
        } else if (voteType == "unban") {
            // If we unban a device, it should not be there before
            if (fileAtTree(deviceFile, treeOld)) {
                JAMI_ERROR("Device not found added ({})", deviceFile);
                return false;
            }
        }
        // The device certificate is in the old tree when banned, in the new one when unbanned
        auto deviceOwner = uriFromDevice(deviceUri, voteType == "ban" ? parentId : commitId);
        if (uriMember != deviceOwner and uriMember != deviceUri /* If device is removed */) {
            JAMI_ERROR("Device removed but not for removed user ({})", deviceFile);
            return false;
        }
    }

    // The admins of the parent commit decide, whatever the working directory holds
    if (!isApproved(voters, treeOld)) {
        JAMI_ERROR("Incomplete vote detected (commit: {})", commitId);
        return false;
    }

    // If not for self check that member or device certificate is moved to banned/
    return !bannedFiles.empty();
}

bool
ConversationRepository::Impl::checkValidRoleChange(const std::string& userDevice,
                                                   const std::string& uriMember,
                                                   const std::string& commitId,
                                                   const std::string& parentId,
                                                   const std::string& action) const
{
    auto repo = repository();
    if (!repo)
        return false;
    auto treeOld = treeAtCommit(repo.get(), parentId);
    auto treeNew = treeAtCommit(repo.get(), commitId);
    if (not treeOld or not treeNew)
        return false;

    auto promote = action == CommitAction::PROMOTE;
    std::string_view fromType = promote ? "members" : "admins";
    std::string_view toType = promote ? "admins" : "members";
    // NOTE: libgit2 return a diff with /, not DIR_SEPARATOR_DIR
    auto fromFile = fmt::format("{}/{}.crt", fromType, uriMember);
    auto toFile = fmt::format("{}/{}.crt", toType, uriMember);
    auto deviceFile = fmt::format("devices/{}.crt", userDevice);
    auto votesPrefix = fmt::format("votes/{}/{}/{}/", action, fromType, uriMember);

    // Only the certificate moves and the votes for it are consumed. The author's device certificate
    // may be added or renewed, isValidUserAtCommit() verifies it at this commit
    std::set<std::string> voters;
    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    for (const auto& f : changedFiles) {
        if (f == fromFile || f == toFile || f == deviceFile)
            continue;
        if (!f.starts_with(votesPrefix)) {
            JAMI_ERROR("Unwanted changed file detected: {}", f);
            return false;
        }
        auto voter = f.substr(votesPrefix.size());
        if (voter.empty() || voter.find('/') != std::string::npos || !fileAtTree(f, treeOld) || fileAtTree(f, treeNew)) {
            JAMI_ERROR("Invalid vote file in role change: {}", f);
            return false;
        }
        voters.emplace(std::move(voter));
    }

    // The certificate moves unchanged from one role to the other
    auto oldCertificate = fileAtTree(fromFile, treeOld);
    auto newCertificate = fileAtTree(toFile, treeNew);
    if (!oldCertificate || !newCertificate || fileAtTree(fromFile, treeNew) || fileAtTree(toFile, treeOld)) {
        JAMI_ERROR("Role change does not move the certificate of {} from {} to {}", uriMember, fromType, toType);
        return false;
    }
    if (git_oid_cmp(git_object_id(oldCertificate.get()), git_object_id(newCertificate.get())) != 0) {
        JAMI_ERROR("Certificate of {} modified during role change", uriMember);
        return false;
    }

    // A role change never removes the last admin
    if (!promote && adminUrisAtTree(treeOld).size() < 2) {
        JAMI_ERROR("Unable to demote the last admin {}", uriMember);
        return false;
    }
    // Stepping down needs no vote, as leaving the conversation needs none
    if (!promote && uriFromDevice(userDevice, commitId) == uriMember) {
        if (!voters.empty()) {
            JAMI_ERROR("Stepping down must not resolve votes (commit: {})", commitId);
            return false;
        }
        return true;
    }

    // The admins and the threshold of the parent commit decide
    if (!isApproved(voters, treeOld)) {
        JAMI_ERROR("Incomplete vote detected (commit: {})", commitId);
        return false;
    }
    return true;
}

bool
ConversationRepository::Impl::checkValidApprovalChange(const std::string& userDevice,
                                                       const std::string& commitId,
                                                       const std::string& parentId,
                                                       const std::string& token) const
{
    auto requested = ApprovalThreshold::parse(token);
    if (!requested) {
        JAMI_ERROR("Invalid approval threshold {} (commit: {})", token, commitId);
        return false;
    }
    auto repo = repository();
    if (!repo)
        return false;
    auto treeOld = treeAtCommit(repo.get(), parentId);
    auto treeNew = treeAtCommit(repo.get(), commitId);
    if (not treeOld or not treeNew)
        return false;

    std::string policyFile {ApprovalThreshold::FILE_PATH};
    auto deviceFile = fmt::format("devices/{}.crt", userDevice);
    auto votesPrefix = fmt::format("votes/approval/{}/", token);

    // Only the threshold changes and the votes for it are consumed. The author's device certificate
    // may be added or renewed, isValidUserAtCommit() verifies it at this commit
    std::set<std::string> voters;
    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    for (const auto& f : changedFiles) {
        if (f == policyFile || f == deviceFile) {
            continue;
        } else if (f.starts_with(votesPrefix)) {
            auto voter = f.substr(votesPrefix.size());
            if (voter.empty() || voter.find('/') != std::string::npos || !fileAtTree(f, treeOld)
                || fileAtTree(f, treeNew)) {
                JAMI_ERROR("Invalid vote file in approval change: {}", f);
                return false;
            }
            voters.emplace(std::move(voter));
        } else {
            JAMI_ERROR("Unwanted changed file detected: {}", f);
            return false;
        }
    }

    auto policy = fileAtTree(policyFile, treeNew);
    if (!policy || as_view(policy) != token || approvalThresholdAtTree(treeOld) == requested) {
        JAMI_ERROR("Approval change does not replace the threshold in {} with {} (commit: {})",
                   policyFile,
                   token,
                   commitId);
        return false;
    }

    // The threshold being replaced decides whether it may be replaced
    if (!isApproved(voters, treeOld)) {
        JAMI_ERROR("Incomplete vote detected (commit: {})", commitId);
        return false;
    }
    return true;
}

bool
ConversationRepository::Impl::checkValidProfileUpdate(const std::string& userDevice,
                                                      const std::string& commitId,
                                                      const std::string& parentId) const
{
    // Retrieve tree for recent commit
    auto repo = repository();
    if (!repo)
        return false;
    auto treeNew = treeAtCommit(repo.get(), commitId);
    auto treeOld = treeAtCommit(repo.get(), parentId);
    if (not treeNew or not treeOld)
        return false;

    auto userUri = uriFromDevice(userDevice, commitId);
    if (userUri.empty())
        return false;

    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, parentId));
    // Check that no weird file is added nor removed
    std::string userDeviceFile = fmt::format("devices/{}.crt", userDevice);
    for (const auto& f : changedFiles) {
        if (f == "profile.vcf") {
            // Ignore
        } else if (f == userDeviceFile) {
            // In this case, device is added or modified (certificate expiration)
            auto oldFile = fileAtTree(f, treeOld);
            std::string_view oldCert;
            if (oldFile)
                oldCert = as_view(oldFile);
            auto newFile = fileAtTree(f, treeNew);
            if (!newFile || !verifyCertificate(as_view(newFile), userUri, treeNew, userDevice, oldCert)) {
                JAMI_ERROR("Invalid certificate {}", f);
                return false;
            }
        } else {
            JAMI_ERROR("Unwanted changed file detected: {}", f);
            return false;
        }
    }
    return true;
}

/**
 * @brief Get the deltas from a git diff
 * @param diff The diff object to extract deltas from
 * @return The set of git_diff deltas extracted from the diff
 */
std::optional<std::set<std::string_view>>
ConversationRepository::Impl::getDeltaPathsFromDiff(const GitDiff& diff) const
{
    std::set<std::string_view> deltas_set = {};
    for (size_t delta_idx = 0, delta_count = git_diff_num_deltas(diff.get()); delta_idx < delta_count; delta_idx++) {
        const git_diff_delta* delta = git_diff_get_delta(diff.get(), delta_idx);
        if (!delta) {
            JAMI_LOG("[Account {}] [Conversation {}] Index of delta out of range!", accountId_, id_);
            return std::nullopt;
        }

        deltas_set.emplace(std::string_view(delta->old_file.path));
        deltas_set.emplace(std::string_view(delta->new_file.path));
    }
    return deltas_set;
}

/**
 * @brief Validate the merge commit by ensuring the absence of invalid files
 * @param mergeId The id of the merge commit
 * @param parents The two commit IDs of parent's of the merge commit
 * @return bool Whether or not invalid files were found in the merge commit
 */
bool
ConversationRepository::Impl::checkValidMergeCommit(const std::string& mergeId,
                                                    const std::vector<std::string>& parents) const
{
    // Get the repository associated with this implementation
    auto repo = repository();
    if (!repo)
        return false;

    // Check for exactly two parents
    if (static_cast<int>(parents.size()) != 2)
        return false;

    // Get the tree of the merge commit
    GitTree merge_commit_tree = treeAtCommit(repo.get(), mergeId);

    // Get the diff of the merge commit and the first parent
    GitTree first_tree = treeAtCommit(repo.get(), parents[0]);
    git_diff* diff_merge_tree_to_first_tree = nullptr;
    if (git_diff_tree_to_tree(&diff_merge_tree_to_first_tree,
                              repo.get(),
                              first_tree.get(),
                              merge_commit_tree.get(),
                              nullptr)
        < 0) {
        const git_error* err = giterr_last();
        if (err)
            JAMI_ERROR("[Account {}] [Conversation {}] Failed to git diff of merge and first parent "
                       "failed: {}",
                       accountId_,
                       id_,
                       err->message);
        return false;
    }
    GitDiff first_diff {diff_merge_tree_to_first_tree};

    // Get the diff of the merge commit and the second parent
    GitTree second_tree = treeAtCommit(repo.get(), parents[1]);
    git_diff* diff_merge_tree_to_second_tree = nullptr;
    if (git_diff_tree_to_tree(&diff_merge_tree_to_second_tree,
                              repo.get(),
                              second_tree.get(),
                              merge_commit_tree.get(),
                              nullptr)
        < 0) {
        const git_error* err = giterr_last();
        if (err)
            JAMI_ERROR("[Account {}] [Conversation {}] Failed to git diff of merge and second parent "
                       "failed: {}",
                       accountId_,
                       id_,
                       err->message);
        return false;
    }
    GitDiff second_diff {diff_merge_tree_to_second_tree};

    // Get the deltas of the first parent's commit
    auto first_parent_deltas_set = getDeltaPathsFromDiff(first_diff);
    // Get the deltas of the second parent's commit
    auto second_parent_deltas_set = getDeltaPathsFromDiff(second_diff);
    if (first_parent_deltas_set == std::nullopt || second_parent_deltas_set == std::nullopt) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to get deltas from diffs for merge commit {}",
                   accountId_,
                   id_,
                   mergeId);
        return false;
    }
    // Get the intersection of the deltas of both parents
    std::set<std::string_view> parent_deltas_intersection_set = {};
    std::set_intersection(first_parent_deltas_set->begin(),
                          first_parent_deltas_set->end(),
                          second_parent_deltas_set->begin(),
                          second_parent_deltas_set->end(),
                          std::inserter(parent_deltas_intersection_set, parent_deltas_intersection_set.begin()));

    // The intersection of the set of diffs of both the parents of the merge commit should be be the
    // empty set (i.e. no deltas in the intersection vector). This ensures that no malicious files
    // have been added into the merge commit itself.
    if (not parent_deltas_intersection_set.empty()) {
        return false;
    }
    return true;
}

bool
ConversationRepository::Impl::isValidUserAtCommit(const std::string& userDevice,
                                                  const std::string& commitId,
                                                  const git_buf& sig,
                                                  const git_buf& sig_data) const
{
    auto acc = account_.lock();
    if (!acc)
        return false;
    auto cert = acc->certStore().getCertificate(userDevice);
    auto hasPinnedCert = cert and cert->issuer;
    auto repo = repository();
    if (not repo)
        return false;

    // Retrieve tree for commit
    auto tree = treeAtCommit(repo.get(), commitId);
    if (not tree)
        return false;

    // Check that /devices/userDevice.crt exists
    std::string deviceFile = fmt::format("devices/{}.crt", userDevice);
    auto blob_device = fileAtTree(deviceFile, tree);
    if (!blob_device) {
        JAMI_ERROR("{} announced but not found", deviceFile);
        return false;
    }
    std::shared_ptr<dht::crypto::Certificate> deviceCert, parentCert;
    try {
        deviceCert = std::make_shared<dht::crypto::Certificate>(as_view(blob_device));
    } catch (const std::exception& e) {
        JAMI_ERROR("Unable to parse {}: {}", deviceFile, e.what());
        return false;
    }
    if (!isCertificateOfDevice(*deviceCert, userDevice)) {
        JAMI_ERROR("{} belongs to another key", deviceFile);
        return false;
    }
    auto userUri = deviceCert->getIssuerUID();
    if (userUri.empty()) {
        JAMI_ERROR("{} got no issuer UID", deviceFile);
        if (not hasPinnedCert) {
            return false;
        } else {
            // Uses pinned certificate if one.
            userUri = cert->issuer->getId().toString();
        }
    }

    // Check that /(members|admins)/userUri.crt exists
    auto blob_parent = memberCertificate(userUri, tree);
    if (not blob_parent) {
        JAMI_ERROR("Certificate not found for {}", userUri);
        return false;
    }

    try {
        parentCert = std::make_shared<dht::crypto::Certificate>(as_view(blob_parent));
    } catch (const std::exception& e) {
        JAMI_ERROR("Unable to parse certificate of {}: {}", userUri, e.what());
        return false;
    }

    // The issuer UID is a plain string chosen by whoever built the device certificate:
    // the device MUST be proven to be issued by the member's key.
    if (!isDeviceOfMember(*deviceCert, *parentCert, userUri)) {
        JAMI_ERROR("Device {} is not certified by {}", userDevice, userUri);
        return false;
    }

    // Check that certificates were still valid
    git_oid oid;
    git_commit* commit_ptr = nullptr;
    if (git_oid_fromstr(&oid, commitId.c_str()) < 0 || git_commit_lookup(&commit_ptr, repo.get(), &oid) < 0) {
        JAMI_WARNING("Failed to look up commit {}", commitId);
        return false;
    }
    GitCommit commit {commit_ptr};

    auto commitTime = std::chrono::system_clock::from_time_t(git_commit_time(commit.get()));
    if (deviceCert->getExpiration() < commitTime) {
        JAMI_ERROR("Certificate {} expired", deviceCert->getId().toString());
        return false;
    }
    if (parentCert->getExpiration() < commitTime) {
        JAMI_ERROR("Certificate {} expired", parentCert->getId().toString());
        return false;
    }

    //  Verify the signature (git verify-commit)
    auto pk = base64::decode(std::string_view(sig.ptr, sig.size));
    bool valid_signature = deviceCert->getPublicKey().checkSignature(reinterpret_cast<const uint8_t*>(sig_data.ptr),
                                                                     sig_data.size,
                                                                     pk.data(),
                                                                     pk.size());

    if (!valid_signature) {
        JAMI_WARNING("Commit {} not signed by device {}.", git_oid_tostr_s(&oid), userDevice);
        return false;
    }

    if (not hasPinnedCert) {
        // Pin the verified chain, dropping any unauthenticated chain embedded in the file
        deviceCert->issuer = parentCert;
        acc->certStore().pinCertificate(deviceCert);
    }
    return true;
}

bool
ConversationRepository::Impl::checkInitialCommit(const std::string& userDevice,
                                                 const std::string& commitId,
                                                 const CommitMessage& commitMsg) const
{
    auto account = account_.lock();
    auto repo = repository();
    if (not account or not repo) {
        JAMI_WARNING("Invalid repository detected");
        return false;
    }

    auto treeNew = treeAtCommit(repo.get(), commitId);
    auto userUri = uriFromDevice(userDevice, commitId);
    if (userUri.empty())
        return false;

    auto changedFiles = ConversationRepository::changedFiles(diffStats(commitId, ""));
    // NOTE: libgit2 return a diff with /, not DIR_SEPARATOR_DIR

    try {
        mode();
    } catch (...) {
        JAMI_ERROR("Invalid mode detected for commit: {}", commitId);
        return false;
    }

    std::string invited = {};
    if (mode_ == ConversationMode::ONE_TO_ONE) {
        invited = commitMsg.invited;
    }

    auto hasDevice = false, hasAdmin = false;
    std::string adminsFile = fmt::format("admins/{}.crt", userUri);
    std::string deviceFile = fmt::format("devices/{}.crt", userDevice);
    std::string crlFile = fmt::format("CRLs/{}", userUri);
    std::string invitedFile = fmt::format("invited/{}", invited);

    // Check that admin cert is added
    // Check that device cert is added
    // Check CRLs added
    // Check that no other file is added
    // Check if invited file present for one to one.
    for (const auto& changedFile : changedFiles) {
        if (changedFile == adminsFile) {
            hasAdmin = true;
            auto newFile = fileAtTree(changedFile, treeNew);
            if (!newFile || !verifyCertificate(as_view(newFile), userUri, treeNew, "")) {
                JAMI_ERROR("Invalid certificate found {}", changedFile);
                return false;
            }
        } else if (changedFile == deviceFile) {
            hasDevice = true;
            auto newFile = fileAtTree(changedFile, treeNew);
            if (!newFile || !verifyCertificate(as_view(newFile), userUri, treeNew, userDevice)) {
                JAMI_ERROR("Invalid certificate found {}", changedFile);
                return false;
            }
        } else if (changedFile == crlFile || changedFile == invitedFile) {
            // Nothing to do
            continue;
        } else {
            // Invalid file detected
            JAMI_ERROR("Invalid add file detected: {} {}", changedFile, (int) *mode_);
            return false;
        }
    }

    return hasDevice && hasAdmin;
}

bool
ConversationRepository::Impl::validateDevice()
{
    auto repo = repository();
    auto account = account_.lock();
    if (!account || !repo) {
        JAMI_WARNING("[Account {}] [Conversation {}] Invalid repository detected", accountId_, id_);
        return false;
    }
    auto path = fmt::format("devices/{}.crt", deviceId_);
    std::filesystem::path devicePath = git_repository_workdir(repo.get());
    devicePath /= path;
    if (!std::filesystem::is_regular_file(devicePath)) {
        JAMI_WARNING("[Account {}] [Conversation {}] Unable to find file {}", accountId_, id_, devicePath);
        return false;
    }

    auto wrongDeviceFile = false;
    try {
        auto deviceCert = dht::crypto::Certificate(fileutils::loadFile(devicePath));
        wrongDeviceFile = !account->isValidAccountDevice(deviceCert);
    } catch (const std::exception&) {
        wrongDeviceFile = true;
    }
    if (wrongDeviceFile) {
        JAMI_WARNING(
            "[Account {}] [Conversation {}] Device certificate is no longer valid. Attempting to update certificate.",
            accountId_,
            id_);
        // Replace certificate with current cert
        auto cert = account->identity().second;
        if (!cert || !account->isValidAccountDevice(*cert)) {
            JAMI_ERROR("[Account {}] [Conversation {}] Current device's certificate is invalid. A migration is needed",
                       accountId_,
                       id_);
            return false;
        }
        std::ofstream file(devicePath, std::ios::trunc | std::ios::binary);
        if (!file.is_open()) {
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to write data to {}", accountId_, id_, devicePath);
            return false;
        }
        file << cert->toString(false);
        file.close();
        if (!add(path)) {
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to add file {}", accountId_, id_, devicePath);
            return false;
        }
    }

    // Check account cert (a new device can be added but account certifcate can be the old one!)
    auto adminPath = fmt::format("admins/{}.crt", userId_);
    auto memberPath = fmt::format("members/{}.crt", userId_);
    std::filesystem::path parentPath = git_repository_workdir(repo.get());
    std::filesystem::path relativeParentPath;
    if (std::filesystem::is_regular_file(parentPath / adminPath))
        relativeParentPath = adminPath;
    else if (std::filesystem::is_regular_file(parentPath / memberPath))
        relativeParentPath = memberPath;
    parentPath /= relativeParentPath;
    if (relativeParentPath.empty()) {
        JAMI_ERROR("[Account {}] [Conversation {}] Invalid parent path (not in members or admins)", accountId_, id_);
        return false;
    }
    wrongDeviceFile = false;
    try {
        auto parentCert = dht::crypto::Certificate(fileutils::loadFile(parentPath));
        wrongDeviceFile = !account->isValidAccountDevice(parentCert);
    } catch (const std::exception&) {
        wrongDeviceFile = true;
    }
    if (wrongDeviceFile) {
        JAMI_WARNING(
            "[Account {}] [Conversation {}] Account certificate is no longer valid. Attempting to update certificate.",
            accountId_,
            id_);
        auto cert = account->identity().second;
        auto newCert = cert->issuer;
        if (newCert && std::filesystem::is_regular_file(parentPath)) {
            std::ofstream file(parentPath, std::ios::trunc | std::ios::binary);
            if (!file.is_open()) {
                JAMI_ERROR("Unable to write data to {}", path);
                return false;
            }
            file << newCert->toString(true);
            file.close();
            if (!add(relativeParentPath.string())) {
                JAMI_WARNING("Unable to add file {}", path);
                return false;
            }
        }
    }

    return true;
}

bool
ConversationRepository::Impl::hasLocalPermission(Permission permission) const
{
    auto repo = repository();
    if (!repo)
        return false;
    git_oid head;
    if (git_reference_name_to_id(&head, repo.get(), "HEAD") < 0)
        return false;
    auto tree = treeAtCommit(repo.get(), git_oid_tostr_s(&head));
    return tree && hasPermissionAtTree(userId_, tree, permission);
}

std::string
ConversationRepository::Impl::commit(const std::string& msg, bool verifyDevice)
{
    auto message = CommitMessage::fromString(msg);
    if (!message) {
        JAMI_ERROR("[Account {}] [Conversation {}] commit failed: Invalid commit message", accountId_, id_);
        return {};
    }
    if (verifyDevice && !validateDevice()) {
        JAMI_ERROR("[Account {}] [Conversation {}] commit failed: Invalid device", accountId_, id_);
        return {};
    }
    GitSignature sig = signature();
    if (!sig) {
        JAMI_ERROR("[Account {}] [Conversation {}] commit failed: Unable to generate signature", accountId_, id_);
        return {};
    }
    auto account = account_.lock();

    // Retrieve current index
    git_index* index_ptr = nullptr;
    auto repo = repository();
    if (!repo)
        return {};
    if (git_repository_index(&index_ptr, repo.get()) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] commit failed: Unable to open repository index", accountId_, id_);
        return {};
    }
    GitIndex index {index_ptr};

    git_oid tree_id;
    if (git_index_write_tree(&tree_id, index.get()) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] commit failed: Unable to write initial tree from index",
                   accountId_,
                   id_);
        return {};
    }

    git_tree* tree_ptr = nullptr;
    if (git_tree_lookup(&tree_ptr, repo.get(), &tree_id) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up initial tree", accountId_, id_);
        return {};
    }
    GitTree tree {tree_ptr};

    git_oid commit_id;
    if (git_reference_name_to_id(&commit_id, repo.get(), "HEAD") < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to get reference for HEAD", accountId_, id_);
        return {};
    }

    git_commit* head_ptr = nullptr;
    if (git_commit_lookup(&head_ptr, repo.get(), &commit_id) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up HEAD commit", accountId_, id_);
        return {};
    }
    GitCommit head_commit {head_ptr};

    git_tree* parent_tree_ptr = nullptr;
    if (git_commit_tree(&parent_tree_ptr, head_commit.get()) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up HEAD tree", accountId_, id_);
        return {};
    }
    GitTree parentTree {parent_tree_ptr};
    if (!isAuthorizedCommit(userId_, parentTree, tree, *message)) {
        JAMI_WARNING("[Account {}] [Conversation {}] Refusing unauthorized local commit", accountId_, id_);
        return {};
    }

    git_buf to_sign = {};
    // The last argument of git_commit_create_buffer is of type
    // 'const git_commit **' in all versions of libgit2 except 1.8.0,
    // 1.8.1 and 1.8.3, in which it is of type 'git_commit *const *'.
#if LIBGIT2_VER_MAJOR == 1 && LIBGIT2_VER_MINOR == 8 \
    && (LIBGIT2_VER_REVISION == 0 || LIBGIT2_VER_REVISION == 1 || LIBGIT2_VER_REVISION == 3)
    git_commit* const head_ref[1] = {head_commit.get()};
#else
    const git_commit* head_ref[1] = {head_commit.get()};
#endif
    if (git_commit_create_buffer(
            &to_sign, repo.get(), sig.get(), sig.get(), nullptr, msg.c_str(), tree.get(), 1, &head_ref[0])
        < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to create commit buffer", accountId_, id_);
        return {};
    }

    // git commit -S
    auto to_sign_vec = std::vector<uint8_t>(to_sign.ptr, to_sign.ptr + to_sign.size);
    auto signed_buf = account->identity().first->sign(to_sign_vec);
    std::string signed_str = base64::encode(signed_buf);
    if (git_commit_create_with_signature(&commit_id, repo.get(), to_sign.ptr, signed_str.c_str(), "signature") < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to sign commit", accountId_, id_);
        git_buf_dispose(&to_sign);
        return {};
    }
    git_buf_dispose(&to_sign);

    // Move commit to main branch
    git_reference* ref_ptr = nullptr;
    if (git_reference_create(&ref_ptr, repo.get(), "refs/heads/main", &commit_id, true, nullptr) < 0) {
        const git_error* err = giterr_last();
        if (err) {
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to move commit to main: {}",
                       accountId_,
                       id_,
                       err->message);
            emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_, id_, ECOMMIT, err->message);
        }
        return {};
    }
    git_reference_free(ref_ptr);

    auto commit_str = git_oid_tostr_s(&commit_id);
    if (commit_str) {
        JAMI_LOG("[Account {}] [Conversation {}] New message added with id: {}", accountId_, id_, commit_str);
    }
    return commit_str ? commit_str : "";
}

ConversationMode
ConversationRepository::Impl::mode() const
{
    // If already retrieved, return it, else get it from first commit
    if (mode_ != std::nullopt)
        return *mode_;

    auto initialCommit = getCommit(id_);
    if (!initialCommit) {
        emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_, id_, EINVALIDMODE, "No initial commit");
        throw std::logic_error("Unable to retrieve first commit");
    }

    int mode = initialCommit->commitMsg.mode;
    switch (mode) {
    case 0:
        mode_ = ConversationMode::ONE_TO_ONE;
        break;
    case 1:
        mode_ = ConversationMode::ADMIN_INVITES_ONLY;
        break;
    case 2:
        mode_ = ConversationMode::INVITES_ONLY;
        break;
    case 3:
        mode_ = ConversationMode::PUBLIC;
        break;
    case 4:
        mode_ = ConversationMode::DOCUMENT;
        break;
    case 5:
        mode_ = ConversationMode::FEED;
        break;
    default:
        emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                     id_,
                                                                     EINVALIDMODE,
                                                                     "Incorrect mode detected");
        throw std::logic_error("Incorrect mode detected");
    }
    return *mode_;
}

std::string
ConversationRepository::Impl::diffStats(const std::string& newId, const std::string& oldId) const
{
    if (auto repo = repository()) {
        if (auto d = diff(repo.get(), newId, oldId))
            return diffStats(d);
    }
    return {};
}

GitDiff
ConversationRepository::Impl::diff(git_repository* repo, const std::string& idNew, const std::string& idOld) const
{
    if (!repo) {
        JAMI_ERROR("Unable to get reference for HEAD");
        return nullptr;
    }

    // Retrieve tree for commit new
    git_oid oid;
    git_commit* commitNew = nullptr;
    if (idNew == "HEAD") {
        if (git_reference_name_to_id(&oid, repo, "HEAD") < 0) {
            JAMI_ERROR("Unable to get reference for HEAD");
            return nullptr;
        }

        if (git_commit_lookup(&commitNew, repo, &oid) < 0) {
            JAMI_ERROR("Unable to look up HEAD commit");
            return nullptr;
        }
    } else {
        if (git_oid_fromstr(&oid, idNew.c_str()) < 0 || git_commit_lookup(&commitNew, repo, &oid) < 0) {
            GitCommit new_commit {commitNew};
            JAMI_WARNING("Failed to look up commit {}", idNew);
            return nullptr;
        }
    }
    GitCommit new_commit {commitNew};

    git_tree* tNew = nullptr;
    if (git_commit_tree(&tNew, new_commit.get()) < 0) {
        JAMI_ERROR("Unable to look up initial tree");
        return nullptr;
    }
    GitTree treeNew {tNew};

    git_diff* diff_ptr = nullptr;
    if (idOld.empty()) {
        if (git_diff_tree_to_tree(&diff_ptr, repo, nullptr, treeNew.get(), {}) < 0) {
            JAMI_ERROR("Unable to get diff to empty repository");
            return nullptr;
        }
        return GitDiff(diff_ptr);
    }

    // Retrieve tree for commit old
    git_commit* commitOld = nullptr;
    if (git_oid_fromstr(&oid, idOld.c_str()) < 0 || git_commit_lookup(&commitOld, repo, &oid) < 0) {
        JAMI_WARNING("Failed to look up commit {}", idOld);
        return nullptr;
    }
    GitCommit old_commit {commitOld};

    git_tree* tOld = nullptr;
    if (git_commit_tree(&tOld, old_commit.get()) < 0) {
        JAMI_ERROR("Unable to look up initial tree");
        return nullptr;
    }
    GitTree treeOld {tOld};

    // Calc diff
    if (git_diff_tree_to_tree(&diff_ptr, repo, treeOld.get(), treeNew.get(), {}) < 0) {
        JAMI_ERROR("Unable to get diff between {} and {}", idOld, idNew);
        return nullptr;
    }
    return GitDiff(diff_ptr);
}

std::vector<ConversationCommit>
ConversationRepository::Impl::behind(const std::string& from) const
{
    // Equivalent of `git log HEAD..from`: every commit reachable from `from` that is not
    // already in our history. Walking down to a merge base and stopping there is not
    // enough: with criss-cross merges, commits on a sibling branch can be sorted after
    // that base and would never be seen.
    git_oid oid_head, oid_remote;
    auto repo = repository();
    if (!repo)
        return {};
    if (git_reference_name_to_id(&oid_head, repo.get(), "HEAD") < 0) {
        JAMI_ERROR("Unable to get reference for HEAD");
        return {};
    }
    if (git_oid_fromstr(&oid_remote, from.c_str()) < 0) {
        JAMI_ERROR("Unable to get reference for commit {}", from);
        return {};
    }

    git_revwalk* walker_ptr = nullptr;
    if (git_revwalk_new(&walker_ptr, repo.get()) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to init revwalker", accountId_, id_);
        return {};
    }
    GitRevWalker walker {walker_ptr};
    if (git_revwalk_push(walker.get(), &oid_remote) < 0 || git_revwalk_hide(walker.get(), &oid_head) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to walk from {} to HEAD", accountId_, id_, from);
        return {};
    }
    git_revwalk_sorting(walker.get(), GIT_SORT_TOPOLOGICAL | GIT_SORT_TIME);

    std::vector<ConversationCommit> commits;
    git_oid oid;
    while (!git_revwalk_next(&oid, walker.get())) {
        git_commit* commit_ptr = nullptr;
        if (git_commit_lookup(&commit_ptr, repo.get(), &oid) < 0) {
            JAMI_WARNING("[Account {}] [Conversation {}] Failed to look up commit {}",
                         accountId_,
                         id_,
                         git_oid_tostr_s(&oid));
            break;
        }
        GitCommit commit {commit_ptr};
        if (!commits.empty())
            commits.back().linearized_parent = git_oid_tostr_s(&oid);
        commits.emplace_back(parseCommit(repo.get(), commit.get()));
    }
    return commits;
}

void
ConversationRepository::Impl::forEachCommit(PreConditionCb&& preCondition,
                                            std::function<void(ConversationCommit&&)>&& emplaceCb,
                                            PostConditionCb&& postCondition,
                                            const std::string& from,
                                            bool logIfNotFound) const
{
    git_oid oid, oidFrom, oidMerge;

    // NOTE! Start from head to get all merge possibilities and correct linearized parent.
    auto repo = repository();
    if (!repo or git_reference_name_to_id(&oid, repo.get(), "HEAD") < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to get reference for HEAD", accountId_, id_);
        return;
    }

    if (from != "" && git_oid_fromstr(&oidFrom, from.c_str()) == 0) {
        auto isMergeBase = git_merge_base(&oidMerge, repo.get(), &oid, &oidFrom) == 0
                           && git_oid_equal(&oidMerge, &oidFrom);
        if (!isMergeBase) {
            // We're logging a non merged branch, so, take this one instead of HEAD
            oid = oidFrom;
        }
    }

    git_revwalk* walker_ptr = nullptr;
    if (git_revwalk_new(&walker_ptr, repo.get()) < 0 || git_revwalk_push(walker_ptr, &oid) < 0) {
        GitRevWalker walker {walker_ptr};
        // This fail can be permitted in the case we check if a commit exists before pulling (so can fail
        // there). Only log if the fail is unwanted.
        if (logIfNotFound)
            JAMI_DEBUG("[Account {}] [Conversation {}] Unable to init revwalker from {}", accountId_, id_, from);
        return;
    }

    GitRevWalker walker {walker_ptr};
    git_revwalk_sorting(walker.get(), GIT_SORT_TOPOLOGICAL | GIT_SORT_TIME);

    while (!git_revwalk_next(&oid, walker.get())) {
        git_commit* commit_ptr = nullptr;
        std::string id = git_oid_tostr_s(&oid);
        if (git_commit_lookup(&commit_ptr, repo.get(), &oid) < 0) {
            JAMI_WARNING("[Account {}] [Conversation {}] Failed to look up commit {}", accountId_, id_, id);
            break;
        }
        GitCommit commit {commit_ptr};

        ConversationCommit cc = parseCommit(repo.get(), commit.get());

        auto result = preCondition(id, cc.author, commit);
        if (result == CallbackResult::Skip)
            continue;
        else if (result == CallbackResult::Break)
            break;

        auto post = postCondition(id, cc.author, cc);
        emplaceCb(std::move(cc));

        if (post)
            break;
    }
}

std::vector<ConversationCommit>
ConversationRepository::Impl::log(const LogOptions& options) const
{
    std::vector<ConversationCommit> commits {};
    auto startLogging = options.from == "";
    auto breakLogging = false;
    forEachCommit(
        [&](const auto& id, const auto& author, const auto& commit) {
            if (!commits.empty()) {
                // Set linearized parent
                commits.rbegin()->linearized_parent = id;
            }
            if (options.skipMerge && git_commit_parentcount(commit.get()) > 1) {
                return CallbackResult::Skip;
            }
            if ((options.nbOfCommits != 0 && commits.size() == options.nbOfCommits))
                return CallbackResult::Break; // Stop logging
            if (breakLogging)
                return CallbackResult::Break; // Stop logging
            if (id == options.to) {
                if (options.includeTo)
                    breakLogging = true; // For the next commit
                else
                    return CallbackResult::Break; // Stop logging
            }

            if (!startLogging && options.from != "" && options.from == id)
                startLogging = true;
            if (!startLogging)
                return CallbackResult::Skip; // Start logging after this one

            if (options.fastLog) {
                if (options.authorUri != "") {
                    if (options.authorUri == uriFromDevice(author.email)) {
                        return CallbackResult::Break; // Found author, stop
                    }
                }
                // Used to only count commit
                commits.emplace(commits.end(), ConversationCommit {});
                return CallbackResult::Skip;
            }

            return CallbackResult::Ok; // Continue
        },
        [&](auto&& cc) { commits.emplace(commits.end(), std::forward<decltype(cc)>(cc)); },
        [](auto, auto, auto) { return false; },
        options.from,
        options.logIfNotFound);
    return commits;
}

GitObject
ConversationRepository::Impl::fileAtTree(const std::string& path, const GitTree& tree) const
{
    git_object* blob_ptr = nullptr;
    if (git_object_lookup_bypath(&blob_ptr, reinterpret_cast<git_object*>(tree.get()), path.c_str(), GIT_OBJECT_BLOB)
        != 0) {
        return GitObject(nullptr);
    }
    return GitObject(blob_ptr);
}

GitObject
ConversationRepository::Impl::memberCertificate(std::string_view memberUri, const GitTree& tree) const
{
    auto blob = fileAtTree(fmt::format("members/{}.crt", memberUri), tree);
    if (not blob)
        blob = fileAtTree(fmt::format("admins/{}.crt", memberUri), tree);
    return blob;
}

std::set<std::string>
ConversationRepository::Impl::adminUrisAtTree(const GitTree& tree) const
{
    std::set<std::string> uris;
    git_object* admins_ptr = nullptr;
    if (git_object_lookup_bypath(&admins_ptr, reinterpret_cast<git_object*>(tree.get()), "admins", GIT_OBJECT_TREE)
        != 0) {
        return uris;
    }
    GitTree admins {reinterpret_cast<git_tree*>(admins_ptr)};
    constexpr std::string_view suffix = ".crt";
    auto count = git_tree_entrycount(admins.get());
    for (size_t i = 0; i < count; ++i) {
        const auto* entry = git_tree_entry_byindex(admins.get(), i);
        if (!entry || git_tree_entry_type(entry) != GIT_OBJECT_BLOB)
            continue;
        std::string_view name = git_tree_entry_name(entry);
        if (name.size() <= suffix.size() || !name.ends_with(suffix)) {
            JAMI_WARNING("Incorrect file found: admins/{}", name);
            continue;
        }
        uris.emplace(name.substr(0, name.size() - suffix.size()));
    }
    return uris;
}

std::optional<ApprovalThreshold>
ConversationRepository::Impl::approvalThresholdAtTree(const GitTree& tree) const
{
    auto blob = fileAtTree(std::string(ApprovalThreshold::FILE_PATH), tree);
    if (!blob)
        return ApprovalThreshold::defaultValue();
    auto threshold = ApprovalThreshold::parse(as_view(blob));
    if (!threshold)
        JAMI_ERROR("[Account {}] [Conversation {}] Invalid approval threshold in {}",
                   accountId_,
                   id_,
                   ApprovalThreshold::FILE_PATH);
    return threshold;
}

bool
ConversationRepository::Impl::isApproved(const std::set<std::string>& voters, const GitTree& tree) const
{
    auto threshold = approvalThresholdAtTree(tree);
    if (!threshold)
        return false;
    auto admins = adminUrisAtTree(tree);
    std::size_t counted = 0;
    for (const auto& voter : voters) {
        if (admins.count(voter))
            counted += 1;
    }
    return !admins.empty() && counted >= threshold->required(admins.size());
}

bool
ConversationRepository::Impl::hasPermissionAtTree(const std::string& uri,
                                                  const GitTree& tree,
                                                  Permission permission) const
{
    if (fileAtTree(fmt::format("admins/{}.crt", uri), tree))
        return hasPermission(mode(), MemberRole::ADMIN, permission);
    if (fileAtTree(fmt::format("members/{}.crt", uri), tree))
        return hasPermission(mode(), MemberRole::MEMBER, permission);
    if (fileAtTree(fmt::format("invited/{}", uri), tree))
        return hasPermission(mode(), MemberRole::INVITED, permission);
    return false;
}

bool
ConversationRepository::Impl::isAuthorizedCommit(const std::string& uri,
                                                 const GitTree& parentTree,
                                                 const GitTree& tree,
                                                 const CommitMessage& message) const
{
    if (uri.empty())
        return false;
    auto allowed = [&](Permission permission) {
        return hasPermissionAtTree(uri, parentTree, permission);
    };

    if (message.type == CommitType::MEMBER) {
        // Joining and leaving are only possible for oneself
        if (message.action == CommitAction::JOIN)
            return message.uri == uri && allowed(Permission::Join);
        if (message.action == CommitAction::REMOVE)
            return message.uri == uri && allowed(Permission::Leave);
        if (message.action == CommitAction::ADD)
            return allowed(Permission::AddMember);
        if (message.action == CommitAction::BAN || message.action == CommitAction::UNBAN)
            return allowed(Permission::BanUnbanMember);
        if (message.action == CommitAction::PROMOTE || message.action == CommitAction::DEMOTE)
            return allowed(Permission::ChangeMemberRole);
        return false;
    }
    if (message.type == CommitType::VOTE) {
        if (message.action.empty())
            return allowed(Permission::BanUnbanMember);
        if (message.action == CommitAction::PROMOTE || message.action == CommitAction::DEMOTE)
            return allowed(Permission::ChangeMemberRole);
        if (message.action == CommitAction::APPROVAL)
            return allowed(Permission::ChangeApprovalThreshold);
        return false;
    }
    if (message.type == CommitType::POLICY)
        return message.action == CommitAction::APPROVAL && allowed(Permission::ChangeApprovalThreshold);
    if (message.type == CommitType::UPDATE_PROFILE)
        return allowed(Permission::UpdateProfile);
    if (message.type == CommitType::CHECKPOINT) {
        auto attachmentsId = [](const GitTree& t) {
            auto* entry = git_tree_entry_byname(t.get(), "attachments");
            return entry ? std::string(git_oid_tostr_s(git_tree_entry_id(entry))) : std::string();
        };
        return allowed(attachmentsId(parentTree) != attachmentsId(tree) ? Permission::AddDocumentAttachment
                                                                        : Permission::UpdateDocument);
    }
    if (message.type == CommitType::EDITED_MESSAGE || !message.editedId.empty()) {
        // Only the author of a commit may edit or delete it
        auto edited = getCommit(message.editedId);
        if (!edited || edited->authorId != uri)
            return false;
        if (edited->commitMsg.type == CommitType::TEXT)
            return allowed(message.body.empty() ? Permission::Delete : Permission::Edit);
        if (edited->commitMsg.type == CommitType::DATA_TRANSFER && !edited->commitMsg.tid.empty())
            return allowed(Permission::DeleteFile);
        if (edited->commitMsg.type == CommitType::COLLAB_DOC)
            return allowed(Permission::DeleteDocument);
        return false;
    }
    if (message.type == CommitType::TEXT)
        return allowed(!message.reactTo.empty()   ? Permission::Reaction
                       : !message.replyTo.empty() ? Permission::TextReply
                                                  : Permission::Text);
    if (message.type == CommitType::DATA_TRANSFER)
        return allowed(message.replyTo.empty() ? Permission::File : Permission::FileReply);
    if (message.type == CommitType::CALL_HISTORY)
        return allowed(message.confId.empty() ? Permission::Call : Permission::HostConference);
    if (message.type == CommitType::COLLAB_DOC)
        return allowed(Permission::CreateDocument);
    if (mode() == ConversationMode::FEED)
        return allowed(Permission::Text);
    // We currently don't have a good solution in place to handle forward compatibility issues
    // in swarms. Returning false here means that old versions of Jami can reject valid commits
    // made by newer versions. Returning true avoids this problem, but allows invalid commits to
    // go through if their type is unknown. For now, we keep the same behavior as before the
    // permissions system was implemented: unknown types are rejected in documents but accepted
    // in other conversation modes.
    return mode() != ConversationMode::DOCUMENT;
}

bool
ConversationRepository::Impl::isAuthorizedRemoteCommit(const std::string& userDevice,
                                                       const ConversationCommit& commit) const
{
    auto repo = repository();
    if (!repo)
        return false;
    auto parentTree = treeAtCommit(repo.get(), commit.parents[0]);
    auto tree = treeAtCommit(repo.get(), commit.id);
    if (!parentTree || !tree)
        return false;
    // Leaving removes the author's certificates, so they can only be resolved before the commit
    auto leaving = commit.commitMsg.type == CommitType::MEMBER && commit.commitMsg.action == CommitAction::REMOVE;
    auto uri = uriFromDeviceAtCommit(userDevice, leaving ? commit.parents[0] : commit.id);
    return isAuthorizedCommit(uri, parentTree, tree, commit.commitMsg);
}

GitTree
ConversationRepository::Impl::treeAtCommit(git_repository* repo, const std::string& commitId) const
{
    git_oid oid;
    git_commit* commit = nullptr;
    if (git_oid_fromstr(&oid, commitId.c_str()) < 0 || git_commit_lookup(&commit, repo, &oid) < 0) {
        JAMI_WARNING("[Account {}] [Conversation {}] Failed to look up commit {}", accountId_, id_, commitId);
        return GitTree(nullptr);
    }
    GitCommit gc {commit};
    git_tree* tree = nullptr;
    if (git_commit_tree(&tree, gc.get()) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up initial tree", accountId_, id_);
        return GitTree(nullptr);
    }
    return GitTree {tree};
}

std::vector<std::string>
ConversationRepository::Impl::getInitialMembers() const
{
    auto acc = account_.lock();
    if (!acc)
        return {};
    auto firstCommitOpt = getCommit(id_);
    if (firstCommitOpt == std::nullopt) {
        return {};
    }
    auto& commit = *firstCommitOpt;

    auto authorDevice = commit.author.email;
    auto authorId = uriFromDevice(authorDevice, id_);
    if (authorId.empty())
        return {};
    if (mode() == ConversationMode::ONE_TO_ONE) {
        auto invitedId = commit.commitMsg.invited;
        if (!invitedId.empty() && invitedId != authorId)
            return {authorId, invitedId};
    }
    return {authorId};
}

bool
ConversationRepository::Impl::resolveConflicts(git_index* index, const std::string& other_id)
{
    git_index_conflict_iterator* conflict_iterator = nullptr;
    const git_index_entry* ancestor_out = nullptr;
    const git_index_entry* our_out = nullptr;
    const git_index_entry* their_out = nullptr;

    git_index_conflict_iterator_new(&conflict_iterator, index);
    GitIndexConflictIterator ci {conflict_iterator};

    git_oid head_commit_id;
    auto repo = repository();
    if (!repo || git_reference_name_to_id(&head_commit_id, repo.get(), "HEAD") < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to get reference for HEAD", accountId_, id_);
        return false;
    }
    auto commit_str = git_oid_tostr_s(&head_commit_id);
    if (!commit_str)
        return false;
    auto useRemote = (other_id > commit_str); // Choose by commit version

    // NOTE: for now, only authorize conflicts on "profile.vcf" and on the approval threshold. Two
    // branches may both set a first threshold, so that file conflicts without a common ancestor too.
    std::vector<git_index_entry> new_entries;
    while (git_index_conflict_next(&ancestor_out, &our_out, &their_out, ci.get()) != GIT_ITEROVER) {
        if (our_out && our_out->path && their_out && their_out->path
            && std::string_view(our_out->path) == ApprovalThreshold::FILE_PATH
            && std::string_view(their_out->path) == ApprovalThreshold::FILE_PATH) {
            git_index_entry resolution = useRemote ? *their_out : *our_out;
            resolution.flags &= GIT_INDEX_STAGE_NORMAL;
            if (!(resolution.flags & GIT_IDXENTRY_VALID))
                resolution.flags |= GIT_IDXENTRY_VALID;
            new_entries.push_back(resolution);
            continue;
        }
        if (ancestor_out && ancestor_out->path && our_out && our_out->path && their_out && their_out->path) {
            if (std::string_view(ancestor_out->path) == "profile.vcf"sv) {
                // Checkout the wanted version. Copy the index_entry.
                git_index_entry resolution = useRemote ? *their_out : *our_out;
                resolution.flags &= GIT_INDEX_STAGE_NORMAL;
                if (!(resolution.flags & GIT_IDXENTRY_VALID))
                    resolution.flags |= GIT_IDXENTRY_VALID;
                // NOTE: do no git_index_add yet, wait for after full conflict checks
                new_entries.push_back(resolution);
                continue;
            }
            JAMI_ERROR("Conflict detected on a file that is not authorized: {}", ancestor_out->path);
            return false;
        }
        return false;
    }

    for (auto& entry : new_entries)
        git_index_add(index, &entry);
    git_index_conflict_cleanup(index);

    // Checkout and clean up
    git_checkout_options opt;
    git_checkout_options_init(&opt, GIT_CHECKOUT_OPTIONS_VERSION);
    opt.checkout_strategy |= GIT_CHECKOUT_FORCE;
    opt.checkout_strategy |= GIT_CHECKOUT_ALLOW_CONFLICTS;
    if (other_id > commit_str)
        opt.checkout_strategy |= GIT_CHECKOUT_USE_THEIRS;
    else
        opt.checkout_strategy |= GIT_CHECKOUT_USE_OURS;

    if (git_checkout_index(repo.get(), index, &opt) < 0) {
        const git_error* err = giterr_last();
        if (err)
            JAMI_ERROR("Unable to checkout index: {}", err->message);
        return false;
    }

    return true;
}

void
ConversationRepository::Impl::initMembers()
{
    using std::filesystem::path;
    auto repo = repository();
    if (!repo)
        throw std::logic_error("Invalid Git repository");

    std::vector<std::string> uris;
    std::lock_guard lk(membersMtx_);
    members_.clear();
    path repoPath = git_repository_workdir(repo.get());

    static const std::vector<std::pair<MemberRole, path>> paths
        = {{MemberRole::ADMIN, MemberPath::ADMINS},
           {MemberRole::MEMBER, MemberPath::MEMBERS},
           {MemberRole::INVITED, MemberPath::INVITED},
           {MemberRole::BANNED, MemberPath::BANNED / MemberPath::MEMBERS},
           {MemberRole::BANNED, MemberPath::BANNED / MemberPath::ADMINS},
           {MemberRole::BANNED, MemberPath::BANNED / MemberPath::INVITED}};

    std::error_code ec;
    for (const auto& [role, p] : paths) {
        for (const auto& f : std::filesystem::directory_iterator(repoPath / p, ec)) {
            auto uri = f.path().stem().string();
            if (std::find(uris.begin(), uris.end(), uri) == uris.end()) {
                members_.emplace_back(ConversationMember {uri, role});
                uris.emplace_back(uri);
            }
        }
    }

    if (mode() == ConversationMode::ONE_TO_ONE) {
        for (const auto& member : getInitialMembers()) {
            if (std::find(uris.begin(), uris.end(), member) == uris.end()) {
                // If member is in the initial commit, but not in invited, this means that user left.
                members_.emplace_back(ConversationMember {member, MemberRole::LEFT});
            }
        }
    }
    saveMembers();
}

std::optional<std::map<std::string, std::string>>
ConversationRepository::Impl::convCommitToMap(const ConversationCommit& commit) const
{
    if (commit.authorId.empty()) {
        JAMI_ERROR("[Account {}] [Conversation {}] Invalid author ID for commit {}", accountId_, id_, commit.id);
        return std::nullopt;
    }
    std::string parents;
    auto parentsSize = commit.parents.size();
    for (std::size_t i = 0; i < parentsSize; ++i) {
        parents += commit.parents[i];
        if (i != parentsSize - 1)
            parents += ",";
    }
    std::string type {};
    if (parentsSize > 1)
        type = CommitType::MERGE;
    std::string body {};
    std::map<std::string, std::string> message;
    if (type.empty()) {
        Json::Value cm = commit.commitMsg.toJson();
        for (auto const& id : cm.getMemberNames()) {
            if (id == CommitKey::TYPE) {
                type = cm[id].asString();
                continue;
            }
            message.insert({id, cm[id].asString()});
        }
    }
    if (type.empty()) {
        return std::nullopt;
    } else if (type == CommitType::DATA_TRANSFER) {
        // Avoid the client to do the concatenation
        auto tid = message[CommitKey::TID];
        if (not tid.empty()) {
            message["fileId"] = getFileId(commit.id, tid, message[CommitKey::DISPLAY_NAME]);
        } else {
            message["fileId"] = "";
        }
    }
    message["id"] = commit.id;
    message["parents"] = parents;
    message["linearizedParent"] = commit.linearized_parent;
    message["author"] = commit.authorId;
    message["type"] = type;
    message["timestamp"] = std::to_string(commit.timestamp);

    return message;
}

std::string
ConversationRepository::Impl::diffStats(const GitDiff& diff) const
{
    git_diff_stats* stats_ptr = nullptr;
    if (git_diff_get_stats(&stats_ptr, diff.get()) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to get diff stats", accountId_, id_);
        return {};
    }
    GitDiffStats stats {stats_ptr};

    git_diff_stats_format_t format = GIT_DIFF_STATS_FULL;
    git_buf statsBuf = {};
    if (git_diff_stats_to_buf(&statsBuf, stats.get(), format, 80) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to format diff stats", accountId_, id_);
        return {};
    }

    auto res = std::string(statsBuf.ptr, statsBuf.ptr + statsBuf.size);
    git_buf_dispose(&statsBuf);
    return res;
}

ConversationCommit
ConversationRepository::Impl::parseCommit(git_repository* repo, const git_commit* commit) const
{
    git_oid oid;
    git_oid_cpy(&oid, git_commit_id(commit));

    ConversationCommit convCommit;
    convCommit.id = git_oid_tostr_s(&oid);
    const char* commitMsgStr = git_commit_message(commit);
    auto commitMsg = CommitMessage::fromString(commitMsgStr);
    if (commitMsg) {
        convCommit.commitMsg = *commitMsg;
    } else {
        JAMI_WARNING("[Account {}] [Conversation {}] Unable to parse commit message for commit {}: '{}'",
                     accountId_,
                     id_,
                     convCommit.id,
                     commitMsgStr);
    }
    convCommit.timestamp = git_commit_time(commit);

    const git_signature* sig = git_commit_author(commit);
    GitAuthor author;
    author.name = sig->name;
    author.email = sig->email;
    convCommit.author = std::move(author);

    std::vector<std::string> parents;
    auto parentsCount = git_commit_parentcount(commit);
    for (unsigned int p = 0; p < parentsCount; ++p) {
        if (const git_oid* pid = git_commit_parent_id(commit, p)) {
            parents.emplace_back(git_oid_tostr_s(pid));
        }
    }
    convCommit.parents = std::move(parents);
    convCommit.authorId = uriFromDevice(convCommit.author.email, convCommit.id);
    // A member leaving removes its own device certificate: look it up before the commit.
    if (convCommit.authorId.empty() && convCommit.parents.size() == 1)
        convCommit.authorId = uriFromDevice(convCommit.author.email, convCommit.parents.front());

    git_buf signature = {}, signed_data = {};
    if (git_commit_extract_signature(&signature, &signed_data, repo, &oid, "signature") < 0) {
        JAMI_WARNING("[Account {}] [Conversation {}] Unable to extract signature for commit {}",
                     accountId_,
                     id_,
                     convCommit.id);
    } else {
        convCommit.signature = base64::decode(std::string_view(signature.ptr, signature.size));
        convCommit.signed_content = std::vector<uint8_t>(signed_data.ptr, signed_data.ptr + signed_data.size);
    }
    git_buf_dispose(&signature);
    git_buf_dispose(&signed_data);

    return convCommit;
}

//////////////////////////////////

// Transient conversation artifacts (clone staging areas and the backups taken
// before a clone is swapped into place) live here rather than in `conversations`,
// so that the conversation loader never sees a directory whose name is not a
// conversation id. It is a sibling of `conversations` so moves between the two
// stay on one filesystem, and therefore atomic.
static std::filesystem::path
conversationsStagingPath(const std::string& accountId)
{
    return fileutils::get_data_dir() / accountId / "conversations.staging";
}

bool
ConversationRepository::isValidConversationId(std::string_view id) noexcept
{
    // git SHA-1 object id, as printed by git_oid_tostr_s()
    constexpr size_t SHA1_HEX_SIZE = 40;
    if (id.size() != SHA1_HEX_SIZE)
        return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::unique_ptr<ConversationRepository>
ConversationRepository::createConversation(const std::shared_ptr<JamiAccount>& account,
                                           ConversationMode mode,
                                           const std::string& otherMember)
{
    return createRepository(account, mode, otherMember, CommitMessage::initial(mode, otherMember));
}

std::unique_ptr<ConversationRepository>
ConversationRepository::createDocument(const std::shared_ptr<JamiAccount>& account,
                                       const std::string& parentConversationId,
                                       const std::string& mimeType)
{
    return createRepository(account,
                            ConversationMode::DOCUMENT,
                            "",
                            CommitMessage::initialDocument(parentConversationId, mimeType));
}

std::unique_ptr<ConversationRepository>
ConversationRepository::createRepository(const std::shared_ptr<JamiAccount>& account,
                                         ConversationMode mode,
                                         const std::string& otherMember,
                                         const CommitMessage& initialMessage)
{
    // Create temporary directory because we are unable to know the first hash for now.
    // It is staged outside of `conversations` so that the conversation loader never
    // sees a directory whose name is not a conversation id.
    std::uniform_int_distribution<uint64_t> dist;
    auto conversationsPath = fileutils::get_data_dir() / account->getAccountID() / "conversations";
    dhtnet::fileutils::check_dir(conversationsPath);
    auto stagingPath = conversationsStagingPath(account->getAccountID());
    dhtnet::fileutils::check_dir(stagingPath);
    auto tmpPath = stagingPath / std::to_string(dist(account->rand));
    if (std::filesystem::is_directory(tmpPath)) {
        JAMI_ERROR("{} already exists. Abort create conversations", tmpPath);
        return {};
    }
    if (!dhtnet::fileutils::recursive_mkdir(tmpPath, 0700)) {
        JAMI_ERROR("An error occurred when creating {}. Abort create conversations.", tmpPath);
        return {};
    }
    auto repo = create_empty_repository(tmpPath.string());
    if (!repo) {
        return {};
    }

    // Add initial files
    if (!add_initial_files(repo, account, mode, otherMember)) {
        JAMI_ERROR("An error occurred while adding the initial files.");
        dhtnet::fileutils::removeAll(tmpPath, true);
        return {};
    }

    // Commit changes
    auto id = initial_commit(repo, account, initialMessage);
    if (id.empty()) {
        JAMI_ERROR("Unable to create initial commit in {}", tmpPath);
        dhtnet::fileutils::removeAll(tmpPath, true);
        return {};
    }

    // Move to wanted directory
    auto newPath = conversationsPath / id;
    std::error_code ec;
    std::filesystem::rename(tmpPath, newPath, ec);
    if (ec) {
        JAMI_ERROR("Unable to move {} in {}: {}", tmpPath, newPath, ec.message());
        dhtnet::fileutils::removeAll(tmpPath, true);
        return {};
    }

    JAMI_LOG("New conversation initialized in {}", newPath);

    return std::make_unique<ConversationRepository>(account, id);
}

std::pair<std::unique_ptr<ConversationRepository>, std::vector<ConversationCommit>>
ConversationRepository::cloneConversation(const std::shared_ptr<JamiAccount>& account,
                                          const std::string& deviceId,
                                          const std::string& conversationId)
{
    // The id becomes a directory name that is swapped, backed up and erased below:
    // never let anything but a commit hash reach the filesystem.
    if (!isValidConversationId(conversationId)) {
        JAMI_ERROR("[Account {}] Clone conversation with invalid conversationId '{}'",
                   account->getAccountID(),
                   conversationId);
        return {};
    }

    auto conversationsPath = fileutils::get_data_dir() / account->getAccountID() / "conversations";
    dhtnet::fileutils::check_dir(conversationsPath);
    auto path = conversationsPath / conversationId;
    // Clone into the staging directory and only atomically swap it into place
    // once the clone has succeeded and been validated. This guarantees that a
    // failing clone (network error, oversized pack, bad remote, failed commit
    // validation, ...) cannot destroy a pre-existing local conversation at
    // `path`. Staging is a sibling of `conversations` so the swap stays on one
    // filesystem while these transient directories remain invisible to the
    // conversation loader.
    auto stagingPath = conversationsStagingPath(account->getAccountID());
    dhtnet::fileutils::check_dir(stagingPath);
    const auto tmpClonePath = stagingPath / (conversationId + ".clone");
    const auto backupPath = stagingPath / (conversationId + ".bak");
    auto url = fmt::format("git://{}/{}", deviceId, conversationId);
#ifdef LIBJAMI_TEST
    if (FETCH_FROM_LOCAL_REPOS) {
        url = fmt::format("file://{}",
                          (fileutils::get_data_dir() / deviceId / "conversations" / conversationId).string());
    }
#endif

    // Scrub any leftover temp artifacts from a previous crashed attempt.
    // These paths are distinct from the real `path`, so this cannot touch
    // an in-use conversation.
    std::error_code ec;
    if (std::filesystem::exists(tmpClonePath, ec))
        dhtnet::fileutils::removeAll(tmpClonePath, true);
    if (std::filesystem::exists(backupPath, ec))
        dhtnet::fileutils::removeAll(backupPath, true);

    git_clone_options opts = GIT_CLONE_OPTIONS_INIT;
    opts.fetch_opts.follow_redirects = GIT_REMOTE_REDIRECT_NONE;
    opts.fetch_opts.callbacks.transfer_progress = [](const git_indexer_progress* stats, void*) {
        // If a pack is more than MAX_FETCH_SIZE, it's abnormal.
        if (stats->received_bytes > MAX_FETCH_SIZE) {
            JAMI_ERROR("Abort fetching repository, the fetch is too big: {} bytes ({}/{})",
                       stats->received_bytes,
                       stats->received_objects,
                       stats->total_objects);
            return -1;
        }
        return 0;
    };

    JAMI_DEBUG("[Account {}] [Conversation {}] Start clone of {:s} to {} (staging {})",
               account->getAccountID(),
               conversationId,
               url,
               path,
               tmpClonePath);
    git_repository* rep = nullptr;
    if (auto err = git_clone(&rep, url.c_str(), tmpClonePath.string().c_str(), &opts)) {
        if (const git_error* gerr = giterr_last())
            JAMI_ERROR("[Account {}] [Conversation {}] Error when retrieving remote conversation: {:s} {}",
                       account->getAccountID(),
                       conversationId,
                       gerr->message,
                       path);
        else
            JAMI_ERROR("[Account {}] [Conversation {}] Unknown error {:d} when retrieving remote conversation",
                       account->getAccountID(),
                       conversationId,
                       err);
        // Failed clone: scrub any partial staging dir and leave the
        // pre-existing conversation at `path` (if any) untouched.
        if (std::filesystem::exists(tmpClonePath, ec))
            dhtnet::fileutils::removeAll(tmpClonePath, true);
        return {};
    }
    git_repository_free(rep);

    // Clone succeeded in the staging location. Move any pre-existing
    // directory aside (as a backup we can roll back to) before swapping
    // the new contents into place.
    bool hadBackup = false;
    if (std::filesystem::exists(path, ec)) {
        JAMI_WARNING("[Account {}] [Conversation {}] Replacing pre-existing directory {}",
                     account->getAccountID(),
                     conversationId,
                     path);
        std::filesystem::rename(path, backupPath, ec);
        if (ec) {
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to move existing directory aside: {}. "
                       "Aborting clone to preserve existing data.",
                       account->getAccountID(),
                       conversationId,
                       ec.message());
            dhtnet::fileutils::removeAll(tmpClonePath, true);
            return {};
        }
        hadBackup = true;
    }
    std::filesystem::rename(tmpClonePath, path, ec);
    if (ec) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to move cloned directory into place: {}",
                   account->getAccountID(),
                   conversationId,
                   ec.message());
        dhtnet::fileutils::removeAll(tmpClonePath, true);
        if (hadBackup) {
            std::error_code restoreEc;
            std::filesystem::rename(backupPath, path, restoreEc);
            if (restoreEc)
                JAMI_ERROR("[Account {}] [Conversation {}] Unable to restore backup: {}",
                           account->getAccountID(),
                           conversationId,
                           restoreEc.message());
        }
        return {};
    }

    auto repo = std::make_unique<ConversationRepository>(account, conversationId);
    repo->pinCertificates(true); // need to load certificates to validate unknown members
    auto [commitsToValidate, valid] = repo->validClone();
    if (!valid) {
        // Invalid clone: erase it and, if we had a previous valid
        // conversation, restore it so the caller sees a rollback rather
        // than data loss.
        repo->erase();
        repo.reset();
        if (hadBackup) {
            std::error_code restoreEc;
            std::filesystem::rename(backupPath, path, restoreEc);
            if (restoreEc)
                JAMI_ERROR("[Account {}] [Conversation {}] Unable to restore previous data: {}",
                           account->getAccountID(),
                           conversationId,
                           restoreEc.message());
        }
        JAMI_ERROR("[Account {}] [Conversation {}] An error occurred while validating remote conversation.",
                   account->getAccountID(),
                   conversationId);
        // Distinguish this permanent failure from transient (network) errors,
        // which return an empty result: the remote history is immutable, so
        // retrying the clone would re-download the same malformed repository.
        throw InvalidRepositoryError("Remote conversation failed validation");
    }

    // Success: discard the backup.
    if (hadBackup && std::filesystem::exists(backupPath, ec))
        dhtnet::fileutils::removeAll(backupPath, true);

    JAMI_LOG("[Account {}] [Conversation {}] New conversation cloned in {}",
             account->getAccountID(),
             conversationId,
             path);
    return {std::move(repo), std::move(commitsToValidate)};
}

bool
ConversationRepository::Impl::validCommits(const std::vector<ConversationCommit>& commitsToValidate) const
{
    auto repo = repository();

    for (const auto& commit : commitsToValidate) {
        auto userDevice = commit.author.email;
        auto validUserAtCommit = commit.id;

        git_oid oid;
        git_commit* commit_ptr = nullptr;
        if (git_oid_fromstr(&oid, validUserAtCommit.c_str()) < 0
            || git_commit_lookup(&commit_ptr, repo.get(), &oid) < 0) {
            JAMI_WARNING("Failed to look up commit {}", validUserAtCommit.c_str());
        }
        GitBuf sig(new git_buf {});
        GitBuf sig_data(new git_buf {});

        // Extract the signature block and signature content from the commit
        int sig_extract_res = git_commit_extract_signature(sig.get(), sig_data.get(), repo.get(), &oid, "signature");
        if (sig_extract_res != 0) {
            switch (sig_extract_res) {
            case GIT_ERROR_INVALID:
                JAMI_ERROR("Error, the commit ID ({}) does not correspond to a commit.", validUserAtCommit);
                break;
            case GIT_ERROR_OBJECT:
                JAMI_ERROR("Error, the commit ID ({}) does not have a signature.", validUserAtCommit);
                break;
            default:
                JAMI_ERROR("An unknown error occurred while extracting signature for commit ID {}.", validUserAtCommit);
                break;
            }
            emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                         id_,
                                                                         EVALIDFETCH,
                                                                         "Malformed commit");
            return false;
        }

        if (commit.parents.size() == 0) {
            if (!checkInitialCommit(userDevice, commit.id, commit.commitMsg)) {
                JAMI_WARNING("[Account {}] [Conversation {}] Malformed initial commit {}. Please "
                             "ensure that you are using the latest "
                             "version of Jami, or that one of your contacts is not performing any "
                             "unwanted actions.",
                             accountId_,
                             id_,
                             commit.id);
                emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                             id_,
                                                                             EVALIDFETCH,
                                                                             "Malformed initial commit");
                return false;
            }
            // The initial commit MUST be signed by the device that claims to create the conversation
            if (!isValidUserAtCommit(userDevice, validUserAtCommit, *sig, *sig_data)) {
                JAMI_WARNING("[Account {}] [Conversation {}] Initial commit {} not signed by its author. Please "
                             "ensure that you are using the latest version of Jami, or that one of your "
                             "contacts is not performing any unwanted actions.",
                             accountId_,
                             id_,
                             commit.id);
                emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                             id_,
                                                                             EVALIDFETCH,
                                                                             "Invalid user");
                return false;
            }
        } else if (commit.parents.size() == 1) {
            std::string type = commit.commitMsg.type;
            if (type.empty()) {
                emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                             id_,
                                                                             EVALIDFETCH,
                                                                             "Malformed commit (empty type)");
                return false;
            }

            if (!isAuthorizedRemoteCommit(userDevice, commit)) {
                JAMI_WARNING("[Account {}] [Conversation {}] Unauthorized {} commit {}. Please ensure that you "
                             "are using the latest version of Jami, or that one of your contacts is not "
                             "performing any unwanted actions.",
                             accountId_,
                             id_,
                             type,
                             commit.id);
                emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                             id_,
                                                                             EVALIDFETCH,
                                                                             "Unauthorized commit");
                return false;
            }

            if (type == CommitType::VOTE) {
                // Check that vote is valid
                if (!checkVote(userDevice, commit.id, commit.parents[0], commit.commitMsg)) {
                    JAMI_WARNING("[Account {}] [Conversation {}] Malformed vote commit {}. Please "
                                 "ensure that you are using the latest "
                                 "version of Jami, or that one of your contacts is not performing "
                                 "any unwanted actions.",
                                 accountId_,
                                 id_,
                                 commit.id);

                    emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                 id_,
                                                                                 EVALIDFETCH,
                                                                                 "Malformed vote");
                    return false;
                }
            } else if (type == CommitType::MEMBER) {
                std::string action = commit.commitMsg.action;
                std::string uriMember = commit.commitMsg.uri;

                dht::InfoHash h(uriMember);
                if (not h) {
                    JAMI_WARNING("[Account {}] [Conversation {}] Commit {} with invalid member URI {}. Please ensure "
                                 "that you are using the latest version of Jami, or that one of your contacts is not "
                                 "performing any unwanted actions.",
                                 accountId_,
                                 id_,
                                 commit.id,
                                 uriMember);

                    emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                 id_,
                                                                                 EVALIDFETCH,
                                                                                 "Invalid member URI");
                    return false;
                }
                if (action == CommitAction::ADD) {
                    if (!checkValidAdd(userDevice, uriMember, commit.id, commit.parents[0])) {
                        JAMI_WARNING("[Account {}] [Conversation {}] Malformed add commit {}. Please ensure that you "
                                     "are using the latest version of Jami, or that one of your contacts is not "
                                     "performing any unwanted actions.",
                                     accountId_,
                                     id_,
                                     commit.id);

                        emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                     id_,
                                                                                     EVALIDFETCH,
                                                                                     "Malformed add member commit");
                        return false;
                    }
                } else if (action == CommitAction::JOIN) {
                    if (!checkValidJoins(userDevice, uriMember, commit.id, commit.parents[0])) {
                        JAMI_WARNING("[Account {}] [Conversation {}] Malformed joins commit {}. "
                                     "Please ensure that you are using the latest "
                                     "version of Jami, or that one of your contacts is not "
                                     "performing any unwanted actions.",
                                     accountId_,
                                     id_,
                                     commit.id);

                        emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                     id_,
                                                                                     EVALIDFETCH,
                                                                                     "Malformed join member commit");
                        return false;
                    }
                } else if (action == CommitAction::REMOVE) {
                    // In this case, we remove the user. So if self, the user will not be
                    // valid for this commit. Check previous commit
                    validUserAtCommit = commit.parents[0];
                    if (!checkValidRemove(userDevice, uriMember, commit.id, commit.parents[0])) {
                        JAMI_WARNING("[Account {}] [Conversation {}] Malformed removes commit {}. "
                                     "Please ensure that you are using the latest "
                                     "version of Jami, or that one of your contacts is not "
                                     "performing any unwanted actions.",
                                     accountId_,
                                     id_,
                                     commit.id);

                        emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                     id_,
                                                                                     EVALIDFETCH,
                                                                                     "Malformed remove member commit");
                        return false;
                    }
                } else if (action == CommitAction::BAN || action == CommitAction::UNBAN) {
                    // Note device.size() == "member".size()
                    if (!checkValidVoteResolution(userDevice, uriMember, commit.id, commit.parents[0], action)) {
                        JAMI_WARNING("[Account {}] [Conversation {}] Malformed removes commit {}. "
                                     "Please ensure that you are using the latest "
                                     "version of Jami, or that one of your contacts is not "
                                     "performing any unwanted actions.",
                                     accountId_,
                                     id_,
                                     commit.id);

                        emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                     id_,
                                                                                     EVALIDFETCH,
                                                                                     "Malformed ban member commit");
                        return false;
                    }
                } else if (action == CommitAction::PROMOTE || action == CommitAction::DEMOTE) {
                    if (!checkValidRoleChange(userDevice, uriMember, commit.id, commit.parents[0], action)) {
                        JAMI_WARNING("[Account {}] [Conversation {}] Malformed role change commit {}. "
                                     "Please ensure that you are using the latest "
                                     "version of Jami, or that one of your contacts is not "
                                     "performing any unwanted actions.",
                                     accountId_,
                                     id_,
                                     commit.id);

                        emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                     id_,
                                                                                     EVALIDFETCH,
                                                                                     "Malformed role change commit");
                        return false;
                    }
                } else {
                    JAMI_WARNING("[Account {}] [Conversation {}] Malformed member commit {} with "
                                 "action {}. Please ensure that you are using the latest "
                                 "version of Jami, or that one of your contacts is not performing "
                                 "any unwanted actions.",
                                 accountId_,
                                 id_,
                                 commit.id,
                                 action);

                    emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                 id_,
                                                                                 EVALIDFETCH,
                                                                                 "Malformed member commit");
                    return false;
                }
            } else if (type == CommitType::UPDATE_PROFILE) {
                if (!checkValidProfileUpdate(userDevice, commit.id, commit.parents[0])) {
                    JAMI_WARNING("[Account {}] [Conversation {}] Malformed profile updates commit "
                                 "{}. Please ensure that you are using the latest "
                                 "version of Jami, or that one of your contacts is not performing "
                                 "any unwanted actions.",
                                 accountId_,
                                 id_,
                                 commit.id);

                    emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                 id_,
                                                                                 EVALIDFETCH,
                                                                                 "Malformed profile updates commit");
                    return false;
                }
            } else if (type == CommitType::POLICY) {
                auto valid = commit.commitMsg.action == CommitAction::APPROVAL
                             && checkValidApprovalChange(userDevice,
                                                         commit.id,
                                                         commit.parents[0],
                                                         commit.commitMsg.threshold);
                if (!valid) {
                    JAMI_WARNING("[Account {}] [Conversation {}] Malformed policy commit {}. "
                                 "Please ensure that you are using the latest "
                                 "version of Jami, or that one of your contacts is not performing "
                                 "any unwanted actions.",
                                 accountId_,
                                 id_,
                                 commit.id);

                    emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                 id_,
                                                                                 EVALIDFETCH,
                                                                                 "Malformed policy commit");
                    return false;
                }
            } else if (type == CommitType::CHECKPOINT) {
                if (!checkValidCheckpoint(userDevice, commit.id, commit.parents[0])) {
                    JAMI_WARNING("[Account {}] [Conversation {}] Malformed checkpoint commit {}. "
                                 "Please ensure that you are using the latest "
                                 "version of Jami, or that one of your contacts is not performing "
                                 "any unwanted actions.",
                                 accountId_,
                                 id_,
                                 commit.id);

                    emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                 id_,
                                                                                 EVALIDFETCH,
                                                                                 "Malformed checkpoint commit");
                    return false;
                }
            } else {
                // Note: accept all mimetype here, as we can have new mimetypes
                // Just avoid to add weird files
                // Check that no weird file is added outside device cert nor removed
                if (!checkValidUserDiff(userDevice, commit.id, commit.parents[0])) {
                    JAMI_WARNING("[Account {}] [Conversation {}] Malformed {} commit {}. Please "
                                 "ensure that you are using the latest "
                                 "version of Jami, or that one of your contacts is not performing "
                                 "any unwanted actions.",
                                 accountId_,
                                 id_,
                                 type,
                                 commit.id);

                    emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                                 id_,
                                                                                 EVALIDFETCH,
                                                                                 "Malformed commit");
                    return false;
                }
            }
            // For all commits, check that the user is valid.
            // So, the user certificate MUST be in /members or /admins
            // and device cert MUST be in /devices
            if (!isValidUserAtCommit(userDevice, validUserAtCommit, *sig, *sig_data)) {
                JAMI_WARNING("[Account {}] [Conversation {}] Malformed commit {}. Please ensure "
                             "that you are using the latest "
                             "version of Jami, or that one of your contacts is not performing any "
                             "unwanted actions. {}",
                             accountId_,
                             id_,
                             validUserAtCommit,
                             commit.commitMsg.toString());
                emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                             id_,
                                                                             EVALIDFETCH,
                                                                             "Invalid user");
                return false;
            }
        } else {
            // For all commits, check that the user is valid.
            // So, the user certificate MUST be in /members or /admins
            // and device cert MUST be in /devices
            if (!isValidUserAtCommit(userDevice, validUserAtCommit, *sig, *sig_data)) {
                JAMI_WARNING("[Account {}] [Conversation {}] Malformed commit {}.Please ensure "
                             "that you are using the latest "
                             "version of Jami, or that one of your contacts is not performing any "
                             "unwanted actions. {}",
                             accountId_,
                             id_,
                             validUserAtCommit,
                             commit.commitMsg.toString());
                emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                             id_,
                                                                             EVALIDFETCH,
                                                                             "Malformed commit");
                return false;
            }

            if (!checkValidMergeCommit(commit.id, commit.parents)) {
                JAMI_WARNING("[Account {}] [Conversation {}] Malformed merge commit {}. Please "
                             "ensure that you are using the latest "
                             "version of Jami, or that one of your contacts is not performing "
                             "any unwanted actions.",
                             accountId_,
                             id_,
                             commit.id);

                emitSignal<libjami::ConversationSignal::OnConversationError>(accountId_,
                                                                             id_,
                                                                             EVALIDFETCH,
                                                                             "Malformed merge commit");
                return false;
            }
        }
        JAMI_DEBUG("[Account {}] [Conversation {}] Validate commit {}", accountId_, id_, commit.id);
    }
    return true;
}

/////////////////////////////////////////////////////////////////////////////////

ConversationRepository::ConversationRepository(const std::shared_ptr<JamiAccount>& account, const std::string& id)
    : pimpl_ {new Impl {account, id}}
{}

ConversationRepository::~ConversationRepository() = default;

const std::string&
ConversationRepository::id() const
{
    return pimpl_->id_;
}

std::string
ConversationRepository::addMember(const std::string& uri)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    if (!pimpl_->hasLocalPermission(Permission::AddMember))
        return {};
    auto repo = pimpl_->repository();
    if (not repo)
        return {};

    // First, we need to add the member file to the repository if not present
    std::filesystem::path repoPath = git_repository_workdir(repo.get());

    auto crt = fmt::format("{}.crt", uri);
    auto adminFile = repoPath / MemberPath::ADMINS / crt;
    auto memberFile = repoPath / MemberPath::MEMBERS / crt;
    if (std::filesystem::is_regular_file(adminFile) || std::filesystem::is_regular_file(memberFile)) {
        JAMI_WARNING("Peer {} is already a member", uri);
        return {};
    }

    std::filesystem::path invitedPath = repoPath / MemberPath::INVITED;
    if (!dhtnet::fileutils::recursive_mkdir(invitedPath, 0700)) {
        JAMI_ERROR("Error when creating {}.", invitedPath);
        return {};
    }
    std::filesystem::path devicePath = invitedPath / uri;
    if (std::filesystem::is_regular_file(devicePath)) {
        JAMI_WARNING("Member {} already present!", uri);
        return {};
    }

    std::ofstream file(devicePath, std::ios::trunc | std::ios::binary);
    if (!file.is_open()) {
        JAMI_ERROR("Unable to write data to {}", devicePath);
        return {};
    }
    std::string path = "invited/" + uri;
    if (!pimpl_->add(path))
        return {};

    auto message = CommitMessage::member(CommitAction::ADD, uri);
    auto commitId = pimpl_->commit(message.toString());
    if (commitId.empty()) {
        JAMI_ERROR("Unable to commit addition of member {}", uri);
        return {};
    }

    std::lock_guard lk(pimpl_->membersMtx_);
    pimpl_->members_.emplace_back(ConversationMember {uri, MemberRole::INVITED});
    pimpl_->saveMembers();
    return commitId;
}

void
ConversationRepository::onMembersChanged(OnMembersChanged&& cb)
{
    pimpl_->onMembersChanged_ = std::move(cb);
}

std::string
ConversationRepository::amend(const std::string& id, const std::string& msg)
{
    GitSignature sig = pimpl_->signature();
    if (!sig)
        return {};

    git_oid tree_id, commit_id;
    git_commit* commit_ptr = nullptr;
    auto repo = pimpl_->repository();
    if (!repo || git_oid_fromstr(&tree_id, id.c_str()) < 0 || git_commit_lookup(&commit_ptr, repo.get(), &tree_id) < 0) {
        GitCommit commit {commit_ptr};
        JAMI_WARNING("Failed to look up commit {}", id);
        return {};
    }
    GitCommit commit {commit_ptr};

    if (git_commit_amend(&commit_id, commit.get(), nullptr, sig.get(), sig.get(), nullptr, msg.c_str(), nullptr) < 0) {
        if (const git_error* err = giterr_last())
            JAMI_ERROR("Unable to amend commit: {}", err->message);
        return {};
    }

    // Move commit to main branch
    git_reference* ref_ptr = nullptr;
    if (git_reference_create(&ref_ptr, repo.get(), "refs/heads/main", &commit_id, true, nullptr) < 0) {
        if (const git_error* err = giterr_last()) {
            JAMI_ERROR("Unable to move commit to main: {}", err->message);
            emitSignal<libjami::ConversationSignal::OnConversationError>(pimpl_->accountId_,
                                                                         pimpl_->id_,
                                                                         ECOMMIT,
                                                                         err->message);
        }
        return {};
    }
    git_reference_free(ref_ptr);

    auto commit_str = git_oid_tostr_s(&commit_id);
    if (commit_str) {
        JAMI_DEBUG("Commit {} amended (new ID: {})", id, commit_str);
        return commit_str;
    }
    return {};
}

bool
ConversationRepository::fetch(const std::string& remoteDeviceId)
{
    git_fetch_options fetch_opts;
    git_fetch_options_init(&fetch_opts, GIT_FETCH_OPTIONS_VERSION);
    fetch_opts.follow_redirects = GIT_REMOTE_REDIRECT_NONE;
    // We read the fetched branch through refs/remotes/<device> and never through
    // FETCH_HEAD. Writing it would only add a repository-wide lock file that two
    // fetches on the same conversation would fight over.
    fetch_opts.update_fetchhead = 0;

    // Assert that repository exists
    auto repo = pimpl_->repository();
    if (!repo)
        return false;

    // Everything up to here touches state the other operations also touch:
    // resetHard() must not run while a commit is staging files, and creating the
    // remote rewrites .git/config, which is repository-wide. None of it waits on
    // the network, so the lock is held only for as long as local work takes.
    git_remote* remote_ptr = nullptr;
    {
        std::lock_guard lkOp(pimpl_->opMtx_);
        pimpl_->resetHard();
        auto res = git_remote_lookup(&remote_ptr, repo.get(), remoteDeviceId.c_str());
        if (res != 0) {
            if (res != GIT_ENOTFOUND) {
                JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up for remote {}",
                           pimpl_->accountId_,
                           pimpl_->id_,
                           remoteDeviceId);
                return false;
            }
            std::string channelName = fmt::format("git://{}/{}", remoteDeviceId, pimpl_->id_);
#ifdef LIBJAMI_TEST
            if (FETCH_FROM_LOCAL_REPOS) {
                channelName = fmt::format("file://{}",
                                          (fileutils::get_data_dir() / remoteDeviceId / "conversations" / pimpl_->id_)
                                              .string());
            }
#endif
            if (git_remote_create(&remote_ptr, repo.get(), remoteDeviceId.c_str(), channelName.c_str()) < 0) {
                JAMI_ERROR("[Account {}] [Conversation {}] Unable to create remote for repository",
                           pimpl_->accountId_,
                           pimpl_->id_);
                return false;
            }
        }
    }
    GitRemote remote {remote_ptr};

    // From here on the fetch waits on the peer, and it does so without opMtx_.
    // What it writes - the object database and refs/remotes/<device> - is either
    // append-only or private to this device, so a message being committed
    // meanwhile no longer has to wait for a peer that has gone quiet.
    //
    // Two fetches for the same device would still contend on that ref, so this
    // relies on there being at most one at a time. Conversation::pull() is the
    // only caller and guarantees it: fetchingRemotes_ is keyed by device and is
    // itself the in-flight marker, a worker is spawned only when the entry did
    // not already exist, and the entry is erased only by that worker as it
    // exits, all under pullcbsMtx_. Further requests for a device already being
    // fetched are queued behind it rather than starting a second fetch.
    fetch_opts.callbacks.transfer_progress = [](const git_indexer_progress* stats, void*) {
        // Uncomment to get advancment
        // if (stats->received_objects % 500 == 0 || stats->received_objects == stats->total_objects)
        //     JAMI_DEBUG("{}/{} {}kb", stats->received_objects, stats->total_objects,
        //     stats->received_bytes/1024);
        // If a pack is more than 256Mb, it's anormal.
        if (stats->received_bytes > MAX_FETCH_SIZE) {
            JAMI_ERROR("Abort fetching repository, the fetch is too big: {} bytes ({}/{})",
                       stats->received_bytes,
                       stats->received_objects,
                       stats->total_objects);
            return -1;
        }
        return 0;
    };
    if (git_remote_fetch(remote.get(), nullptr, &fetch_opts, "fetch") < 0) {
        const git_error* err = giterr_last();
        if (err) {
            JAMI_WARNING("[Account {}] [Conversation {}] Unable to fetch remote repository: {:s}",
                         pimpl_->accountId_,
                         pimpl_->id_,
                         err->message);
        }
        return false;
    }
    if (git_remote_stats(remote.get())->received_objects > 0)
        pimpl_->packFetched_ = true;

    return true;
}

namespace {

struct PackFile
{
    std::filesystem::path idx;
    std::uintmax_t size;
};

std::vector<PackFile>
listPacks(const std::filesystem::path& packDir)
{
    std::vector<PackFile> packs;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(packDir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& idx = it->path();
        if (idx.extension() != ".idx")
            continue;
        std::error_code packEc, keepEc;
        auto size = std::filesystem::file_size(std::filesystem::path(idx).replace_extension(".pack"), packEc);
        // Like git, leave alone the packs that come with a .keep file
        if (!packEc && !std::filesystem::exists(std::filesystem::path(idx).replace_extension(".keep"), keepEc))
            packs.push_back({idx, size});
    }
    return packs;
}

/**
 * The packs to merge, as git repack --geometric=2 picks them: those that do
 * not already form a progression where each pack is at least twice as big as
 * the previous one. A big pack is thus rewritten only once the small ones add
 * up to half of it. Enough are picked to get back to maxPacks in any case.
 */
std::vector<PackFile>
packsToMerge(std::vector<PackFile> packs, std::size_t maxPacks)
{
    if (packs.size() < 2)
        return {};
    std::sort(packs.begin(), packs.end(), [](const auto& a, const auto& b) { return a.size < b.size; });
    auto i = packs.size() - 1;
    while (i > 0 && packs[i].size >= 2 * packs[i - 1].size)
        --i;
    std::size_t split = i ? i + 1 : 0;
    std::uintmax_t total = 0;
    for (std::size_t j = 0; j < split; ++j)
        total += packs[j].size;
    while (split < packs.size() && packs[split].size < 2 * total)
        total += packs[split++].size;
    if (packs.size() > maxPacks)
        split = std::max(split, packs.size() - maxPacks + 1);
    packs.resize(split);
    return packs;
}

/**
 * Write every object of the packs, reachable or not, into a single new pack.
 * @return the name of the new pack, empty on failure
 */
std::string
writeMergedPack(const std::filesystem::path& packDir, const std::vector<PackFile>& packs)
{
    // An object database made of these packs only, so that looking an object
    // up does not go through all the packs of the repository
    git_odb* odb_ptr = nullptr;
    if (git_odb_new(&odb_ptr) < 0)
        return {};
    GitOdb odb {odb_ptr};
    for (const auto& pack : packs) {
        git_odb_backend* backend = nullptr;
        if (git_odb_backend_one_pack(&backend, pack.idx.string().c_str()) < 0)
            return {};
        if (git_odb_add_backend(odb.get(), backend, 1) < 0) {
            backend->free(backend);
            return {};
        }
    }
    git_repository* repo_ptr = nullptr;
    if (git_repository_wrap_odb(&repo_ptr, odb.get()) < 0)
        return {};
    GitRepository repo {repo_ptr};
    git_packbuilder* pb_ptr = nullptr;
    if (git_packbuilder_new(&pb_ptr, repo.get()) < 0)
        return {};
    GitPackBuilder pb {pb_ptr};
    auto insert = [](const git_oid* id, void* pb) {
        return git_packbuilder_insert(static_cast<git_packbuilder*>(pb), id, nullptr);
    };
    // Jami enables GIT_OPT_ENABLE_FSYNC_GITDIR, so git_packbuilder_write()
    // syncs the new pack, its index and their directory before it returns:
    // the merged packs are only removed once their objects are safe on disk.
    if (git_odb_foreach(odb.get(), insert, pb.get()) < 0
        || git_packbuilder_write(pb.get(), packDir.string().c_str(), 0, nullptr, nullptr) < 0)
        return {};
    return fmt::format("pack-{}", git_packbuilder_name(pb.get()));
}

void
removePack(const std::filesystem::path& idx)
{
    std::error_code ec;
    // Like git, remove the pack first: should that fail, it remains usable
    if (!std::filesystem::remove(std::filesystem::path(idx).replace_extension(".pack"), ec) && ec) {
        JAMI_WARNING("Unable to remove {}: {}", idx.string(), ec.message());
        return;
    }
    for (auto ext : {".idx", ".rev", ".bitmap", ".mtimes", ".promisor"})
        std::filesystem::remove(std::filesystem::path(idx).replace_extension(ext), ec);
}

// The directory that holds the packs of the repository at path, empty on failure
std::filesystem::path
packDirectory(const std::filesystem::path& path)
{
    git_repository* repo_ptr = nullptr;
    if (git_repository_open(&repo_ptr, path.string().c_str()) < 0)
        return {};
    GitRepository repo {repo_ptr};
    git_buf objects = {};
    if (git_repository_item_path(&objects, repo.get(), GIT_REPOSITORY_ITEM_OBJECTS) < 0)
        return {};
    auto packDir = std::filesystem::path(std::string(objects.ptr, objects.size)) / "pack";
    git_buf_dispose(&objects);
    return packDir;
}

/**
 * Merge the packs into new ones, REPACK_BATCH at most into each, then remove
 * them. Readers that still list a removed pack find its objects in the new
 * one: libgit2 rescans the directory when an object is missing.
 * @param removed   incremented by the number of packs removed
 * @return false if a merge failed
 */
bool
mergeInBatches(const std::filesystem::path& packDir, const std::vector<PackFile>& packs, std::size_t& removed)
{
    auto batches = (packs.size() + REPACK_BATCH - 1) / REPACK_BATCH;
    for (std::size_t b = 0; b < batches; ++b) {
        std::vector<PackFile> batch(packs.begin() + b * packs.size() / batches,
                                    packs.begin() + (b + 1) * packs.size() / batches);
        if (batch.size() < 2)
            continue;
        auto name = writeMergedPack(packDir, batch);
        if (name.empty())
            return false;
        for (const auto& pack : batch) {
            if (pack.idx.stem() != name) {
                removePack(pack.idx);
                ++removed;
            }
        }
    }
    return true;
}

} // namespace

void
ConversationRepository::repack()
{
    // Fetches from several devices may end together
    std::unique_lock lk(pimpl_->repackMtx_, std::try_to_lock);
    // Only fetches add packs: without a new one, there is nothing to merge
    if (!lk.owns_lock() || !pimpl_->packFetched_.exchange(false))
        return;
    auto start = std::chrono::steady_clock::now();
    auto removed = repack(fileutils::get_data_dir() / pimpl_->accountId_ / "conversations" / pimpl_->id_, MAX_PACKS);
    if (removed)
        JAMI_LOG("[Account {}] [Conversation {}] Merged {} pack files in {} ms",
                 pimpl_->accountId_,
                 pimpl_->id_,
                 removed,
                 std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
}

std::size_t
ConversationRepository::repack(const std::filesystem::path& path, std::size_t maxPacks)
{
    auto packDir = packDirectory(path);
    if (packDir.empty())
        return 0;
    // Merging leaves a pack per batch, which may call for another round
    std::size_t removed = 0;
    for (auto round = 0; round < 8; ++round) {
        auto packs = listPacks(packDir);
        if (packs.size() <= maxPacks)
            break;
        auto before = removed;
        if (!mergeInBatches(packDir, packsToMerge(std::move(packs), maxPacks), removed)) {
            const git_error* err = git_error_last();
            JAMI_WARNING("Unable to merge the packs of {}: {}", path.string(), err ? err->message : "");
            break;
        }
        if (removed == before)
            break;
    }
    return removed;
}

std::vector<std::map<std::string, std::string>>
ConversationRepository::mergeHistory(const std::string& uri,
                                     std::function<void(const std::string&)>&& disconnectFromPeerCb)
{
    auto remoteHeadRes = remoteHead(uri);
    if (remoteHeadRes.empty()) {
        JAMI_WARNING("[Account {}] [Conversation {}] Unable to get HEAD of {}", pimpl_->accountId_, pimpl_->id_, uri);
        return {};
    }

    // Validate commit
    auto [newCommits, err] = validFetch(uri);
    if (newCommits.empty()) {
        if (err)
            JAMI_ERROR("[Account {}] [Conversation {}] Unable to validate history with {}",
                       pimpl_->accountId_,
                       pimpl_->id_,
                       uri);
        removeBranchWith(uri);
        return {};
    }

    // If validated, merge
    auto [ok, cid] = merge(remoteHeadRes);
    if (!ok) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to merge history with {}",
                   pimpl_->accountId_,
                   pimpl_->id_,
                   uri);
        removeBranchWith(uri);
        return {};
    }
    if (!cid.empty()) {
        // A merge commit was generated, should be added in new commits
        auto commit = getCommit(cid);
        if (commit != std::nullopt)
            newCommits.emplace_back(*commit);
    }

    JAMI_LOG("[Account {}] [Conversation {}] Successfully merged history with {}", pimpl_->accountId_, pimpl_->id_, uri);
    auto result = convCommitsToMap(newCommits);
    for (auto& commit : result) {
        auto it = commit.find(CommitKey::TYPE);
        if (it != commit.end() && it->second == CommitType::MEMBER) {
            refreshMembers();

            if (commit[CommitKey::ACTION] == CommitAction::BAN)
                disconnectFromPeerCb(commit[CommitKey::URI]);
        }
    }
    return result;
}

std::string
ConversationRepository::remoteHead(const std::string& remoteDeviceId, const std::string& branch) const
{
    git_remote* remote_ptr = nullptr;
    auto repo = pimpl_->repository();
    if (!repo || git_remote_lookup(&remote_ptr, repo.get(), remoteDeviceId.c_str()) < 0) {
        JAMI_WARNING("No remote found with ID: {}", remoteDeviceId);
        return {};
    }
    GitRemote remote {remote_ptr};

    git_reference* head_ref_ptr = nullptr;
    std::string remoteHead = "refs/remotes/" + remoteDeviceId + "/" + branch;
    git_oid commit_id;
    if (git_reference_name_to_id(&commit_id, repo.get(), remoteHead.c_str()) < 0) {
        const git_error* err = giterr_last();
        if (err)
            JAMI_ERROR("failed to look up {} ref: {}", remoteHead, err->message);
        return {};
    }
    GitReference head_ref {head_ref_ptr};

    auto commit_str = git_oid_tostr_s(&commit_id);
    if (!commit_str)
        return {};
    return commit_str;
}

void
ConversationRepository::Impl::addUserDevice()
{
    auto account = account_.lock();
    if (!account)
        return;

    // First, we need to add device file to the repository if not present
    auto repo = repository();
    if (!repo)
        return;
    // NOTE: libgit2 uses / for files
    std::string path = fmt::format("devices/{}.crt", deviceId_);
    std::filesystem::path devicePath = git_repository_workdir(repo.get()) + path;
    if (!std::filesystem::is_regular_file(devicePath)) {
        std::ofstream file(devicePath, std::ios::trunc | std::ios::binary);
        if (!file.is_open()) {
            JAMI_ERROR("Unable to write data to {}", devicePath);
            return;
        }
        auto cert = account->identity().second;
        auto deviceCert = cert->toString(false);
        file << deviceCert;
        file.close();

        if (!add(path))
            JAMI_WARNING("Unable to add file {}", devicePath);
    }
}

void
ConversationRepository::Impl::resetHard()
{
#ifdef LIBJAMI_TEST
    if (DISABLE_RESET)
        return;
#endif
    auto repo = repository();
    if (!repo)
        return;
    git_object* head_commit_obj = nullptr;
    auto error = git_revparse_single(&head_commit_obj, repo.get(), "HEAD");
    if (error < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to get HEAD commit: {}", accountId_, id_, error);
        return;
    }
    GitObject target {head_commit_obj};
    git_reset(repo.get(), head_commit_obj, GIT_RESET_HARD, nullptr);
}

std::string
ConversationRepository::commitMessage(const std::string& msg, bool verifyDevice)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    return pimpl_->commitMessage(msg, verifyDevice);
}

std::string
ConversationRepository::Impl::commitMessage(const std::string& msg, bool verifyDevice)
{
    addUserDevice();
    return commit(msg, verifyDevice);
}

std::vector<std::string>
ConversationRepository::commitMessages(const std::vector<std::string>& msgs)
{
    pimpl_->addUserDevice();
    std::vector<std::string> ret;
    ret.reserve(msgs.size());
    for (const auto& msg : msgs)
        ret.emplace_back(pimpl_->commit(msg));
    return ret;
}

std::vector<ConversationCommit>
ConversationRepository::log(const LogOptions& options) const
{
    return pimpl_->log(options);
}

void
ConversationRepository::log(PreConditionCb&& preCondition,
                            std::function<void(ConversationCommit&&)>&& emplaceCb,
                            PostConditionCb&& postCondition,
                            const std::string& from,
                            bool logIfNotFound) const
{
    pimpl_->forEachCommit(std::move(preCondition), std::move(emplaceCb), std::move(postCondition), from, logIfNotFound);
}

bool
ConversationRepository::hasCommit(const std::string& commitId) const
{
    return pimpl_->hasCommit(commitId);
}

std::optional<ConversationCommit>
ConversationRepository::getCommit(const std::string& commitId) const
{
    return pimpl_->getCommit(commitId);
}

std::pair<bool, std::string>
ConversationRepository::merge(const std::string& merge_id, bool force)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    // First, the repository must be in a clean state
    auto repo = pimpl_->repository();
    if (!repo) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to merge without repo", pimpl_->accountId_, pimpl_->id_);
        return {false, ""};
    }
    int state = git_repository_state(repo.get());
    if (state != GIT_REPOSITORY_STATE_NONE) {
        pimpl_->resetHard();
        int state = git_repository_state(repo.get());
        if (state != GIT_REPOSITORY_STATE_NONE) {
            JAMI_ERROR("[Account {}] [Conversation {}] Merge operation aborted: repository is in unexpected state {}",
                       pimpl_->accountId_,
                       pimpl_->id_,
                       state);
            return {false, ""};
        }
    }
    // Checkout main (to do a `git_merge branch`)
    if (git_repository_set_head(repo.get(), "refs/heads/main") < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Merge operation aborted: unable to checkout main branch",
                   pimpl_->accountId_,
                   pimpl_->id_);
        return {false, ""};
    }

    // Then check that merge_id exists
    git_oid commit_id;
    if (git_oid_fromstr(&commit_id, merge_id.c_str()) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Merge operation aborted: unable to look up commit {}",
                   pimpl_->accountId_,
                   pimpl_->id_,
                   merge_id);
        return {false, ""};
    }
    git_annotated_commit* annotated_ptr = nullptr;
    if (git_annotated_commit_lookup(&annotated_ptr, repo.get(), &commit_id) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Merge operation aborted: unable to look up commit {}",
                   pimpl_->accountId_,
                   pimpl_->id_,
                   merge_id);
        return {false, ""};
    }
    GitAnnotatedCommit annotated {annotated_ptr};

    // Now, we can analyze the type of merge required
    git_merge_analysis_t analysis;
    git_merge_preference_t preference;
    const git_annotated_commit* const_annotated = annotated.get();
    if (git_merge_analysis(&analysis, &preference, repo.get(), &const_annotated, 1) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Merge operation aborted: repository analysis failed",
                   pimpl_->accountId_,
                   pimpl_->id_);
        return {false, ""};
    }

    // Handle easy merges
    if (analysis & GIT_MERGE_ANALYSIS_UP_TO_DATE) {
        JAMI_LOG("Already up-to-date");
        return {true, ""};
    } else if (analysis & GIT_MERGE_ANALYSIS_UNBORN
               || (analysis & GIT_MERGE_ANALYSIS_FASTFORWARD && !(preference & GIT_MERGE_PREFERENCE_NO_FASTFORWARD))) {
        if (analysis & GIT_MERGE_ANALYSIS_UNBORN)
            JAMI_LOG("[Account {}] [Conversation {}] Merge analysis result: Unborn", pimpl_->accountId_, pimpl_->id_);
        else
            JAMI_LOG("[Account {}] [Conversation {}] Merge analysis result: Fast-forward",
                     pimpl_->accountId_,
                     pimpl_->id_);
        const auto* target_oid = git_annotated_commit_id(annotated.get());

        if (!pimpl_->mergeFastforward(target_oid, (analysis & GIT_MERGE_ANALYSIS_UNBORN))) {
            const git_error* err = giterr_last();
            if (err)
                JAMI_ERROR("[Account {}] [Conversation {}] Fast forward merge failed: {}",
                           pimpl_->accountId_,
                           pimpl_->id_,
                           err->message);
            return {false, ""};
        }
        return {true, ""}; // fast forward so no commit generated;
    }

    if (!pimpl_->validateDevice() && !force) {
        JAMI_ERROR("[Account {}] [Conversation {}] Invalid device. Not migrated?", pimpl_->accountId_, pimpl_->id_);
        return {false, ""};
    }

    // Else we want to check for conflicts
    git_oid head_commit_id;
    if (git_reference_name_to_id(&head_commit_id, repo.get(), "HEAD") < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to get reference for HEAD", pimpl_->accountId_, pimpl_->id_);
        return {false, ""};
    }

    git_commit* head_ptr = nullptr;
    if (git_commit_lookup(&head_ptr, repo.get(), &head_commit_id) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up HEAD commit", pimpl_->accountId_, pimpl_->id_);
        return {false, ""};
    }
    GitCommit head_commit {head_ptr};

    git_commit* other__ptr = nullptr;
    if (git_commit_lookup(&other__ptr, repo.get(), &commit_id) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to look up HEAD commit", pimpl_->accountId_, pimpl_->id_);
        return {false, ""};
    }
    GitCommit other_commit {other__ptr};

    git_merge_options merge_opts;
    git_merge_options_init(&merge_opts, GIT_MERGE_OPTIONS_VERSION);
    merge_opts.recursion_limit = 2;
    git_index* index_ptr = nullptr;
    if (git_merge_commits(&index_ptr, repo.get(), head_commit.get(), other_commit.get(), &merge_opts) < 0) {
        const git_error* err = giterr_last();
        if (err)
            JAMI_ERROR("[Account {}] [Conversation {}] Git merge failed: {}",
                       pimpl_->accountId_,
                       pimpl_->id_,
                       err->message);
        return {false, ""};
    }
    GitIndex index {index_ptr};
    if (git_index_has_conflicts(index.get())) {
        JAMI_LOG("Some conflicts were detected during the merge operations. Resolution phase.");
        if (!pimpl_->resolveConflicts(index.get(), merge_id) or !git_add_all(repo.get())) {
            JAMI_ERROR("Merge operation aborted; Unable to automatically resolve conflicts");
            return {false, ""};
        }
    }
    auto result = pimpl_->createMergeCommit(index.get(), merge_id);
    JAMI_LOG("Merge done between {} and main", merge_id);

    return {!result.empty(), result};
}

std::string
ConversationRepository::diffStats(const std::string& newId, const std::string& oldId) const
{
    return pimpl_->diffStats(newId, oldId);
}

std::vector<std::string>
ConversationRepository::changedFiles(std::string_view diffStats)
{
    static const std::regex re(" +\\| +[0-9]+.*");
    std::vector<std::string> changedFiles;
    std::string_view line;
    while (jami::getline(diffStats, line)) {
        std::svmatch match;
        if (!std::regex_search(line, match, re) && match.size() == 0)
            continue;
        changedFiles.emplace_back(std::regex_replace(std::string {line}, re, "").substr(1));
    }
    return changedFiles;
}

std::string
ConversationRepository::join()
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    // Check that not already member
    auto repo = pimpl_->repository();
    if (!repo)
        return {};
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto account = pimpl_->account_.lock();
    if (!account)
        return {};
    auto cert = account->identity().second;
    auto parentCert = cert->issuer;
    if (!parentCert) {
        JAMI_ERROR("Parent cert is null!");
        return {};
    }
    auto uri = parentCert->getId().toString();
    auto membersPath = repoPath / MemberPath::MEMBERS;
    auto memberFile = membersPath / (uri + ".crt");
    auto adminsPath = repoPath / MemberPath::ADMINS / (uri + ".crt");
    if (std::filesystem::is_regular_file(memberFile) or std::filesystem::is_regular_file(adminsPath)) {
        // Already member, nothing to commit
        return {};
    }
    // Remove invited/uri.crt
    auto invitedPath = repoPath / MemberPath::INVITED;
    dhtnet::fileutils::remove(fileutils::getFullPath(invitedPath, uri));
    // Add members/uri.crt
    if (!dhtnet::fileutils::recursive_mkdir(membersPath, 0700)) {
        JAMI_ERROR("Error when creating {}. Abort create conversations", membersPath);
        return {};
    }
    std::ofstream file(memberFile, std::ios::trunc | std::ios::binary);
    if (!file.is_open()) {
        JAMI_ERROR("Unable to write data to {}", memberFile);
        return {};
    }
    file << parentCert->toString(true);
    file.close();
    // git add -A
    if (!git_add_all(repo.get())) {
        return {};
    }

    {
        std::lock_guard lk(pimpl_->membersMtx_);
        auto updated = false;

        for (auto& member : pimpl_->members_) {
            if (member.uri == uri) {
                updated = true;
                member.role = MemberRole::MEMBER;
                break;
            }
        }
        if (!updated)
            pimpl_->members_.emplace_back(ConversationMember {uri, MemberRole::MEMBER});
        pimpl_->saveMembers();
    }

    auto message = CommitMessage::member(CommitAction::JOIN, uri);
    return pimpl_->commitMessage(message.toString());
}

std::string
ConversationRepository::leave()
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    // TODO: simplify
    auto account = pimpl_->account_.lock();
    auto repo = pimpl_->repository();
    if (!account || !repo)
        return {};

    // Remove related files
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto crt = fmt::format("{}.crt", pimpl_->userId_);
    auto adminFile = repoPath / MemberPath::ADMINS / crt;
    auto memberFile = repoPath / MemberPath::MEMBERS / crt;
    auto crlsPath = repoPath / "CRLs";
    std::error_code ec;

    const bool keepInvitation = mode() == ConversationMode::FEED && std::filesystem::is_regular_file(memberFile, ec)
                                && !std::filesystem::is_regular_file(adminFile, ec);
    if (keepInvitation) {
        auto invitedPath = repoPath / MemberPath::INVITED;
        if (!dhtnet::fileutils::recursive_mkdir(invitedPath, 0700))
            return {};
        std::ofstream invitation(invitedPath / pimpl_->userId_);
        if (!invitation.is_open())
            return {};
    }

    if (std::filesystem::is_regular_file(adminFile, ec)) {
        std::filesystem::remove(adminFile, ec);
    }

    if (std::filesystem::is_regular_file(memberFile, ec)) {
        std::filesystem::remove(memberFile, ec);
    }

    // /CRLs
    for (const auto& crl : account->identity().second->getRevocationLists()) {
        if (!crl)
            continue;
        auto crlPath = crlsPath / pimpl_->deviceId_ / fmt::format("{}.crl", dht::toHex(crl->getNumber()));
        if (std::filesystem::is_regular_file(crlPath, ec)) {
            std::filesystem::remove(crlPath, ec);
        }
    }

    // Devices
    for (const auto& certificate : std::filesystem::directory_iterator(repoPath / "devices", ec)) {
        if (certificate.is_regular_file(ec)) {
            try {
                crypto::Certificate cert(fileutils::loadFile(certificate.path()));
                if (cert.getIssuerUID() == pimpl_->userId_)
                    std::filesystem::remove(certificate.path(), ec);
            } catch (...) {
                continue;
            }
        }
    }

    if (!git_add_all(repo.get())) {
        return {};
    }

    auto message = CommitMessage::member(CommitAction::REMOVE, pimpl_->userId_);
    auto commitId = pimpl_->commit(message.toString(), false);
    if (commitId.empty())
        return {};

    {
        std::lock_guard lk(pimpl_->membersMtx_);
        pimpl_->members_.erase(std::remove_if(pimpl_->members_.begin(),
                                              pimpl_->members_.end(),
                                              [&](auto& member) { return member.uri == pimpl_->userId_; }),
                               pimpl_->members_.end());
        if (keepInvitation)
            pimpl_->members_.emplace_back(ConversationMember {pimpl_->userId_, MemberRole::INVITED});
        pimpl_->saveMembers();
    }

    return commitId;
}

void
ConversationRepository::erase()
{
    // First, we need to add the member file to the repository if not present
    if (auto repo = pimpl_->repository()) {
        std::string repoPath = git_repository_workdir(repo.get());
        JAMI_LOG("Erasing {}", repoPath);
        dhtnet::fileutils::removeAll(repoPath, true);
    }
}

ConversationMode
ConversationRepository::mode() const
{
    return pimpl_->mode();
}

std::string
ConversationRepository::parentConversationId() const
{
    if (auto commit = pimpl_->getCommit(pimpl_->id_))
        return commit->commitMsg.parent;
    return {};
}

std::string
ConversationRepository::documentMimeType() const
{
    if (auto commit = pimpl_->getCommit(pimpl_->id_))
        return commit->commitMsg.mimeType;
    return {};
}

std::string
ConversationRepository::addAttachment(const std::vector<uint8_t>& data)
{
    if (data.empty())
        return {};
    if (mode() != ConversationMode::DOCUMENT) {
        JAMI_ERROR("[Account {}] [Conversation {}] Refusing to attach to a non-document repository",
                   pimpl_->accountId_,
                   pimpl_->id_);
        return {};
    }
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    if (!pimpl_->hasLocalPermission(Permission::AddDocumentAttachment))
        return {};
    auto repo = pimpl_->repository();
    if (!repo)
        return {};

    // Store the blob first to learn its oid: the file is named after its own
    // content hash, so the same bytes added twice converge to a single entry
    // and concurrent additions never conflict.
    git_oid blobId;
    if (git_blob_create_from_buffer(&blobId, repo.get(), data.data(), data.size()) < 0) {
        JAMI_ERROR("[Account {}] [Conversation {}] Unable to store attachment blob", pimpl_->accountId_, pimpl_->id_);
        return {};
    }
    std::string id = git_oid_tostr_s(&blobId);

    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto attachmentPath = repoPath / "attachments" / id;
    if (std::filesystem::is_regular_file(attachmentPath))
        return id; // Same content already attached
    if (!dhtnet::fileutils::recursive_mkdir(attachmentPath.parent_path(), 0700)) {
        JAMI_ERROR("Error when creating {}", attachmentPath.parent_path());
        return {};
    }
    std::ofstream file(attachmentPath, std::ios::trunc | std::ios::binary);
    if (!file.is_open()) {
        JAMI_ERROR("Unable to write data to {}", attachmentPath);
        return {};
    }
    file.write(reinterpret_cast<const char*>(data.data()), data.size());
    file.close();

    if (!pimpl_->add("attachments/" + id))
        return {};
    // An attachment travels as a checkpoint that carries no update: the tree
    // change is the whole payload.
    if (pimpl_->commitMessage(CommitMessage::checkpoint({}).toString()).empty())
        return {};
    return id;
}

std::vector<uint8_t>
ConversationRepository::attachment(const std::string& attachmentId) const
{
    auto repo = pimpl_->repository();
    if (!repo)
        return {};
    auto tree = pimpl_->treeAtCommit(repo.get(), getHead());
    if (!tree)
        return {};
    auto blob = pimpl_->fileAtTree("attachments/" + attachmentId, tree);
    if (!blob)
        return {};
    auto content = as_view(blob);
    return std::vector<uint8_t>(content.begin(), content.end());
}

std::vector<std::string>
ConversationRepository::attachmentIds() const
{
    std::vector<std::string> ids;
    auto repo = pimpl_->repository();
    if (!repo)
        return ids;
    auto tree = pimpl_->treeAtCommit(repo.get(), getHead());
    if (!tree)
        return ids;
    auto* entry = git_tree_entry_byname(tree.get(), "attachments");
    if (!entry || git_tree_entry_type(entry) != GIT_OBJECT_TREE)
        return ids;
    git_tree* sub_ptr = nullptr;
    if (git_tree_lookup(&sub_ptr, repo.get(), git_tree_entry_id(entry)) < 0)
        return ids;
    GitTree sub {sub_ptr};
    auto count = git_tree_entrycount(sub.get());
    ids.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (auto* e = git_tree_entry_byindex(sub.get(), i))
            if (git_tree_entry_type(e) == GIT_OBJECT_BLOB)
                ids.emplace_back(git_tree_entry_name(e));
    }
    return ids;
}

std::string
ConversationRepository::voteKick(const std::string& uri, const std::string& type)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    if (!pimpl_->hasLocalPermission(Permission::BanUnbanMember))
        return {};
    auto repo = pimpl_->repository();
    auto account = pimpl_->account_.lock();
    if (!account || !repo)
        return {};
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto cert = account->identity().second;
    if (!cert || !cert->issuer)
        return {};
    auto adminUri = cert->issuer->getId().toString();
    if (adminUri == uri) {
        JAMI_WARNING("Admin tried to ban theirself");
        return {};
    }

    auto oldFile = repoPath / type / (uri + (type != "invited" ? ".crt" : ""));
    if (!std::filesystem::is_regular_file(oldFile)) {
        JAMI_WARNING("Didn't found file for {} with type {}", uri, type);
        return {};
    }

    auto relativeVotePath = fmt::format("votes/ban/{}/{}", type, uri);
    auto voteDirectory = repoPath / relativeVotePath;
    if (!dhtnet::fileutils::recursive_mkdir(voteDirectory, 0700)) {
        JAMI_ERROR("Error when creating {}. Abort vote", voteDirectory);
        return {};
    }
    auto votePath = fileutils::getFullPath(voteDirectory, adminUri);
    std::ofstream voteFile(votePath, std::ios::trunc | std::ios::binary);
    if (!voteFile.is_open()) {
        JAMI_ERROR("Unable to write data to {}", votePath);
        return {};
    }
    voteFile.close();

    auto toAdd = fmt::format("{}/{}", relativeVotePath, adminUri);
    if (!pimpl_->add(toAdd))
        return {};

    auto message = CommitMessage::vote(uri);
    return pimpl_->commitMessage(message.toString());
}

std::string
ConversationRepository::voteUnban(const std::string& uri, const std::string_view type)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    if (!pimpl_->hasLocalPermission(Permission::BanUnbanMember))
        return {};
    auto repo = pimpl_->repository();
    auto account = pimpl_->account_.lock();
    if (!account || !repo)
        return {};
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto cert = account->identity().second;
    if (!cert || !cert->issuer)
        return {};
    auto adminUri = cert->issuer->getId().toString();

    auto relativeVotePath = fmt::format("votes/unban/{}/{}", type, uri);
    auto voteDirectory = repoPath / relativeVotePath;
    if (!dhtnet::fileutils::recursive_mkdir(voteDirectory, 0700)) {
        JAMI_ERROR("Error when creating {}. Abort vote", voteDirectory);
        return {};
    }
    auto votePath = voteDirectory / adminUri;
    std::ofstream voteFile(votePath, std::ios::trunc | std::ios::binary);
    if (!voteFile.is_open()) {
        JAMI_ERROR("Unable to write data to {}", votePath);
        return {};
    }
    voteFile.close();

    // Use a repository-relative path with '/' separators: git_index_add_bypath()
    // rejects native Windows separators, which made the unban vote silently fail.
    auto toAdd = fmt::format("{}/{}", relativeVotePath, adminUri);
    if (!pimpl_->add(toAdd))
        return {};

    auto message = CommitMessage::vote(uri);
    return pimpl_->commitMessage(message.toString());
}

bool
ConversationRepository::Impl::resolveBan(const std::string_view type, const std::string& uri)
{
    auto repo = repository();
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto bannedPath = repoPath / "banned";
    auto devicesPath = repoPath / "devices";
    // Move from device or members file into banned
    auto crtStr = uri + (type != "invited" ? ".crt" : "");
    auto originFilePath = repoPath / type / crtStr;

    auto destPath = bannedPath / type;
    auto destFilePath = destPath / crtStr;
    if (!dhtnet::fileutils::recursive_mkdir(destPath, 0700)) {
        JAMI_ERROR("An error occurred while creating the {} directory. Abort resolving vote.", destPath);
        return false;
    }

    std::error_code ec;
    std::filesystem::rename(originFilePath, destFilePath, ec);
    if (ec) {
        JAMI_ERROR("An error occurred while moving the {} origin file path to the {} destination "
                   "file path. Abort resolving vote.",
                   originFilePath,
                   destFilePath);
        return false;
    }

    // If members, remove related devices and mark as banned
    if (type != "devices") {
        std::error_code ec;
        for (const auto& certificate : std::filesystem::directory_iterator(devicesPath, ec)) {
            auto certPath = certificate.path();
            try {
                crypto::Certificate cert(fileutils::loadFile(certPath));
                if (auto issuer = cert.issuer)
                    if (issuer->getPublicKey().getId().to_view() == uri)
                        dhtnet::fileutils::remove(certPath, true);
            } catch (...) {
                continue;
            }
        }
        std::lock_guard lk(membersMtx_);
        auto updated = false;

        for (auto& member : members_) {
            if (member.uri == uri) {
                updated = true;
                member.role = MemberRole::BANNED;
                break;
            }
        }
        if (!updated)
            members_.emplace_back(ConversationMember {uri, MemberRole::BANNED});
        saveMembers();
    }
    return true;
}

bool
ConversationRepository::Impl::resolveUnban(const std::string_view type, const std::string& uri)
{
    auto repo = repository();
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto bannedPath = repoPath / "banned";
    auto crtStr = uri + (type != "invited" ? ".crt" : "");
    auto originFilePath = bannedPath / type / crtStr;
    auto destPath = repoPath / type;
    auto destFilePath = destPath / crtStr;
    if (!dhtnet::fileutils::recursive_mkdir(destPath, 0700)) {
        JAMI_ERROR("An error occurred while creating the {} destination path. Abort resolving vote.", destPath);
        return false;
    }
    std::error_code ec;
    std::filesystem::rename(originFilePath, destFilePath, ec);
    if (ec) {
        JAMI_ERROR("Error when moving {} to {}. Abort resolving vote.", originFilePath, destFilePath);
        return false;
    }

    std::lock_guard lk(membersMtx_);
    auto updated = false;

    auto role = MemberRole::MEMBER;
    if (type == "invited")
        role = MemberRole::INVITED;
    else if (type == "admins")
        role = MemberRole::ADMIN;

    for (auto& member : members_) {
        if (member.uri == uri) {
            updated = true;
            member.role = role;
            break;
        }
    }
    if (!updated)
        members_.emplace_back(ConversationMember {uri, role});
    saveMembers();
    return true;
}

std::string
ConversationRepository::resolveVote(const std::string& uri, const std::string_view type, const std::string& voteType)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    auto roleChange = voteType == CommitAction::PROMOTE || voteType == CommitAction::DEMOTE;
    if (!pimpl_->hasLocalPermission(roleChange ? Permission::ChangeMemberRole : Permission::BanUnbanMember))
        return {};
    auto repo = pimpl_->repository();
    if (!repo)
        return {};
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto voteDirectory = repoPath / "votes" / voteType / type / uri;
    std::set<std::string> voters;
    for (const auto& voter : dhtnet::fileutils::readDirectory(voteDirectory))
        voters.emplace(voter);
    auto tree = pimpl_->treeAtCommit(repo.get(), getHead());
    if (!tree)
        return {};

    // Same rule as the validation of the resolution commit, at the commit it will follow
    if (pimpl_->isApproved(voters, tree)) {
        JAMI_WARNING("Enough admins voted to {} {}, applying it.", voteType, uri);

        // Remove vote directory
        dhtnet::fileutils::removeAll(voteDirectory, true);

        if (voteType == CommitAction::BAN) {
            if (!pimpl_->resolveBan(type, uri))
                return {};
        } else if (voteType == CommitAction::UNBAN) {
            if (!pimpl_->resolveUnban(type, uri))
                return {};
        } else if (roleChange) {
            return pimpl_->resolveRoleChange(voteType, uri, tree);
        } else {
            return {};
        }

        // Commit
        if (!git_add_all(repo.get()))
            return {};

        auto message = CommitMessage::member(voteType, uri);
        return pimpl_->commitMessage(message.toString());
    }

    // If vote nok
    return {};
}

std::string
ConversationRepository::Impl::commitVote(const std::string& relativeVoteDirectory,
                                         const GitTree& head,
                                         const CommitMessage& message)
{
    auto repo = repository();
    if (!repo)
        return {};
    // NOTE: libgit2 uses / for files
    auto relativeVotePath = fmt::format("{}/{}", relativeVoteDirectory, userId_);
    if (fileAtTree(relativeVotePath, head)) {
        // On a new device, a second vote commit would only add the device certificate, and peers
        // refuse a vote commit without a vote
        JAMI_WARNING("[Account {}] [Conversation {}] Already voted", accountId_, id_);
        return {};
    }
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto voteDirectory = repoPath / relativeVoteDirectory;
    if (!dhtnet::fileutils::recursive_mkdir(voteDirectory, 0700)) {
        JAMI_ERROR("Error when creating {}. Abort vote", voteDirectory);
        return {};
    }
    auto votePath = voteDirectory / userId_;
    std::ofstream voteFile(votePath, std::ios::trunc | std::ios::binary);
    if (!voteFile.is_open()) {
        JAMI_ERROR("Unable to write data to {}", votePath);
        return {};
    }
    voteFile.close();

    if (add(relativeVotePath)) {
        auto commit = commitMessage(message.toString());
        if (!commit.empty())
            return commit;
    }
    // git reset --hard keeps untracked files, and a vote that failed must not reach the next
    // commit that stages everything
    resetHard();
    std::error_code ec;
    std::filesystem::remove(votePath, ec);
    return {};
}

std::string
ConversationRepository::Impl::resolveRoleChange(std::string_view action, const std::string& uri, const GitTree& head)
{
    auto repo = repository();
    if (!repo)
        return {};
    auto promote = action == CommitAction::PROMOTE;
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto crtStr = uri + ".crt";
    std::string_view destDirectory = promote ? "admins" : "members";
    auto originFilePath = repoPath / (promote ? "members" : "admins") / crtStr;
    auto destPath = repoPath / destDirectory;
    auto destFilePath = destPath / crtStr;
    auto destTracked = static_cast<bool>(fileAtTree(fmt::format("{}/{}", destDirectory, crtStr), head));
    auto rollback = [&]() -> std::string {
        resetHard();
        // git reset --hard keeps untracked files, and a moved certificate must not reach the next
        // commit that stages everything
        std::error_code ec;
        if (!destTracked)
            std::filesystem::remove(destFilePath, ec);
        return {};
    };

    if (!promote && adminUrisAtTree(head).size() < 2) {
        JAMI_ERROR("Unable to demote the last admin {}", uri);
        return rollback();
    }
    if (!dhtnet::fileutils::recursive_mkdir(destPath, 0700)) {
        JAMI_ERROR("An error occurred while creating the {} destination path. Abort role change.", destPath);
        return rollback();
    }
    std::error_code ec;
    std::filesystem::rename(originFilePath, destFilePath, ec);
    if (ec) {
        JAMI_ERROR("Error when moving {} to {}. Abort role change.", originFilePath, destFilePath);
        return rollback();
    }
    if (!git_add_all(repo.get()))
        return rollback();
    auto commit = commitMessage(CommitMessage::member(std::string(action), uri).toString());
    if (commit.empty())
        return rollback();

    // The members cache follows the commit
    std::lock_guard lk(membersMtx_);
    auto role = promote ? MemberRole::ADMIN : MemberRole::MEMBER;
    auto updated = false;
    for (auto& member : members_) {
        if (member.uri == uri) {
            updated = true;
            member.role = role;
            break;
        }
    }
    if (!updated)
        members_.emplace_back(ConversationMember {uri, role});
    saveMembers();
    return commit;
}

std::string
ConversationRepository::voteRoleChange(const std::string& uri, std::string_view action)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    if (action != CommitAction::PROMOTE && action != CommitAction::DEMOTE)
        return {};
    if (!pimpl_->hasLocalPermission(Permission::ChangeMemberRole))
        return {};
    if (uri == pimpl_->userId_) {
        // Stepping down is done with stepDown() and nobody votes for themselves
        JAMI_WARNING("Admin tried to vote on their own role");
        return {};
    }
    auto repo = pimpl_->repository();
    if (!repo)
        return {};
    auto tree = pimpl_->treeAtCommit(repo.get(), getHead());
    if (!tree)
        return {};
    std::string_view type = action == CommitAction::PROMOTE ? "members" : "admins";
    if (!pimpl_->fileAtTree(fmt::format("{}/{}.crt", type, uri), tree)) {
        JAMI_WARNING("Unable to {} {}: not found in {}", action, uri, type);
        return {};
    }
    if (action == CommitAction::DEMOTE && pimpl_->adminUrisAtTree(tree).size() < 2) {
        JAMI_WARNING("Unable to demote the last admin {}", uri);
        return {};
    }

    return pimpl_->commitVote(fmt::format("votes/{}/{}/{}", action, type, uri),
                              tree,
                              CommitMessage::vote(uri, std::string(action)));
}

std::string
ConversationRepository::stepDown()
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    if (!pimpl_->hasLocalPermission(Permission::ChangeMemberRole))
        return {};
    auto repo = pimpl_->repository();
    if (!repo)
        return {};
    auto tree = pimpl_->treeAtCommit(repo.get(), getHead());
    if (!tree)
        return {};
    // Votes of the admin stepping down stay, they no longer count
    return pimpl_->resolveRoleChange(CommitAction::DEMOTE, pimpl_->userId_, tree);
}

std::string
ConversationRepository::voteApprovalThreshold(const std::string& threshold)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    auto requested = ApprovalThreshold::parse(threshold);
    if (!requested) {
        JAMI_WARNING("Invalid approval threshold {}", threshold);
        return {};
    }
    if (!pimpl_->hasLocalPermission(Permission::ChangeApprovalThreshold))
        return {};
    auto repo = pimpl_->repository();
    if (!repo)
        return {};
    auto tree = pimpl_->treeAtCommit(repo.get(), getHead());
    if (!tree)
        return {};
    if (pimpl_->approvalThresholdAtTree(tree) == requested) {
        JAMI_WARNING("Approval threshold is already {}", threshold);
        return {};
    }

    return pimpl_->commitVote(fmt::format("votes/{}/{}", CommitAction::APPROVAL, threshold),
                              tree,
                              CommitMessage::approvalVote(threshold));
}

std::string
ConversationRepository::resolveApprovalThreshold(const std::string& threshold)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    auto requested = ApprovalThreshold::parse(threshold);
    if (!requested)
        return {};
    if (!pimpl_->hasLocalPermission(Permission::ChangeApprovalThreshold))
        return {};
    auto repo = pimpl_->repository();
    if (!repo)
        return {};
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto voteDirectory = repoPath / "votes" / CommitAction::APPROVAL / threshold;
    std::set<std::string> voters;
    for (const auto& voter : dhtnet::fileutils::readDirectory(voteDirectory))
        voters.emplace(voter);
    auto tree = pimpl_->treeAtCommit(repo.get(), getHead());
    if (!tree)
        return {};

    // A merge can leave votes for the threshold that already applies
    if (pimpl_->approvalThresholdAtTree(tree) == requested)
        return {};
    // The threshold being replaced decides, as in checkValidApprovalChange()
    if (!pimpl_->isApproved(voters, tree))
        return {};
    JAMI_WARNING("Enough admins voted to set the approval threshold to {}, applying it.", threshold);

    return pimpl_->applyApprovalThreshold(threshold, repo, tree);
}

std::string
ConversationRepository::Impl::applyApprovalThreshold(const std::string& threshold,
                                                     const GitRepository& repo,
                                                     const GitTree& parent)
{
    auto policyPath = std::filesystem::path(git_repository_workdir(repo.get())) / ApprovalThreshold::FILE_PATH;
    auto hadPolicy = static_cast<bool>(fileAtTree(std::string(ApprovalThreshold::FILE_PATH), parent));
    auto rollback = [&]() -> std::string {
        resetHard();
        // git reset --hard keeps untracked files, and a new policy file must not reach the next
        // commit that stages everything
        std::error_code ec;
        if (!hadPolicy)
            std::filesystem::remove(policyPath, ec);
        return {};
    };
    if (!dhtnet::fileutils::recursive_mkdir(policyPath.parent_path(), 0700)) {
        JAMI_ERROR("Error when creating {}. Abort approval change", policyPath.parent_path());
        return {};
    }
    std::ofstream policyFile(policyPath, std::ios::trunc | std::ios::binary);
    if (!policyFile.is_open()) {
        JAMI_ERROR("Unable to write data to {}", policyPath);
        return {};
    }
    policyFile << threshold;
    policyFile.close();
    if (!policyFile)
        return rollback();

    git_index* indexPtr = nullptr;
    if (git_repository_index(&indexPtr, repo.get()) < 0)
        return rollback();
    GitIndex index {indexPtr};
    auto relativeVotes = fmt::format("votes/{}/{}", CommitAction::APPROVAL, threshold);
    if (git_index_add_bypath(index.get(), std::string(ApprovalThreshold::FILE_PATH).c_str()) < 0
        || git_index_remove_directory(index.get(), relativeVotes.c_str(), 0) < 0 || git_index_write(index.get()) < 0)
        return rollback();
    // Keep the working files consistent with the commit across a process crash.
    if (dhtnet::fileutils::removeAll(std::filesystem::path(git_repository_workdir(repo.get())) / relativeVotes, true)
        < 0)
        return rollback();
    auto commit = commitMessage(CommitMessage::approvalChange(threshold).toString());
    if (commit.empty())
        return rollback();
    return commit;
}

std::optional<ApprovalThreshold>
ConversationRepository::approvalThreshold() const
{
    auto repo = pimpl_->repository();
    if (!repo)
        return std::nullopt;
    auto tree = pimpl_->treeAtCommit(repo.get(), getHead());
    if (!tree)
        return std::nullopt;
    return pimpl_->approvalThresholdAtTree(tree);
}

namespace {

std::string
pendingVoteVoters(const std::filesystem::path& directory, const std::set<std::string>& admins)
{
    std::set<std::string> voters;
    for (const auto& voter : dhtnet::fileutils::readDirectory(directory))
        if (admins.count(voter))
            voters.emplace(voter);
    std::string result;
    for (const auto& voter : voters) {
        if (!result.empty())
            result += ',';
        result += voter;
    }
    return result;
}

bool
voteTargetExists(const std::filesystem::path& repository,
                 std::string_view action,
                 const std::string& type,
                 const std::string& target)
{
    auto file = target + (type != "invited" ? ".crt" : "");
    auto path = action == CommitAction::UNBAN ? repository / "banned" / type / file : repository / type / file;
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

} // namespace

std::vector<std::map<std::string, std::string>>
ConversationRepository::votes() const
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    std::vector<std::map<std::string, std::string>> result;
    auto repo = pimpl_->repository();
    if (!repo)
        return result;
    auto tree = pimpl_->treeAtCommit(repo.get(), getHead());
    if (!tree)
        return result;
    auto threshold = pimpl_->approvalThresholdAtTree(tree);
    auto admins = pimpl_->adminUrisAtTree(tree);
    auto required = threshold ? std::to_string(threshold->required(admins.size())) : std::string();

    std::filesystem::path votesPath = std::filesystem::path(git_repository_workdir(repo.get())) / "votes";
    auto addVote = [&](std::string_view action,
                       std::string_view type,
                       std::string target,
                       const std::filesystem::path& voteDirectory) {
        auto votersStr = pendingVoteVoters(voteDirectory, admins);
        if (votersStr.empty())
            return;
        result.emplace_back(std::map<std::string, std::string> {
            {"action", std::string(action)},
            {"type", std::string(type)},
            {"target", std::move(target)},
            {"voters", std::move(votersStr)},
            {"required", required},
        });
    };

    // votes/<action>/<type>/<target>/<voter>, listed while the target is where the vote expects
    // it: banned for an unban, in <type>/ otherwise
    auto repoPath = votesPath.parent_path();
    for (std::string_view action :
         {CommitAction::BAN, CommitAction::UNBAN, CommitAction::PROMOTE, CommitAction::DEMOTE}) {
        for (const auto& type : dhtnet::fileutils::readDirectory(votesPath / action))
            for (const auto& target : dhtnet::fileutils::readDirectory(votesPath / action / type)) {
                if (voteTargetExists(repoPath, action, type, target))
                    addVote(action, type, target, votesPath / action / type / target);
            }
    }
    // votes/approval/percent/<P>/<voter>, listed unless that threshold already applies
    auto approvalPath = votesPath / CommitAction::APPROVAL;
    for (const auto& value : dhtnet::fileutils::readDirectory(approvalPath / ApprovalThreshold::PREFIX)) {
        auto token = std::string(ApprovalThreshold::PREFIX) + value;
        auto requested = ApprovalThreshold::parse(token);
        if (requested && requested != threshold)
            addVote(CommitAction::APPROVAL, "", token, approvalPath / token);
    }
    return result;
}

std::pair<std::vector<ConversationCommit>, bool>
ConversationRepository::validFetch(const std::string& remoteDevice) const
{
    auto newCommit = remoteHead(remoteDevice);
    if (not pimpl_ or newCommit.empty())
        return {{}, false};
    auto commitsToValidate = pimpl_->behind(newCommit);
    std::reverse(std::begin(commitsToValidate), std::end(commitsToValidate));
    auto isValid = pimpl_->validCommits(commitsToValidate);
    if (isValid)
        return {commitsToValidate, false};
    return {{}, true};
}

std::pair<std::vector<ConversationCommit>, bool>
ConversationRepository::validClone() const
{
    auto commits = log({});
    if (!pimpl_->validCommits(commits))
        return {{}, false};
    return {std::move(commits), true};
}

bool
ConversationRepository::isValidUserAtCommit(const std::string& userDevice,
                                            const std::string& commitId,
                                            const git_buf& sig,
                                            const git_buf& sig_data) const
{
    return pimpl_->isValidUserAtCommit(userDevice, commitId, sig, sig_data);
}

bool
ConversationRepository::validCommits(const std::vector<ConversationCommit>& commitsToValidate) const
{
    return pimpl_->validCommits(commitsToValidate);
}

void
ConversationRepository::removeBranchWith(const std::string& remoteDevice)
{
    git_remote* remote_ptr = nullptr;
    auto repo = pimpl_->repository();
    if (!repo || git_remote_lookup(&remote_ptr, repo.get(), remoteDevice.c_str()) < 0) {
        JAMI_WARNING("No remote found with id: {}", remoteDevice);
        return;
    }
    GitRemote remote {remote_ptr};

    git_remote_prune(remote.get(), nullptr);
}

std::vector<std::string>
ConversationRepository::getInitialMembers() const
{
    return pimpl_->getInitialMembers();
}

std::vector<ConversationMember>
ConversationRepository::members() const
{
    return pimpl_->members();
}

std::vector<std::string>
ConversationRepository::permissions(const std::string& uri) const
{
    for (const auto& member : pimpl_->members()) {
        if (member.uri == uri)
            return permissionNames(pimpl_->mode(), member.role);
    }
    return {};
}

std::set<std::string>
ConversationRepository::memberUris(std::string_view filter, const std::set<MemberRole>& filteredRoles) const
{
    return pimpl_->memberUris(filter, filteredRoles);
}

std::map<std::string, std::vector<DeviceId>>
ConversationRepository::devices(bool ignoreExpired) const
{
    return pimpl_->devices(ignoreExpired);
}

bool
ConversationRepository::isDeviceCertificateFromMember(const dht::crypto::Certificate& certificate) const
{
    return pimpl_->isDeviceCertificateFromMember(certificate);
}

void
ConversationRepository::refreshMembers() const
{
    try {
        pimpl_->initMembers();
    } catch (...) {
    }
}

void
ConversationRepository::pinCertificates(bool blocking)
{
    auto acc = pimpl_->account_.lock();
    auto repo = pimpl_->repository();
    if (!repo or !acc)
        return;

    std::string repoPath = git_repository_workdir(repo.get());
    std::vector<std::string> paths = {repoPath + MemberPath::ADMINS.string(),
                                      repoPath + MemberPath::MEMBERS.string(),
                                      repoPath + MemberPath::DEVICES.string()};

    for (const auto& path : paths) {
        if (blocking) {
            std::promise<bool> p;
            std::future<bool> f = p.get_future();
            acc->certStore().pinCertificatePath(path, [&](auto /* certs */) { p.set_value(true); });
            f.wait();
        } else {
            acc->certStore().pinCertificatePath(path, {});
        }
    }
}

std::string
ConversationRepository::uriFromDevice(const std::string& deviceId) const
{
    return pimpl_->uriFromDevice(deviceId);
}

std::string
ConversationRepository::updateInfos(const std::map<std::string, std::string>& profile)
{
    std::lock_guard lkOp(pimpl_->opMtx_);
    pimpl_->resetHard();
    if (!pimpl_->hasLocalPermission(Permission::UpdateProfile)) {
        JAMI_ERROR("Insufficient permission to update information.");
        emitSignal<libjami::ConversationSignal::OnConversationError>(pimpl_->accountId_,
                                                                     pimpl_->id_,
                                                                     EUNAUTHORIZED,
                                                                     "Insufficient permission to update information.");
        return {};
    }

    auto infosMap = infos();
    for (const auto& [k, v] : profile) {
        infosMap[k] = v;
    }
    auto repo = pimpl_->repository();
    if (!repo)
        return {};
    std::filesystem::path repoPath = git_repository_workdir(repo.get());
    auto profilePath = repoPath / "profile.vcf";
    std::ofstream file(profilePath, std::ios::trunc | std::ios::binary);
    if (!file.is_open()) {
        JAMI_ERROR("Unable to write data to {}", profilePath);
        return {};
    }

    auto addKey = [&](auto property, auto key) {
        auto it = infosMap.find(std::string(key));
        if (it != infosMap.end()) {
            file << property;
            file << ":";
            file << it->second;
            file << vCard::Delimiter::END_LINE_TOKEN;
        }
    };

    file << vCard::Delimiter::BEGIN_TOKEN;
    file << vCard::Delimiter::END_LINE_TOKEN;
    file << vCard::Property::VCARD_VERSION;
    file << ":2.1";
    file << vCard::Delimiter::END_LINE_TOKEN;
    addKey(vCard::Property::FORMATTED_NAME, vCard::Value::TITLE);
    addKey(vCard::Property::DESCRIPTION, vCard::Value::DESCRIPTION);
    file << vCard::Property::PHOTO;
    file << vCard::Delimiter::SEPARATOR_TOKEN;
    file << vCard::Property::BASE64;
    auto avatarIt = infosMap.find(std::string(vCard::Value::AVATAR));
    if (avatarIt != infosMap.end()) {
        // TODO: type=png? store another way?
        file << ":";
        file << avatarIt->second;
    }
    file << vCard::Delimiter::END_LINE_TOKEN;
    addKey(vCard::Property::RDV_ACCOUNT, vCard::Value::RDV_ACCOUNT);
    file << vCard::Delimiter::END_LINE_TOKEN;
    addKey(vCard::Property::RDV_DEVICE, vCard::Value::RDV_DEVICE);
    file << vCard::Delimiter::END_LINE_TOKEN;
    file << vCard::Delimiter::END_TOKEN;
    file.close();

    if (!pimpl_->add("profile.vcf"))
        return {};
    auto message = CommitMessage::updateProfile();
    return pimpl_->commitMessage(message.toString());
}

std::map<std::string, std::string>
ConversationRepository::infos() const
{
    if (auto repo = pimpl_->repository()) {
        try {
            std::filesystem::path repoPath = git_repository_workdir(repo.get());
            auto profilePath = repoPath / "profile.vcf";
            std::map<std::string, std::string> result;
            std::error_code ec;
            if (std::filesystem::is_regular_file(profilePath, ec)) {
                auto content = fileutils::loadFile(profilePath);
                result = ConversationRepository::infosFromVCard(
                    vCard::utils::toMap(std::string_view {(const char*) content.data(), content.size()}));
            }
            result["mode"] = std::to_string(static_cast<int>(mode()));
            if (auto threshold = approvalThreshold())
                result["approvalThreshold"] = threshold->toString();
            return result;
        } catch (...) {
        }
    }
    return {};
}

std::map<std::string, std::string>
ConversationRepository::infosFromVCard(vCard::utils::VCardData&& details)
{
    std::map<std::string, std::string> result;
    for (auto&& [k, v] : details) {
        if (k == vCard::Property::FORMATTED_NAME) {
            result["title"] = std::move(v);
        } else if (k == vCard::Property::DESCRIPTION) {
            result["description"] = std::move(v);
        } else if (k.find(vCard::Property::PHOTO) == 0) {
            result["avatar"] = std::move(v);
        } else if (k.find(vCard::Property::RDV_ACCOUNT) == 0) {
            result["rdvAccount"] = std::move(v);
        } else if (k.find(vCard::Property::RDV_DEVICE) == 0) {
            result["rdvDevice"] = std::move(v);
        }
    }
    return result;
}

std::string
ConversationRepository::getHead() const
{
    if (auto repo = pimpl_->repository()) {
        git_oid commit_id;
        if (git_reference_name_to_id(&commit_id, repo.get(), "HEAD") < 0) {
            JAMI_ERROR("Unable to get reference for HEAD");
            return {};
        }
        if (auto commit_str = git_oid_tostr_s(&commit_id))
            return commit_str;
    }
    return {};
}

std::optional<std::map<std::string, std::string>>
ConversationRepository::convCommitToMap(const ConversationCommit& commit) const
{
    return pimpl_->convCommitToMap(commit);
}

std::vector<std::map<std::string, std::string>>
ConversationRepository::convCommitsToMap(const std::vector<ConversationCommit>& commits) const
{
    std::vector<std::map<std::string, std::string>> result = {};
    result.reserve(commits.size());
    for (const auto& commit : commits) {
        if (auto message = pimpl_->convCommitToMap(commit))
            result.emplace_back(*message);
    }
    return result;
}

} // namespace jami

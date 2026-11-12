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

%header %{
#include "jami/jami.h"
#include "jami/conversation_interface.h"

class ConversationCallback {
public:
    virtual ~ConversationCallback(){}
    virtual void swarmLoaded(uint32_t /* id */, const std::string& /*accountId*/, const std::string& /* conversationId */, std::vector<libjami::SwarmMessage> /*messages*/){}
    virtual void messagesFound(uint32_t /* id */, const std::string& /*accountId*/, const std::string& /* conversationId */, std::vector<std::map<std::string, std::string>> /*messages*/){}
    virtual void swarmMessageReceived(const std::string& /*accountId*/, const std::string& /* conversationId */, const libjami::SwarmMessage& /*message*/){}
    virtual void swarmMessageUpdated(const std::string& /*accountId*/, const std::string& /* conversationId */, const libjami::SwarmMessage& /*message*/){}
    virtual void reactionAdded(const std::string& /*accountId*/, const std::string& /* conversationId */, const std::string& /* messageId */, std::map<std::string, std::string> /*reaction*/){}
    virtual void reactionRemoved(const std::string& /*accountId*/, const std::string& /* conversationId */, const std::string& /* messageId */, const std::string& /* reactionId */){}
    virtual void conversationProfileUpdated(const std::string& /*accountId*/, const std::string& /* conversationId */, std::map<std::string, std::string> /*profile*/){}
    virtual void conversationRequestReceived(const std::string& /*accountId*/, const std::string& /* conversationId */, std::map<std::string, std::string> /*metadatas*/){}
    virtual void conversationRequestDeclined(const std::string& /*accountId*/, const std::string& /* conversationId */){}
    virtual void conversationAdded(const std::string& /*accountId*/, const std::string& /* conversationId */){}
    virtual void conversationReady(const std::string& /*accountId*/, const std::string& /* conversationId */){}
    virtual void conversationRemoved(const std::string& /*accountId*/, const std::string& /* conversationId */){}
    virtual void conversationMemberEvent(const std::string& /*accountId*/, const std::string& /* conversationId */, const std::string& /* memberUri */, int /* event */){}
    virtual void onConversationError(const std::string& /*accountId*/, const std::string& /* conversationId */, uint32_t /* code */, const std::string& /* what */){}
    virtual void conversationPreferencesUpdated(const std::string& /*accountId*/, const std::string& /* conversationId */, std::map<std::string, std::string> /* preferences */){}
};
%}

%feature("director") ConversationCallback;

%wrapper %{
// The daemon waits for the announcement commit; keep that wait off Node's event loop.
class CreateCollaborativeDocumentWorker final : public Napi::AsyncWorker {
public:
    explicit CreateCollaborativeDocumentWorker(const Napi::CallbackInfo& info)
        : Napi::AsyncWorker(info.Env())
        , deferred_(Napi::Promise::Deferred::New(info.Env()))
        , accountId_(info[0].As<Napi::String>().Utf8Value())
        , conversationId_(info[1].As<Napi::String>().Utf8Value())
        , name_(info[2].As<Napi::String>().Utf8Value())
        , mimeType_(info[3].As<Napi::String>().Utf8Value())
    {}

    Napi::Promise promise() const { return deferred_.Promise(); }

    void Execute() override {
        try {
            documentId_ = libjami::createCollaborativeDocument(accountId_, conversationId_, name_, mimeType_);
        } catch (const std::exception& e) {
            SetError(e.what());
        }
    }

    void OnOK() override { deferred_.Resolve(Napi::String::New(Env(), documentId_)); }
    void OnError(const Napi::Error& error) override { deferred_.Reject(error.Value()); }

private:
    Napi::Promise::Deferred deferred_;
    std::string accountId_, conversationId_, name_, mimeType_, documentId_;
};

static Napi::Value _wrap_native_create_collaborative_document(const Napi::CallbackInfo& info) {
    if (info.Length() != 4 || !info[0].IsString() || !info[1].IsString() || !info[2].IsString() || !info[3].IsString()) {
        Napi::TypeError::New(info.Env(), "Expected account ID, conversation ID, name and MIME type").ThrowAsJavaScriptException();
        return info.Env().Undefined();
    }
    auto* worker = new CreateCollaborativeDocumentWorker(info);
    auto promise = worker->promise();
    worker->Queue();
    return promise;
}
%}

%init %{
do {
    auto pd = Napi::PropertyDescriptor::Function("createCollaborativeDocument", _wrap_native_create_collaborative_document);
    NAPI_CHECK_MAYBE(exports.DefineProperties({ pd }));
} while (0);
%}

namespace libjami {

struct SwarmMessage
{
    std::string id;
    std::string type;
    std::string linearizedParent;
    std::map<std::string, std::string> body;
    std::vector<std::map<std::string, std::string>> reactions;
    std::vector<std::map<std::string, std::string>> editions;
    std::map<std::string, int32_t> status;
};

  // Conversation management
  std::string startConversation(const std::string& accountId);
  std::string startFeedConversation(const std::string& accountId, const std::map<std::string, std::string>& profile, bool inviteAllContacts);
  void acceptConversationRequest(const std::string& accountId, const std::string& conversationId);
  void declineConversationRequest(const std::string& accountId, const std::string& conversationId);
  bool removeConversation(const std::string& accountId, const std::string& conversationId);
  std::vector<std::string> getConversations(const std::string& accountId);
  std::vector<std::map<std::string, std::string>> getActiveCalls(const std::string& accountId, const std::string& conversationId);
  std::vector<std::map<std::string, std::string>> getConversationRequests(const std::string& accountId);
  void updateConversationInfos(const std::string& accountId, const std::string& conversationId, const std::map<std::string, std::string>& infos);
  std::map<std::string, std::string> conversationInfos(const std::string& accountId, const std::string& conversationId);
  void setConversationPreferences(const std::string& accountId, const std::string& conversationId, const std::map<std::string, std::string>& prefs);
  std::map<std::string, std::string> getConversationPreferences(const std::string& accountId, const std::string& conversationId);

  // Member management
  void addConversationMember(const std::string& accountId, const std::string& conversationId, const std::string& contactUri, bool silent = false);
  void removeConversationMember(const std::string& accountId, const std::string& conversationId, const std::string& contactUri);
  void promoteConversationMember(const std::string& accountId, const std::string& conversationId, const std::string& contactUri);
  void demoteConversationMember(const std::string& accountId, const std::string& conversationId, const std::string& contactUri);
  void setConversationApprovalThreshold(const std::string& accountId, const std::string& conversationId, const std::string& threshold);
  std::vector<std::map<std::string, std::string>> getConversationVotes(const std::string& accountId, const std::string& conversationId);
  std::vector<std::map<std::string, std::string>> getConversationMembers(const std::string& accountId, const std::string& conversationId);
  std::vector<std::string> getConversationPermissions(const std::string& accountId, const std::string& conversationId);

  %typemap(out) std::vector<uint8_t> openCollaborativeDocument,
                std::vector<uint8_t> collaborativeAttachment,
                std::vector<uint8_t> collaborativeDocumentState,
                std::vector<uint8_t> collaborativeDocumentStateAt {
    const std::vector<uint8_t>& bytes = $1;
    $result = Napi::Buffer<uint8_t>::Copy(info.Env(), bytes.data(), bytes.size());
  }
  std::vector<uint8_t> openCollaborativeDocument(const std::string& accountId, const std::string& conversationId, const std::string& documentId);
  void closeCollaborativeDocument(const std::string& accountId, const std::string& conversationId, const std::string& documentId);
  void setCollaborativeAwareness(const std::string& accountId, const std::string& conversationId, const std::string& documentId, const std::string& state);
  // Updates are produced on every keystroke; taking a Buffer avoids copying them byte by byte through a Blob.
  %typemap(in) const std::vector<uint8_t>& update (std::vector<uint8_t> bytes) {
    if (!$input.IsTypedArray() || $input.As<Napi::TypedArray>().TypedArrayType() != napi_uint8_array) {
      SWIG_exception_fail(SWIG_TypeError, "in method '$symname', argument $argnum is not a Uint8Array");
    }
    Napi::Uint8Array array = $input.As<Napi::Uint8Array>();
    bytes.assign(array.Data(), array.Data() + array.ElementLength());
    $1 = &bytes;
  }
  void applyCollaborativeUpdate(const std::string& accountId, const std::string& conversationId, const std::string& documentId, const std::vector<uint8_t>& update);
  %apply const std::vector<uint8_t>& update { const std::vector<uint8_t>& data };
  std::string addCollaborativeAttachment(const std::string& accountId, const std::string& conversationId, const std::string& documentId, const std::vector<uint8_t>& data);
  %clear const std::vector<uint8_t>& data;
  std::vector<uint8_t> collaborativeDocumentState(const std::string& accountId, const std::string& conversationId, const std::string& documentId);
  std::vector<uint8_t> collaborativeAttachment(const std::string& accountId, const std::string& conversationId, const std::string& documentId, const std::string& attachmentId);
  std::string collaborativeDocumentName(const std::string& accountId, const std::string& conversationId, const std::string& documentId);
  bool removeCollaborativeDocument(const std::string& accountId, const std::string& conversationId, const std::string& documentId);
  void setCollaborativeDocumentName(const std::string& accountId, const std::string& conversationId, const std::string& documentId, const std::string& name);
  std::vector<std::map<std::string, std::string>> getCollaborativeDocuments(const std::string& accountId, const std::string& conversationId);
  std::vector<std::map<std::string, std::string>> getCollaborativeDocumentHistory(const std::string& accountId, const std::string& conversationId, const std::string& documentId, uint32_t max);
  std::vector<uint8_t> collaborativeDocumentStateAt(const std::string& accountId, const std::string& conversationId, const std::string& documentId, const std::string& commitId);

  // Message send/load
  void sendMessage(const std::string& accountId, const std::string& conversationId, const std::string& message, const std::string& replyTo, const int32_t& flag);
  uint32_t loadConversation(const std::string& accountId, const std::string& conversationId, const std::string& fromMessage, size_t n);
  uint32_t loadSwarmUntil(const std::string& accountId, const std::string& conversationId, const std::string& fromMessage, const std::string& toMessage);
  void clearCache(const std::string& accountId, const std::string& conversationId);
  uint32_t countInteractions(const std::string& accountId, const std::string& conversationId, const std::string& toId, const std::string& fromId, const std::string& authorUri);
  uint32_t searchConversation(const std::string& accountId,
           const std::string& conversationId,
           const std::string& author,
           const std::string& lastId,
           const std::string& regexSearch,
           const std::string& type,
           const int64_t& after,
           const int64_t& before,
           const uint32_t& maxResult,
           const int32_t& flag);

}

class ConversationCallback {
public:
    virtual ~ConversationCallback(){}
    virtual void swarmLoaded(uint32_t /* id */, const std::string& /*accountId*/, const std::string& /* conversationId */, std::vector<libjami::SwarmMessage> /*messages*/){}
    virtual void messagesFound(uint32_t /* id */, const std::string& /*accountId*/, const std::string& /* conversationId */, std::vector<std::map<std::string, std::string>> /*messages*/){}
    virtual void swarmMessageReceived(const std::string& /*accountId*/, const std::string& /* conversationId */, const libjami::SwarmMessage& /*message*/){}
    virtual void swarmMessageUpdated(const std::string& /*accountId*/, const std::string& /* conversationId */, const libjami::SwarmMessage& /*message*/){}
    virtual void reactionAdded(const std::string& /*accountId*/, const std::string& /* conversationId */, const std::string& /* messageId */, std::map<std::string, std::string> /*reaction*/){}
    virtual void reactionRemoved(const std::string& /*accountId*/, const std::string& /* conversationId */, const std::string& /* messageId */, const std::string& /* reactionId */){}
    virtual void conversationProfileUpdated(const std::string& /*accountId*/, const std::string& /* conversationId */, std::map<std::string, std::string> /*profile*/){}
    virtual void conversationRequestReceived(const std::string& /*accountId*/, const std::string& /* conversationId */, std::map<std::string, std::string> /*metadatas*/){}
    virtual void conversationRequestDeclined(const std::string& /*accountId*/, const std::string& /* conversationId */){}
    virtual void conversationAdded(const std::string& /*accountId*/, const std::string& /* conversationId */){}
    virtual void conversationReady(const std::string& /*accountId*/, const std::string& /* conversationId */){}
    virtual void conversationRemoved(const std::string& /*accountId*/, const std::string& /* conversationId */){}
    virtual void conversationMemberEvent(const std::string& /*accountId*/, const std::string& /* conversationId */, const std::string& /* memberUri */, int /* event */){}
    virtual void onConversationError(const std::string& /*accountId*/, const std::string& /* conversationId */, uint32_t /* code */, const std::string& /* what */){}
    virtual void conversationPreferencesUpdated(const std::string& /*accountId*/, const std::string& /* conversationId */, std::map<std::string, std::string> /* preferences */){}
};
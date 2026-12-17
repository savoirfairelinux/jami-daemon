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

#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include "../../test_runner.h"

#include "jamidht/conversation.h"
#include "jamidht/conversation_module.h"

#include <dhtnet/channel_utils.h>
#include <msgpack.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace jami {
namespace test {

// Mimics the on-wire/on-disk layout produced by daemons released before the
// millisecond migration (time_t seconds, MSGPACK_DEFINE_MAP). Used to verify
// both directions of backward compatibility.
struct LegacyConvInfo
{
    std::string id {};
    time_t created {0};
    time_t removed {0};
    time_t erased {0};
    std::set<std::string> members;
    std::string lastDisplayed {};
    ConversationMode mode {0};

    MSGPACK_DEFINE_MAP(id, created, removed, erased, members, lastDisplayed, mode)
};

struct LegacyConversationRequest
{
    std::string conversationId;
    std::string from;
    std::map<std::string, std::string> metadatas;
    time_t received {0};
    time_t declined {0};

    MSGPACK_DEFINE_MAP(from, conversationId, metadatas, received, declined)
};

struct LegacyDeviceSync
{
    uint64_t date {0};
    std::string device_name;
    std::map<dht::PkId, KnownDeviceSync> devices;
    std::map<dht::InfoHash, Contact> peers;
    std::map<dht::InfoHash, TrustRequest> trust_requests;
    MSGPACK_DEFINE_MAP(date, device_name, devices, peers, trust_requests)
};

struct LegacySyncMsg
{
    LegacyDeviceSync ds;
    std::map<std::string, ConvInfo> c;
    std::map<std::string, ConversationRequest> cr;
    std::map<std::string, std::map<std::string, std::string>> p;
    std::map<std::string, std::map<std::string, std::string>> ld;
    std::map<std::string, std::map<std::string, std::map<std::string, std::string>>> ms;
    MSGPACK_DEFINE(ds, c, cr, p, ld, ms)
};

class ConvInfoSerializationTest : public CppUnit::TestFixture
{
public:
    static std::string name() { return "conv_info_serialization"; }

private:
    // Data written by an old daemon (seconds) is read as seconds * 1000
    void testConvInfoLegacyToNew();
    // Data written by a new daemon is readable by an old daemon (seconds keys)
    void testConvInfoNewToLegacy();
    // Millisecond precision survives a msgpack round-trip between new daemons
    void testConvInfoMsgpackRoundtrip();
    // JSON: ms keys preferred, legacy seconds-only JSON still readable
    void testConvInfoJson();
    // Same checks for ConversationRequest
    void testRequestLegacyToNew();
    void testRequestNewToLegacy();
    void testRequestMsgpackRoundtrip();
    // Client-facing map keeps exposing seconds
    void testRequestToMapStaysSeconds();
    // isRemoved() distinguishes events within the same second
    void testIsRemovedMsResolution();
    void testAccountMetadataSyncCompatibility();
    void testAccountMetadataSyncFrameBoundaries();
    void testAccountMetadataSyncLargeStream();

    CPPUNIT_TEST_SUITE(ConvInfoSerializationTest);
    CPPUNIT_TEST(testConvInfoLegacyToNew);
    CPPUNIT_TEST(testConvInfoNewToLegacy);
    CPPUNIT_TEST(testConvInfoMsgpackRoundtrip);
    CPPUNIT_TEST(testConvInfoJson);
    CPPUNIT_TEST(testRequestLegacyToNew);
    CPPUNIT_TEST(testRequestNewToLegacy);
    CPPUNIT_TEST(testRequestMsgpackRoundtrip);
    CPPUNIT_TEST(testRequestToMapStaysSeconds);
    CPPUNIT_TEST(testIsRemovedMsResolution);
    CPPUNIT_TEST(testAccountMetadataSyncCompatibility);
    CPPUNIT_TEST(testAccountMetadataSyncFrameBoundaries);
    CPPUNIT_TEST(testAccountMetadataSyncLargeStream);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(ConvInfoSerializationTest, ConvInfoSerializationTest::name());

template<typename Out, typename In>
static Out
repack(const In& in)
{
    msgpack::sbuffer buffer;
    msgpack::pack(buffer, in);
    msgpack::object_handle oh = msgpack::unpack(buffer.data(), buffer.size());
    Out out;
    oh.get().convert(out);
    return out;
}

void
ConvInfoSerializationTest::testAccountMetadataSyncCompatibility()
{
    LegacySyncMsg legacy;
    legacy.p["conversation"]["color"] = "blue";
    auto current = repack<SyncMsg>(legacy);
    CPPUNIT_ASSERT(current.p == legacy.p);
    CPPUNIT_ASSERT(current.ds.metadata.entries.empty());
    CPPUNIT_ASSERT(current.ds.peers.empty());
    CPPUNIT_ASSERT(!current.affectsList());
    current.ds.metadata.entries["jami.channels.v1/id/deleted"] = {42, std::string(64, 'a'), {'1'}};
    CPPUNIT_ASSERT(!current.affectsList());
    auto oldReader = repack<LegacySyncMsg>(current);
    CPPUNIT_ASSERT(oldReader.p == legacy.p);
    auto newReader = repack<SyncMsg>(current);
    CPPUNIT_ASSERT(newReader.ds.metadata == current.ds.metadata);
    CPPUNIT_ASSERT(newReader.p == legacy.p);
    const auto peer = dht::InfoHash::get("contact");
    auto& contact = current.ds.peers[peer];
    contact.added = timePointFromMilliseconds(1000);
    contact.confirmed = true;
    contact.metadata.entries["label"] = {1042, std::string(64, 'a'), {0, 0x80, 0xff}};
    // Contacts are merged and their additions/removals wake devices on their own.
    CPPUNIT_ASSERT(!current.affectsList());
    newReader = repack<SyncMsg>(current);
    CPPUNIT_ASSERT(newReader.ds.peers == current.ds.peers);
    oldReader = repack<LegacySyncMsg>(current);
    CPPUNIT_ASSERT(oldReader.ds.peers.at(peer).confirmed);
    current.ds.devices[dht::PkId::get("device")] = KnownDeviceSync {"device"};
    CPPUNIT_ASSERT(current.affectsList());
}

void
ConvInfoSerializationTest::testAccountMetadataSyncFrameBoundaries()
{
    for (size_t size : {size_t(UINT16_MAX) - 1, size_t(UINT16_MAX), size_t(UINT16_MAX) + 1}) {
        SyncMsg sent;
        auto& entry = sent.ds.metadata.entries["jami.channels.v1/id/content"];
        entry = {1, std::string(64, 'a'), std::vector<uint8_t>(size - 512, 0xff)};
        msgpack::sbuffer buffer(UINT16_MAX);
        msgpack::pack(buffer, sent);
        CPPUNIT_ASSERT(buffer.size() < size);
        entry.value.resize(entry.value.size() + size - buffer.size(), 0xff);
        buffer.clear();
        msgpack::pack(buffer, sent);
        CPPUNIT_ASSERT_EQUAL(size, buffer.size());
        CPPUNIT_ASSERT(sent.ds.metadata.validate());

        size_t received = 0;
        auto reader = dhtnet::buildMsgpackReader<SyncMsg>([&](SyncMsg&& msg) {
            CPPUNIT_ASSERT(msg.ds.metadata == sent.ds.metadata);
            ++received;
            return std::error_code {};
        });
        auto bytes = reinterpret_cast<const uint8_t*>(buffer.data());
        // A partial object must not be delivered, including when it spans frames.
        CPPUNIT_ASSERT_EQUAL(ssize_t(size - 1), reader(bytes, size - 1));
        CPPUNIT_ASSERT_EQUAL(size_t(0), received);
        CPPUNIT_ASSERT_EQUAL(ssize_t(1), reader(bytes + size - 1, 1));
        CPPUNIT_ASSERT_EQUAL(size_t(1), received);
    }
}

void
ConvInfoSerializationTest::testAccountMetadataSyncLargeStream()
{
    SyncMsg sent;
    for (size_t i = 0; i < Metadata::MAX_ENTRIES; ++i) {
        const auto timestamp = static_cast<int64_t>(i) + 1;
        sent.ds.metadata.entries.emplace("key" + std::to_string(i),
                                         MetadataEntry {timestamp,
                                                        std::string(64, 'a'),
                                                        std::vector<uint8_t>(Metadata::MAX_VALUE_BYTES,
                                                                             static_cast<uint8_t>(timestamp))});
    }
    CPPUNIT_ASSERT(sent.ds.metadata.validate());
    msgpack::sbuffer large(UINT16_MAX);
    msgpack::pack(large, sent);
    CPPUNIT_ASSERT(large.size() > Metadata::MAX_ENTRIES * Metadata::MAX_VALUE_BYTES);

    LegacySyncMsg before;
    before.p["conversation"]["color"] = "blue";
    sent.p["conversation"]["color"] = "green";
    SyncMsg after;
    after.p["conversation"]["color"] = "red";
    const std::vector<SyncMsg> expected {repack<SyncMsg>(before), sent, after};

    // The production reader sees a byte stream, not multiplexed frame boundaries.
    // Exercise complete/coalesced objects, full-sized frames, and split headers/buffers.
    msgpack::sbuffer stream(UINT16_MAX);
    msgpack::pack(stream, before);
    msgpack::pack(stream, sent);
    msgpack::pack(stream, after);
    const std::vector<std::vector<size_t>> chunkings {
        {UINT16_MAX},
        {size_t(UINT16_MAX) + 1},
        {1, 2, 3, 7, 4093, UINT16_MAX},
        {stream.size()},
    };
    for (const auto& chunks : chunkings) {
        size_t received = 0;
        auto reader = dhtnet::buildMsgpackReader<SyncMsg>([&](SyncMsg&& msg) {
            CPPUNIT_ASSERT(received < expected.size());
            CPPUNIT_ASSERT(msg.ds.metadata == expected[received].ds.metadata);
            CPPUNIT_ASSERT(msg.p == expected[received].p);
            ++received;
            return std::error_code {};
        });
        size_t legacyReceived = 0;
        auto oldReader = dhtnet::buildMsgpackReader<LegacySyncMsg>([&](LegacySyncMsg&& msg) {
            CPPUNIT_ASSERT(legacyReceived < expected.size());
            CPPUNIT_ASSERT(msg.p == expected[legacyReceived].p);
            ++legacyReceived;
            return std::error_code {};
        });
        for (size_t offset = 0, chunk = 0; offset < stream.size(); ++chunk) {
            const auto length = std::min(chunks[chunk % chunks.size()], stream.size() - offset);
            auto bytes = reinterpret_cast<const uint8_t*>(stream.data() + offset);
            CPPUNIT_ASSERT_EQUAL(ssize_t(length), reader(bytes, length));
            CPPUNIT_ASSERT_EQUAL(ssize_t(length), oldReader(bytes, length));
            offset += length;
        }
        CPPUNIT_ASSERT_EQUAL(expected.size(), received);
        CPPUNIT_ASSERT_EQUAL(expected.size(), legacyReceived);
    }
}

void
ConvInfoSerializationTest::testConvInfoLegacyToNew()
{
    LegacyConvInfo legacy;
    legacy.id = "conv1";
    legacy.created = 1700000001;
    legacy.removed = 1700000002;
    legacy.erased = 1700000003;
    legacy.members = {"alice", "bob"};
    legacy.lastDisplayed = "commitId";
    legacy.mode = ConversationMode::ONE_TO_ONE;

    auto info = repack<ConvInfo>(legacy);
    CPPUNIT_ASSERT_EQUAL(std::string("conv1"), info.id);
    CPPUNIT_ASSERT_EQUAL(int64_t(1700000001000), toMillisecondsSinceEpoch(info.created));
    CPPUNIT_ASSERT_EQUAL(int64_t(1700000002000), toMillisecondsSinceEpoch(info.removed));
    CPPUNIT_ASSERT_EQUAL(int64_t(1700000003000), toMillisecondsSinceEpoch(info.erased));
    CPPUNIT_ASSERT(info.members == legacy.members);
    CPPUNIT_ASSERT_EQUAL(std::string("commitId"), info.lastDisplayed);
    CPPUNIT_ASSERT(info.mode == ConversationMode::ONE_TO_ONE);
    CPPUNIT_ASSERT(info.parent.empty());
    CPPUNIT_ASSERT(!info.inviteAllContacts);
}

void
ConvInfoSerializationTest::testConvInfoNewToLegacy()
{
    ConvInfo info(std::string("conv1"));
    info.created = timePointFromMilliseconds(1700000001123);
    info.removed = timePointFromMilliseconds(1700000002456);
    info.erased = timePointFromMilliseconds(1700000003789);
    info.members = {"alice"};
    info.lastDisplayed = "commitId";
    info.mode = ConversationMode::INVITES_ONLY;

    auto legacy = repack<LegacyConvInfo>(info);
    CPPUNIT_ASSERT_EQUAL(std::string("conv1"), legacy.id);
    CPPUNIT_ASSERT_EQUAL(time_t(1700000001), legacy.created);
    CPPUNIT_ASSERT_EQUAL(time_t(1700000002), legacy.removed);
    CPPUNIT_ASSERT_EQUAL(time_t(1700000003), legacy.erased);
    CPPUNIT_ASSERT(legacy.members == info.members);
    CPPUNIT_ASSERT_EQUAL(std::string("commitId"), legacy.lastDisplayed);
    CPPUNIT_ASSERT(legacy.mode == ConversationMode::INVITES_ONLY);
}

void
ConvInfoSerializationTest::testConvInfoMsgpackRoundtrip()
{
    ConvInfo info(std::string("conv1"));
    info.created = timePointFromMilliseconds(1700000001123);
    info.removed = timePointFromMilliseconds(1700000001124);
    info.members = {"alice", "bob"};
    info.parent = "parent-conversation";
    info.inviteAllContacts = true;
    info.silentAutomaticInvites = true;
    info.setInvitation("alice", info.created, true);
    info.setInvitation("bob", info.created);

    auto out = repack<ConvInfo>(info);
    CPPUNIT_ASSERT(out.created == info.created);
    CPPUNIT_ASSERT(out.removed == info.removed);
    CPPUNIT_ASSERT(out.erased == info.erased);
    CPPUNIT_ASSERT(out.members == info.members);
    CPPUNIT_ASSERT_EQUAL(info.parent, out.parent);
    CPPUNIT_ASSERT(out.inviteAllContacts);
    CPPUNIT_ASSERT(out.silentAutomaticInvites);
    CPPUNIT_ASSERT(out.silentInvites.contains("alice"));
    CPPUNIT_ASSERT(!out.silentInvites.contains("bob"));
    msgpack::zone zone;
    msgpack::object object(info, zone);
    CPPUNIT_ASSERT_EQUAL(info.parent, object.as<ConvInfo>().parent);
    CPPUNIT_ASSERT(object.as<ConvInfo>().inviteAllContacts);
    CPPUNIT_ASSERT(object.as<ConvInfo>().silentAutomaticInvites);
    CPPUNIT_ASSERT(object.as<ConvInfo>().silentInvites.contains("alice"));

    ConvInfo legacySnapshot;
    legacySnapshot.setInvitation("alice", info.created);
    CPPUNIT_ASSERT(!out.mergeInvitations(legacySnapshot));
    CPPUNIT_ASSERT(out.silentInvites.contains("alice"));
    CPPUNIT_ASSERT(legacySnapshot.mergeInvitations(info));
    CPPUNIT_ASSERT(legacySnapshot.silentInvites.contains("alice"));

    ConvInfo newer;
    newer.setInvitation("alice", info.removed);
    CPPUNIT_ASSERT(out.mergeInvitations(newer));
    CPPUNIT_ASSERT(out.invited.at("alice") == info.removed);
    CPPUNIT_ASSERT(!out.silentInvites.contains("alice"));
    CPPUNIT_ASSERT(!out.mergeInvitations(info));
}

void
ConvInfoSerializationTest::testConvInfoJson()
{
    ConvInfo info(std::string("conv1"));
    info.created = timePointFromMilliseconds(1700000001123);
    info.removed = timePointFromMilliseconds(1700000002456);
    info.members = {"alice"};
    info.parent = "parent-conversation";
    info.inviteAllContacts = true;
    info.silentAutomaticInvites = true;
    info.setInvitation("alice", info.created, true);

    // Round-trip via JSON preserves ms
    ConvInfo fromJson(info.toJson());
    CPPUNIT_ASSERT(fromJson.created == info.created);
    CPPUNIT_ASSERT(fromJson.removed == info.removed);
    CPPUNIT_ASSERT_EQUAL(info.parent, fromJson.parent);
    CPPUNIT_ASSERT(fromJson.inviteAllContacts);
    CPPUNIT_ASSERT(fromJson.silentAutomaticInvites);
    CPPUNIT_ASSERT(fromJson.silentInvites.contains("alice"));
    CPPUNIT_ASSERT(fromJson.invited.at("alice") == info.created);

    // Legacy JSON (seconds only, e.g. an old account archive) still loads
    Json::Value legacy;
    legacy[ConversationMapKeys::ID] = "conv1";
    legacy[ConversationMapKeys::CREATED] = Json::Int64(1700000001);
    legacy[ConversationMapKeys::REMOVED] = Json::Int64(1700000002);
    ConvInfo fromLegacy(legacy);
    CPPUNIT_ASSERT_EQUAL(int64_t(1700000001000), toMillisecondsSinceEpoch(fromLegacy.created));
    CPPUNIT_ASSERT_EQUAL(int64_t(1700000002000), toMillisecondsSinceEpoch(fromLegacy.removed));
    CPPUNIT_ASSERT_EQUAL(int64_t(0), toMillisecondsSinceEpoch(fromLegacy.erased));
}

void
ConvInfoSerializationTest::testRequestLegacyToNew()
{
    LegacyConversationRequest legacy;
    legacy.conversationId = "conv1";
    legacy.from = "alice";
    legacy.metadatas = {{"mode", "0"}};
    legacy.received = 1700000001;
    legacy.declined = 1700000002;

    auto req = repack<ConversationRequest>(legacy);
    CPPUNIT_ASSERT_EQUAL(std::string("conv1"), req.conversationId);
    CPPUNIT_ASSERT_EQUAL(std::string("alice"), req.from);
    CPPUNIT_ASSERT(req.metadatas == legacy.metadatas);
    CPPUNIT_ASSERT_EQUAL(int64_t(1700000001000), toMillisecondsSinceEpoch(req.received));
    CPPUNIT_ASSERT_EQUAL(int64_t(1700000002000), toMillisecondsSinceEpoch(req.declined));
}

void
ConvInfoSerializationTest::testRequestNewToLegacy()
{
    ConversationRequest req;
    req.conversationId = "conv1";
    req.from = "alice";
    req.received = timePointFromMilliseconds(1700000001123);
    req.declined = timePointFromMilliseconds(1700000002456);

    auto legacy = repack<LegacyConversationRequest>(req);
    CPPUNIT_ASSERT_EQUAL(std::string("conv1"), legacy.conversationId);
    CPPUNIT_ASSERT_EQUAL(std::string("alice"), legacy.from);
    CPPUNIT_ASSERT_EQUAL(time_t(1700000001), legacy.received);
    CPPUNIT_ASSERT_EQUAL(time_t(1700000002), legacy.declined);
}

void
ConvInfoSerializationTest::testRequestMsgpackRoundtrip()
{
    ConversationRequest req;
    req.conversationId = "conv1";
    req.from = "alice";
    req.metadatas = {{"title", "test"}, {"mode", std::to_string(static_cast<int>(ConversationMode::INVITES_ONLY))}};
    req.received = timePointFromMilliseconds(1700000001123);
    req.silent = true;

    auto out = repack<ConversationRequest>(req);
    CPPUNIT_ASSERT(out.received == req.received);
    CPPUNIT_ASSERT(out.declined == req.declined);
    CPPUNIT_ASSERT(out.metadatas == req.metadatas);
    CPPUNIT_ASSERT(out.silent);
    msgpack::zone zone;
    CPPUNIT_ASSERT(msgpack::object(req, zone).as<ConversationRequest>().silent);
    CPPUNIT_ASSERT_EQUAL(std::string("true"), out.toMap().at("silent"));

    auto json = out.toJson();
    CPPUNIT_ASSERT(ConversationRequest(json).silent);
    json.removeMember("silent");
    CPPUNIT_ASSERT(!ConversationRequest(json).silent);
    json["silent"] = "true";
    json["metadatas"]["silent"] = "true";
    auto invalid = ConversationRequest(json).toMap();
    CPPUNIT_ASSERT(!invalid.contains("silent"));
}

void
ConvInfoSerializationTest::testRequestToMapStaysSeconds()
{
    ConversationRequest req;
    req.conversationId = "conv1";
    req.from = "alice";
    req.received = timePointFromMilliseconds(1700000001123);
    req.declined = timePointFromMilliseconds(1700000002456);

    auto map = req.toMap();
    CPPUNIT_ASSERT_EQUAL(std::string("1700000001"), map.at(ConversationMapKeys::RECEIVED));
    CPPUNIT_ASSERT_EQUAL(std::string("1700000002"), map.at(ConversationMapKeys::DECLINED));
}

void
ConvInfoSerializationTest::testIsRemovedMsResolution()
{
    ConvInfo info(std::string("conv1"));
    info.created = timePointFromMilliseconds(1700000001500);
    // Removed 1 ms later, within the same second: now detectable
    info.removed = timePointFromMilliseconds(1700000001501);
    CPPUNIT_ASSERT(info.isRemoved());
    // Re-created 1 ms after removal
    info.created = timePointFromMilliseconds(1700000001502);
    CPPUNIT_ASSERT(!info.isRemoved());
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::ConvInfoSerializationTest::name());

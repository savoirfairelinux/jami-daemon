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
#include "jamidht/svc_discovery_channel_handler.h"

#include "jamidht/account_manager.h"
#include "jamidht/contact_list.h"
#include "jamidht/service_manager.h"
#include "logger.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace jami {

namespace {

template<typename T>
bool
sendMsg(const std::shared_ptr<dhtnet::ChannelSocket>& s, const T& msg)
{
    if (!s)
        return false;
    msgpack::sbuffer buf;
    msgpack::pack(buf, msg);
    std::error_code ec;
    auto sent = s->write(reinterpret_cast<const uint8_t*>(buf.data()), buf.size(), ec);
    if (ec) {
        JAMI_WARNING("[SvcDiscovery] write error: {}", ec.message());
        return false;
    }
    return sent == buf.size();
}

constexpr const char* SVC_CACHE_FILENAME = "svc_discovery_cache.msgpack";

} // namespace

SvcDiscoveryChannelHandler::SvcDiscoveryChannelHandler(const std::shared_ptr<JamiAccount>& acc,
                                                       dhtnet::ConnectionManager& cm,
                                                       std::filesystem::path cachePath)
    : ChannelHandlerInterface()
    , account_(acc)
    , connectionManager_(cm)
    , state_(std::make_shared<State>())
    , cachePath_(std::move(cachePath))
{
    loadCache();

    // Install the default response callback that populates the cache.
    auto cachePathCopy = cachePath_;
    state_->responseCb = [state = state_, cachePathCopy](const std::string& peerAccountUri,
                                                         const std::string& peerDeviceId,
                                                         const std::vector<svc_protocol::SvcInfo>& services) {
        if (peerDeviceId.empty())
            return;
        DeviceId dev;
        try {
            dev = DeviceId(peerDeviceId);
        } catch (...) {
            return;
        }
        CacheUpdateCb updateCb;
        msgpack::sbuffer buf;
        {
            std::lock_guard lk(state->mtx);
            state->cache[dev] = State::CachedDeviceServices {peerAccountUri, services};
            updateCb = state->cacheUpdateCb;
            msgpack::pack(buf, state->cache);
        }
        // Write to disk outside the lock
        if (!cachePathCopy.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(cachePathCopy, ec);
            std::ofstream out(cachePathCopy / SVC_CACHE_FILENAME, std::ios::binary | std::ios::trunc);
            if (out)
                out.write(buf.data(), buf.size());
        }
        if (updateCb)
            updateCb(peerAccountUri, dev, services);
    };
}

SvcDiscoveryChannelHandler::~SvcDiscoveryChannelHandler() = default;

void
SvcDiscoveryChannelHandler::onCacheUpdated(CacheUpdateCb cb)
{
    std::lock_guard lk(state_->mtx);
    state_->cacheUpdateCb = std::move(cb);
}

void
SvcDiscoveryChannelHandler::setOnResponse(ResponseCb cb)
{
    std::lock_guard lk(state_->mtx);
    state_->responseCb = std::move(cb);
}

svc_protocol::SvcDiscResponse
SvcDiscoveryChannelHandler::buildResponse(JamiAccount& account, const std::string& peerAccountUri)
{
    svc_protocol::SvcDiscResponse out;
    if (const auto& id = account.identity().first)
        out.device = id->getPublicKey().getLongId().toString();
    auto checker = [&account](const std::string& uri) {
        return account.isContact(uri);
    };
    auto visible = account.serviceManager().getVisibleServices(peerAccountUri, checker);
    out.services.reserve(visible.size());
    for (auto& r : visible) {
        svc_protocol::SvcInfo info;
        info.id = std::move(r.id);
        info.name = std::move(r.name);
        info.description = std::move(r.description);
        info.proto = "tcp";
        info.scheme = std::move(r.scheme);
        info.preferred_port = r.preferredPort;
        out.services.push_back(std::move(info));
    }
    return out;
}

void
SvcDiscoveryChannelHandler::connect(const DeviceId& deviceId,
                                    const std::string& /*name*/,
                                    ConnectCb&& cb,
                                    const std::string& /*connectionType*/,
                                    bool /*forceNewConnection*/)
{
    auto userCb = std::make_shared<ConnectCb>(std::move(cb));
    auto state = state_;
    auto wacc = account_;
    connectionManager_.connectDevice(deviceId,
                                     std::string(svc_protocol::DiscoveryChannelName),
                                     [userCb, state, wacc, this](std::shared_ptr<dhtnet::ChannelSocket> socket,
                                                                 const DeviceId& dev) {
                                         if (socket) {
                                             // Retain the channel for its full lifetime so the response
                                             // can come back even if no one else holds it.
                                             auto cert = socket->peerCertificate();
                                             std::string peerAccountUri;
                                             if (cert && cert->issuer)
                                                 peerAccountUri = cert->issuer->getId().toString();
                                             {
                                                 std::lock_guard lk(state->mtx);
                                                 state->channels[peerAccountUri].push_back(socket);
                                             }
                                             socket->onShutdown([state, ws = std::weak_ptr(socket), peerAccountUri](
                                                                    const std::error_code&) {
                                                 auto s = ws.lock();
                                                 if (!s)
                                                     return;
                                                 std::lock_guard lk(state->mtx);
                                                 auto it = state->channels.find(peerAccountUri);
                                                 if (it != state->channels.end()) {
                                                     auto& vec = it->second;
                                                     vec.erase(std::remove(vec.begin(), vec.end(), s), vec.end());
                                                     if (vec.empty())
                                                         state->channels.erase(it);
                                                 }
                                             });
                                             // The initiating side immediately writes a Query so the server
                                             // can respond. We need to install a reader to handle the
                                             // response too.
                                             installReader(socket, peerAccountUri);
                                             if (!sendMsg(socket, svc_protocol::SvcDiscQuery {}))
                                                 JAMI_WARNING("[SvcDiscovery] failed to send SvcDiscQuery to {}",
                                                              peerAccountUri);
                                         }
                                         if (*userCb)
                                             (*userCb)(socket, dev);
                                     });
}

bool
SvcDiscoveryChannelHandler::onRequest(const std::shared_ptr<dht::crypto::Certificate>& peer, const std::string& /*name*/)
{
    return peer && peer->issuer;
}

void
SvcDiscoveryChannelHandler::onReady(const std::shared_ptr<dht::crypto::Certificate>& peer,
                                    const std::string& /*name*/,
                                    std::shared_ptr<dhtnet::ChannelSocket> channel)
{
    if (!channel)
        return;
    // The initiator already retains the socket and installs its reader from
    // connect(); no need to do the work twice.
    if (channel->isInitiator())
        return;
    if (!peer || !peer->issuer) {
        channel->shutdown();
        return;
    }
    auto peerUri = peer->issuer->getId().toString();
    {
        std::lock_guard lk(state_->mtx);
        state_->channels[peerUri].push_back(channel);
    }
    auto state = state_;
    channel->onShutdown([state, ws = std::weak_ptr(channel), peerUri](const std::error_code&) {
        auto s = ws.lock();
        if (!s)
            return;
        std::lock_guard lk(state->mtx);
        auto it = state->channels.find(peerUri);
        if (it != state->channels.end()) {
            auto& vec = it->second;
            vec.erase(std::remove(vec.begin(), vec.end(), s), vec.end());
            if (vec.empty())
                state->channels.erase(it);
        }
    });
    installReader(channel, peer->issuer->getId().toString());
}

void
SvcDiscoveryChannelHandler::installReader(const std::shared_ptr<dhtnet::ChannelSocket>& channel,
                                          std::string peerAccountUri)
{
    auto reader = std::make_shared<msgpack::unpacker>();
    reader->reserve_buffer(4096);
    auto wacc = account_;
    auto state = state_;
    std::weak_ptr<dhtnet::ChannelSocket> wsock = channel;

    channel->setOnRecv([reader, wacc, state, wsock, peerAccountUri = std::move(peerAccountUri)](const uint8_t* data,
                                                                                                size_t size) -> ssize_t {
        if (size == 0)
            return 0;
        if (reader->buffer_capacity() < size)
            reader->reserve_buffer(size);
        std::memcpy(reader->buffer(), data, size);
        reader->buffer_consumed(size);

        msgpack::object_handle oh;
        while (reader->next(oh)) {
            const auto& obj = oh.get();
            const auto type = svc_protocol::peekType(obj);
            const auto v = svc_protocol::peekVersion(obj);
            auto sock = wsock.lock();
            if (!sock)
                return static_cast<ssize_t>(size);
            // The device declared in the messages below is not verified: use the one that
            // authenticated the channel, so that a peer can't replace the services of another.

            if (type == svc_protocol::MsgType::Query) {
                auto acc = wacc.lock();
                if (!acc) {
                    sock->shutdown();
                    continue;
                }
                if (v > svc_protocol::MaxVersion) {
                    svc_protocol::SvcDiscVersionMismatch vm;
                    vm.max_supported = svc_protocol::MaxVersion;
                    sendMsg(sock, vm);
                    continue;
                }
                auto resp = SvcDiscoveryChannelHandler::buildResponse(*acc, peerAccountUri);
                JAMI_LOG("[SvcDiscovery] returning {} service(s) to peer={}", resp.services.size(), peerAccountUri);
                if (!sendMsg(sock, resp))
                    JAMI_WARNING("[SvcDiscovery] failed to send SvcDiscResponse to {}", peerAccountUri);
            } else if (type == svc_protocol::MsgType::ServiceList) {
                svc_protocol::SvcDiscResponse resp;
                try {
                    obj.convert(resp);
                } catch (const std::exception& e) {
                    JAMI_WARNING("[SvcDiscovery] bad service_list: {}", e.what());
                    continue;
                }
                ResponseCb cb;
                {
                    std::lock_guard lk(state->mtx);
                    cb = state->responseCb;
                }
                if (cb)
                    cb(peerAccountUri, sock->deviceId().toString(), resp.services);
                else
                    JAMI_WARNING("[SvcDiscovery] no responseCb set; dropping {} services from {}",
                                 resp.services.size(),
                                 peerAccountUri);
            } else if (type == svc_protocol::MsgType::ServiceUpdate) {
                svc_protocol::SvcDiscServiceUpdate update;
                try {
                    obj.convert(update);
                } catch (const std::exception& e) {
                    JAMI_WARNING("[SvcDiscovery] bad service_update: {}", e.what());
                    continue;
                }
                ResponseCb cb;
                {
                    std::lock_guard lk(state->mtx);
                    cb = state->responseCb;
                }
                if (cb)
                    cb(peerAccountUri, sock->deviceId().toString(), update.services);
            } else if (type == svc_protocol::MsgType::VersionMismatch || type == svc_protocol::MsgType::Error) {
                ResponseCb cb;
                {
                    std::lock_guard lk(state->mtx);
                    cb = state->responseCb;
                }
                if (cb)
                    cb(peerAccountUri, std::string {}, {});
            } else {
                JAMI_WARNING("[SvcDiscovery] unknown message type '{}'", type);
            }
        }
        return static_cast<ssize_t>(size);
    });
}

void
SvcDiscoveryChannelHandler::broadcastServiceUpdate()
{
    auto acc = account_.lock();
    if (!acc)
        return;

    // Snapshot connected peers and their channels under the lock.
    std::map<std::string, std::vector<std::shared_ptr<dhtnet::ChannelSocket>>> snapshot;
    {
        std::lock_guard lk(state_->mtx);
        snapshot = state_->channels;
    }

    if (snapshot.empty())
        return;

    std::size_t peerCount = 0;
    for (const auto& [peerUri, sockets] : snapshot) {
        // Build a per-peer filtered service list.
        auto resp = buildResponse(*acc, peerUri);
        svc_protocol::SvcDiscServiceUpdate update;
        update.device = resp.device;
        update.services = std::move(resp.services);

        for (const auto& sock : sockets)
            sendMsg(sock, update);
        ++peerCount;
    }
    JAMI_LOG("[SvcDiscovery] broadcast service_update to {} peer(s)", peerCount);
}

void
SvcDiscoveryChannelHandler::refreshDevice(const std::string& /*peerUri*/, const DeviceId& deviceId)
{
    connect(deviceId,
            std::string(svc_protocol::DiscoveryChannelName),
            [](std::shared_ptr<dhtnet::ChannelSocket>, const DeviceId&) {
                // Connection callback — nothing needed here; the cache is
                // updated when the response is read via installReader/responseCb.
            });
}

std::vector<SvcDiscoveryChannelHandler::CachedSvcInfo>
SvcDiscoveryChannelHandler::getCachedServices(const std::string& peerUri) const
{
    std::vector<CachedSvcInfo> result;
    std::lock_guard lk(state_->mtx);
    for (const auto& [dev, entry] : state_->cache) {
        if (entry.peerUri == peerUri) {
            for (const auto& svc : entry.services)
                result.push_back(CachedSvcInfo {dev, svc});
        }
    }
    return result;
}

void
SvcDiscoveryChannelHandler::removeDevice(const DeviceId& deviceId)
{
    {
        std::lock_guard lk(state_->mtx);
        state_->cache.erase(deviceId);
    }
    saveCache();
}

void
SvcDiscoveryChannelHandler::saveCache() const
{
    if (cachePath_.empty())
        return;
    std::error_code ec;
    std::filesystem::create_directories(cachePath_, ec);
    std::ofstream out(cachePath_ / SVC_CACHE_FILENAME, std::ios::binary | std::ios::trunc);
    if (out) {
        std::lock_guard lk(state_->mtx);
        msgpack::pack(out, state_->cache);
    } else {
        JAMI_WARNING("[SvcDiscovery] failed to save cache to disk");
    }
}

void
SvcDiscoveryChannelHandler::loadCache()
{
    if (cachePath_.empty())
        return;
    auto path = cachePath_ / SVC_CACHE_FILENAME;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    try {
        auto oh = msgpack::unpack(content.data(), content.size());
        std::lock_guard lk(state_->mtx);
        oh.get().convert(state_->cache);
    } catch (const std::exception& e) {
        JAMI_WARNING("[SvcDiscovery] failed to load cache: {}", e.what());
        return;
    }
    JAMI_LOG("[SvcDiscovery] loaded {} cached device entries from disk", state_->cache.size());
}

} // namespace jami

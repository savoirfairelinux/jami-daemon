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
#include "nack_tracker.h"

#include <algorithm>

namespace jami {

NackTracker::Update
NackTracker::onPacket(uint32_t ssrc, uint16_t sequence, time_point now)
{
    Update update;
    const auto distance = highest_ ? static_cast<int16_t>(sequence - *highest_) : int16_t {0};
    if (!highest_ || distance > static_cast<int>(MAX_MISSING_PACKETS) || distance <= -static_cast<int>(MAX_LATENESS)) {
        highest_ = sequence;
        highestSsrc_ = ssrc;
        missing_.clear();
        update.unrecoverable = true;
        return update;
    }

    if (distance <= 0) {
        update.late = true;
        std::erase_if(missing_, [sequence](const auto& packet) { return packet.sequence == sequence; });
    } else {
        // A restarted encoder keeps the sequence but changes the SSRC, so a packet
        // lost in between can belong to either one.
        for (auto lost = static_cast<uint16_t>(*highest_ + 1); lost != sequence; ++lost) {
            missing_.push_back({highestSsrc_, lost, now, now});
            if (ssrc != highestSsrc_)
                missing_.push_back({ssrc, lost, now, now});
        }
        highest_ = sequence;
        highestSsrc_ = ssrc;
    }

    if (missing_.size() > MAX_MISSING_PACKETS || std::any_of(missing_.begin(), missing_.end(), [&](const auto& packet) {
            return now - packet.detectedAt >= maxWait_;
        })) {
        missing_.clear();
        update.unrecoverable = true;
        return update;
    }

    for (auto& packet : missing_) {
        if (now >= packet.nextRequest) {
            update.toRequest[packet.ssrc].push_back(packet.sequence);
            packet.nextRequest = now + packet.retryInterval;
            packet.retryInterval *= 2;
        }
    }
    return update;
}

} // namespace jami

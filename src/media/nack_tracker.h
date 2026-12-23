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

extern "C" {
#include "srtp.h"
}

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace jami {

class NackTracker
{
public:
    using time_point = std::chrono::steady_clock::time_point;

    static constexpr size_t MAX_MISSING_PACKETS = 128;
    // Packets further behind are rejected by the SRTP replay check.
    static constexpr size_t MAX_LATENESS = SRTP_REPLAY_WINDOW_SIZE;
    static constexpr auto RETRY_INTERVAL = std::chrono::milliseconds(100);

    struct Update
    {
        std::map<uint32_t, std::vector<uint16_t>> toRequest {};
        bool unrecoverable {false};
        bool late {false};
    };

    explicit NackTracker(std::chrono::milliseconds maxWait)
        : maxWait_(maxWait)
    {}

    Update onPacket(uint32_t ssrc, uint16_t sequence, time_point now);

private:
    struct MissingPacket
    {
        uint32_t ssrc {};
        uint16_t sequence {};
        time_point detectedAt {};
        time_point nextRequest {};
        std::chrono::milliseconds retryInterval {RETRY_INTERVAL};
    };

    std::chrono::milliseconds maxWait_;
    std::optional<uint16_t> highest_ {};
    uint32_t highestSsrc_ {};
    std::vector<MissingPacket> missing_ {};
};

} // namespace jami

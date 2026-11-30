/*
 *  Copyright (C) 2026 Savoir-faire Linux Inc.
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

#include "media/audio/audio_device_type.h"

#include <array>
#include <optional>

namespace jami {

// AudioDeviceGuard reports the first and last user of each stream, not whether
// the hardware started. Keep that demand across interruptions and failed starts.
class CallAudioSession
{
public:
    enum class Action { None, Stop, Playback, Duplex };
    struct Retry
    {
        uint64_t token;
        unsigned delayMs;
    };

    bool managed() const { return managed_; }
    bool active() const { return active_; }

    void setManaged(bool managed)
    {
        if (managed_ == managed)
            return;
        managed_ = managed;
        // A recording or the previous call can still hold a guard. Only its
        // last release cancels demand; the session change cancels retries.
        active_ = false;
        update();
    }

    Action setActive(bool active)
    {
        active_ = managed_ && active;
        return update();
    }

    Action request(AudioDeviceType stream, bool enabled)
    {
        if (stream == AudioDeviceType::PLAYBACK || stream == AudioDeviceType::ALL)
            playback_ = enabled;
        if (stream == AudioDeviceType::CAPTURE || stream == AudioDeviceType::ALL)
            capture_ = enabled;
        if (stream == AudioDeviceType::RINGTONE || stream == AudioDeviceType::ALL)
            ringtone_ = enabled;
        return update();
    }

    std::optional<Retry> startFailed()
    {
        static constexpr std::array delays {100u, 300u, 900u};
        if (target_ == Action::Stop || attempts_ == delays.size())
            return std::nullopt;
        return Retry {++token_, delays[attempts_++]};
    }

    Action retry(uint64_t token)
    {
        if (token != token_)
            return Action::None;
        ++token_;
        return target_;
    }

private:
    Action update()
    {
        auto next = Action::Stop;
        if (active_) {
            if (capture_)
                next = Action::Duplex;
            else if (playback_ || ringtone_)
                next = Action::Playback;
        }
        if (next == target_)
            return Action::None;
        // Invalidate delayed starts even if the next call wants the same mode.
        ++token_;
        attempts_ = 0;
        target_ = next;
        return next;
    }

    Action target_ {Action::Stop};
    uint64_t token_ {0};
    unsigned attempts_ {0};
    bool managed_ {false};
    bool active_ {false};
    bool playback_ {false};
    bool capture_ {false};
    bool ringtone_ {false};
};

} // namespace jami

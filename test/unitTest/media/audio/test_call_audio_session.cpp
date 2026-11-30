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

#include "media/audio/coreaudio/ios/call_audio_session.h"

#include <cppunit/extensions/HelperMacros.h>

#include "../../../test_runner.h"

namespace jami {
namespace test {

class CallAudioSessionTest : public CppUnit::TestFixture
{
    using Action = CallAudioSession::Action;
    using Device = AudioDeviceType;

    CPPUNIT_TEST_SUITE(CallAudioSessionTest);
    CPPUNIT_TEST(testActivationOrder);
    CPPUNIT_TEST(testOverlappingGuards);
    CPPUNIT_TEST(testRetry);
    CPPUNIT_TEST(testExhaustion);
    CPPUNIT_TEST(testCancellation);
    CPPUNIT_TEST(testInterruption);
    CPPUNIT_TEST_SUITE_END();

public:
    static std::string name() { return "call_audio_session"; }
    void setUp() override { session_.setManaged(true); }

    void testActivationOrder()
    {
        for (auto first : {Device::CAPTURE, Device::PLAYBACK}) {
            auto second = first == Device::CAPTURE ? Device::PLAYBACK : Device::CAPTURE;
            CPPUNIT_ASSERT(session_.request(first, true) == Action::None);
            CPPUNIT_ASSERT(session_.request(second, true) == Action::None);
            CPPUNIT_ASSERT(session_.setActive(true) == Action::Duplex);
            CPPUNIT_ASSERT(session_.setActive(true) == Action::None);
            session_.setManaged(false);
            session_.request(Device::ALL, false);
            session_.setManaged(true);
        }

        CPPUNIT_ASSERT(session_.setActive(true) == Action::None);
        CPPUNIT_ASSERT(session_.request(Device::PLAYBACK, true) == Action::Playback);
        CPPUNIT_ASSERT(session_.request(Device::CAPTURE, true) == Action::Duplex);
        CPPUNIT_ASSERT(session_.request(Device::PLAYBACK, false) == Action::None);
        CPPUNIT_ASSERT(session_.request(Device::CAPTURE, false) == Action::Stop);
    }

    void testOverlappingGuards()
    {
        session_.setManaged(false);
        session_.request(Device::CAPTURE, true);
        session_.setManaged(true);
        // Acquiring a second guard does not notify the layer.
        CPPUNIT_ASSERT(session_.setActive(true) == Action::Duplex);
        auto previous = session_.startFailed();
        CPPUNIT_ASSERT(previous);
        session_.setManaged(false);
        CPPUNIT_ASSERT(session_.setActive(true) == Action::None);
        session_.setManaged(true);
        CPPUNIT_ASSERT(session_.setActive(true) == Action::Duplex);
        CPPUNIT_ASSERT(session_.retry(previous->token) == Action::None);
        session_.setManaged(false);
        session_.request(Device::CAPTURE, false);
        session_.setManaged(true);
        CPPUNIT_ASSERT(session_.setActive(true) == Action::None);
    }

    void testRetry()
    {
        session_.setActive(true);
        CPPUNIT_ASSERT(session_.request(Device::CAPTURE, true) == Action::Duplex);
        auto retry = session_.startFailed();
        CPPUNIT_ASSERT(retry);
        CPPUNIT_ASSERT(session_.request(Device::PLAYBACK, true) == Action::None);
        CPPUNIT_ASSERT(session_.retry(retry->token) == Action::Duplex);
        CPPUNIT_ASSERT(session_.retry(retry->token) == Action::None);
    }

    void testExhaustion()
    {
        session_.request(Device::CAPTURE, true);
        session_.setActive(true);
        for (unsigned i = 0; i < 3; ++i) {
            auto retry = session_.startFailed();
            CPPUNIT_ASSERT(retry);
            CPPUNIT_ASSERT(session_.setActive(true) == Action::None);
            CPPUNIT_ASSERT(session_.retry(retry->token) == Action::Duplex);
        }
        CPPUNIT_ASSERT(!session_.startFailed());
        CPPUNIT_ASSERT(session_.request(Device::PLAYBACK, true) == Action::None);
        CPPUNIT_ASSERT(!session_.startFailed());
    }

    void testCancellation()
    {
        session_.request(Device::CAPTURE, true);
        session_.setManaged(false);
        CPPUNIT_ASSERT(session_.setActive(true) == Action::None);
        session_.request(Device::CAPTURE, false);

        session_.setManaged(true);
        CPPUNIT_ASSERT(session_.setActive(true) == Action::None);
        session_.request(Device::CAPTURE, true);
        auto first = session_.startFailed();
        CPPUNIT_ASSERT(first);
        CPPUNIT_ASSERT(session_.request(Device::CAPTURE, false) == Action::Stop);
        CPPUNIT_ASSERT(session_.retry(first->token) == Action::None);

        session_.request(Device::CAPTURE, true);
        auto second = session_.startFailed();
        CPPUNIT_ASSERT(second);
        session_.setManaged(false);
        session_.setManaged(true);
        session_.setActive(true);
        session_.request(Device::CAPTURE, true);
        auto current = session_.startFailed();
        CPPUNIT_ASSERT(current);
        CPPUNIT_ASSERT(session_.retry(second->token) == Action::None);
        CPPUNIT_ASSERT(session_.retry(current->token) == Action::Duplex);
    }

    void testInterruption()
    {
        session_.request(Device::PLAYBACK, true);
        session_.request(Device::CAPTURE, true);
        session_.setActive(true);
        auto retry = session_.startFailed();
        CPPUNIT_ASSERT(retry);
        CPPUNIT_ASSERT(session_.setActive(false) == Action::Stop);
        CPPUNIT_ASSERT(session_.retry(retry->token) == Action::None);
        CPPUNIT_ASSERT(session_.request(Device::CAPTURE, false) == Action::None);
        CPPUNIT_ASSERT(session_.setActive(true) == Action::Playback);
        CPPUNIT_ASSERT(session_.request(Device::ALL, false) == Action::Stop);
    }

private:
    CallAudioSession session_;
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(CallAudioSessionTest, CallAudioSessionTest::name());

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::CallAudioSessionTest::name())

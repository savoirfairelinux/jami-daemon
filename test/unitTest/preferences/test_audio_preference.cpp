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

#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include "preferences.h"

#include <yaml-cpp/yaml.h>

#include <string>
#include <utility>

#include "../../test_runner.h"

namespace jami {
namespace test {

class AudioPreferenceTest : public CppUnit::TestFixture
{
public:
    static std::string name() { return "audio_preference"; }

private:
    void testOtherAudioDuckingDefault();
    void testOtherAudioDuckingStrings();
    void testOtherAudioDuckingRoundTrip();
    void testOtherAudioDuckingMissingKey();
    void testOtherAudioDuckingInvalidValue();

    CPPUNIT_TEST_SUITE(AudioPreferenceTest);
    CPPUNIT_TEST(testOtherAudioDuckingDefault);
    CPPUNIT_TEST(testOtherAudioDuckingStrings);
    CPPUNIT_TEST(testOtherAudioDuckingRoundTrip);
    CPPUNIT_TEST(testOtherAudioDuckingMissingKey);
    CPPUNIT_TEST(testOtherAudioDuckingInvalidValue);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(AudioPreferenceTest, AudioPreferenceTest::name());

static YAML::Node
serialized(const AudioPreference& pref)
{
    YAML::Emitter out;
    out << YAML::BeginMap;
    pref.serialize(out);
    out << YAML::EndMap;
    return YAML::Load(out.c_str());
}

void
AudioPreferenceTest::testOtherAudioDuckingDefault()
{
    AudioPreference pref;
    CPPUNIT_ASSERT(pref.getOtherAudioDucking() == OtherAudioDucking::Normal);
}

void
AudioPreferenceTest::testOtherAudioDuckingStrings()
{
    // These strings are the config file and API format: they must not change.
    for (auto [mode, name] :
         {std::pair {OtherAudioDucking::Normal, "normal"}, std::pair {OtherAudioDucking::Light, "light"}}) {
        CPPUNIT_ASSERT_EQUAL(std::string(name), std::string(toString(mode)));
        CPPUNIT_ASSERT(otherAudioDuckingFromString(name) == mode);
    }
    CPPUNIT_ASSERT(!otherAudioDuckingFromString("bogus"));
    CPPUNIT_ASSERT(!otherAudioDuckingFromString("whileSpeaking"));
    CPPUNIT_ASSERT(!otherAudioDuckingFromString(""));
}

void
AudioPreferenceTest::testOtherAudioDuckingRoundTrip()
{
    AudioPreference pref;
    pref.setOtherAudioDucking(OtherAudioDucking::Light);
    auto node = serialized(pref);
    CPPUNIT_ASSERT_EQUAL(std::string("light"), node["audio"]["otherAudioDucking"].as<std::string>());

    AudioPreference loaded;
    loaded.unserialize(node);
    CPPUNIT_ASSERT(loaded.getOtherAudioDucking() == OtherAudioDucking::Light);
}

void
AudioPreferenceTest::testOtherAudioDuckingMissingKey()
{
    // Configs written before this setting existed must still load, keeping
    // the other audio settings and the default ducking.
    AudioPreference pref;
    pref.setEchoCancel("off");
    auto node = serialized(pref);
    node["audio"].remove("otherAudioDucking");

    AudioPreference loaded;
    loaded.unserialize(node);
    CPPUNIT_ASSERT_EQUAL(std::string("off"), loaded.getEchoCanceller());
    CPPUNIT_ASSERT(loaded.getOtherAudioDucking() == OtherAudioDucking::Normal);
}

void
AudioPreferenceTest::testOtherAudioDuckingInvalidValue()
{
    AudioPreference pref;
    auto node = serialized(pref);
    node["audio"]["otherAudioDucking"] = "bogus";

    AudioPreference loaded;
    loaded.setOtherAudioDucking(OtherAudioDucking::Light);
    loaded.unserialize(node);
    CPPUNIT_ASSERT(loaded.getOtherAudioDucking() == OtherAudioDucking::Normal);
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::AudioPreferenceTest::name());

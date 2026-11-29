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

#include <cppunit/TestAssert.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include "test_runner.h"

#include "observer.h"

#include <memory>

namespace jami {
namespace test {

namespace {

using MapSubject = PublishMapSubject<int, int>;

// Mimics a plugin subscriber: it forgets its observable once told it is
// detached, so it never calls detach() itself afterwards.
struct CountingObserver : public Observer<int>
{
    void update(Observable<int>*, const int& v) override
    {
        ++updates;
        last = v;
    }
    void attached(Observable<int>* o) override { observable = o; }
    void detached(Observable<int>*) override
    {
        ++detachedCount;
        observable = nullptr;
    }

    Observable<int>* observable {nullptr};
    int updates {0};
    int detachedCount {0};
    int last {0};
};

} // namespace

class ObserverTest : public CppUnit::TestFixture
{
public:
    static std::string name() { return "observer"; }

private:
    void mapSubjectForwardsData();
    void mapSubjectForgetsObserversWhenSourceDestroyed();
    void mapSubjectDoesNotNotifyDetachedObserversAgain();

    CPPUNIT_TEST_SUITE(ObserverTest);
    CPPUNIT_TEST(mapSubjectForwardsData);
    CPPUNIT_TEST(mapSubjectForgetsObserversWhenSourceDestroyed);
    CPPUNIT_TEST(mapSubjectDoesNotNotifyDetachedObserversAgain);
    CPPUNIT_TEST_SUITE_END();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(ObserverTest, ObserverTest::name());

void
ObserverTest::mapSubjectForwardsData()
{
    PublishObservable<int> source;
    auto subject = std::make_shared<MapSubject>([](const int& v) { return v * 2; });
    CountingObserver observer;

    source.attachPriorityObserver(subject);
    subject->attach(&observer);
    source.publish(21);

    CPPUNIT_ASSERT_EQUAL(1, observer.updates);
    CPPUNIT_ASSERT_EQUAL(42, observer.last);
    CPPUNIT_ASSERT(subject->detach(&observer));
    CPPUNIT_ASSERT_EQUAL(1, observer.detachedCount);
}

void
ObserverTest::mapSubjectForgetsObserversWhenSourceDestroyed()
{
    auto subject = std::make_shared<MapSubject>([](const int& v) { return v; });
    auto observer = std::make_unique<CountingObserver>();
    {
        PublishObservable<int> source;
        source.attachPriorityObserver(subject);
        subject->attach(observer.get());
        CPPUNIT_ASSERT(observer->observable == subject.get());
    }

    CPPUNIT_ASSERT_EQUAL(1, observer->detachedCount);
    CPPUNIT_ASSERT(observer->observable == nullptr);
    // The observer was told it is detached, so the subject must not keep it.
    CPPUNIT_ASSERT_EQUAL(size_t(0), subject->getObserversCount());
    CPPUNIT_ASSERT(!subject->detach(observer.get()));
}

void
ObserverTest::mapSubjectDoesNotNotifyDetachedObserversAgain()
{
    CountingObserver observer;
    {
        auto subject = std::make_shared<MapSubject>([](const int& v) { return v; });
        {
            PublishObservable<int> source;
            source.attachPriorityObserver(subject);
            subject->attach(&observer);
        }
        CPPUNIT_ASSERT_EQUAL(1, observer.detachedCount);
    }
    // Destroying the subject must not call back an already detached observer,
    // which may have been destroyed in the meantime (e.g. plugin unloaded).
    CPPUNIT_ASSERT_EQUAL(1, observer.detachedCount);
}

} // namespace test
} // namespace jami

CORE_TEST_RUNNER(jami::test::ObserverTest::name());

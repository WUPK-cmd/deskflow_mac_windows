/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "EventQueueTests.h"

#include "base/EventQueue.h"

#include <QTest>

#include <chrono>
#include <memory>
#include <thread>

void EventQueueTests::initTestCase()
{
  m_arch.init();
}

void EventQueueTests::dispatchEvent_noHandler_returnsFalse()
{
  EventQueue events;

  QVERIFY(!events.dispatchEvent(Event(EventTypes::ClientDisconnected, this)));
}

void EventQueueTests::dispatchEvent_noTypeHandler_dispatchesUnknownHandler()
{
  EventQueue events;
  bool fallbackCalled = false;
  events.addHandler(EventTypes::Unknown, this, [&fallbackCalled](const Event &) { fallbackCalled = true; });

  QVERIFY(events.dispatchEvent(Event(EventTypes::ClientDisconnected, this)));
  QVERIFY(fallbackCalled);
}

void EventQueueTests::dispatchEvent_handlerRemovesItself_keepsHandlerAliveUntilReturn()
{
  EventQueue events;
  auto handlerLifetime = std::make_shared<int>(1);
  std::weak_ptr<int> handlerLifetimeObserver = handlerLifetime;
  bool handlerAliveAfterRemoval = false;

  events.addHandler(
      EventTypes::ClientDisconnected, this,
      [this, &events, &handlerLifetimeObserver, &handlerAliveAfterRemoval, handlerLifetime](const Event &) {
        events.removeHandler(EventTypes::ClientDisconnected, this);
        handlerAliveAfterRemoval = handlerLifetime != nullptr && !handlerLifetimeObserver.expired();
      }
  );
  handlerLifetime.reset();

  QVERIFY(events.dispatchEvent(Event(EventTypes::ClientDisconnected, this)));
  QVERIFY(handlerAliveAfterRemoval);
  QVERIFY(handlerLifetimeObserver.expired());
}

void EventQueueTests::waitForReady_loopSignalledBeforeWait_returns()
{
  EventQueue events;
  events.addEvent(Event(EventTypes::Quit));
  events.loop();

  events.waitForReady();
}

void EventQueueTests::continuousBufferedEvents_doNotStarveExpiredTimers()
{
  EventQueue events;
  int userEventsHandled = 0;
  bool timerFired = false;

  auto *timer = events.newOneShotTimer(0.005, nullptr);
  events.addHandler(EventTypes::Timer, timer, [&](const Event &) {
    timerFired = true;
    events.deleteTimer(timer);
    timer = nullptr;
    events.addEvent(Event(EventTypes::Quit));
  });

  // Keep the event buffer non-empty on every dispatch until the timer fires
  // or a safety cap is reached. Without periodic timer checks in processEvent(),
  // m_buffer->isEmpty() would stay false until the cap and timerFired would be false.
  events.addHandler(EventTypes::ClientDisconnected, this, [&](const Event &) {
    ++userEventsHandled;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!timerFired && userEventsHandled < 200) {
      events.addEvent(Event(EventTypes::ClientDisconnected, this));
    } else if (!timerFired) {
      events.addEvent(Event(EventTypes::Quit));
    }
  });

  events.addEvent(Event(EventTypes::ClientDisconnected, this));
  events.addEvent(Event(EventTypes::ClientDisconnected, this));
  events.loop();

  if (timer != nullptr) {
    events.deleteTimer(timer);
  }
  QVERIFY2(timerFired, "expired timer was starved by continuous buffered events");
  QVERIFY(userEventsHandled < 200);
}

QTEST_MAIN(EventQueueTests)

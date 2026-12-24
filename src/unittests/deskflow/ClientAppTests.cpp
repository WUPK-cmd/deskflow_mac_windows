// SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#include "MockEventQueue.h"
#include "arch/Arch.h"
#include "base/EventQueueTimer.h"
#include "base/Log.h"
#include "common/Settings.h"
#include "deskflow/ClientApp.h"
#include "deskflow/ipc/CoreIpcServer.h"

#include <QTemporaryDir>
#include <QTest>

#include <map>
#include <memory>

namespace {
class RetryEvents : public MockEventQueue
{
public:
  EventQueueTimer *newOneShotTimer(double, void *) override
  {
    auto timer = std::make_unique<EventQueueTimer>();
    auto *key = timer.get();
    timers.emplace(key, std::move(timer));
    return key;
  }
  void deleteTimer(EventQueueTimer *timer) override
  {
    timers.erase(timer);
  }
  void addHandler(EventTypes type, void *target, const EventHandler &handler) override
  {
    if (type == EventTypes::Timer)
      handlers[target] = handler;
  }
  void removeHandler(EventTypes type, void *target) override
  {
    if (type == EventTypes::Timer)
      handlers.erase(target);
  }
  std::map<void *, EventHandler> handlers;
  std::map<void *, std::unique_ptr<EventQueueTimer>> timers;
};
} // namespace

class ClientAppTests : public QObject
{
  Q_OBJECT
private Q_SLOTS:
  void initTestCase()
  {
#ifdef Q_OS_WIN
    m_arch.init();
#endif
    QVERIFY(m_files.isValid());
    Settings::setSettingsFile(m_files.filePath("settings.ini"));
    Settings::setStateFile(m_files.filePath("state.ini"));
  }

  void successRemembersWorkingAddressInMemory()
  {
    RetryEvents events;
    ClientApp app(&events);
    const auto configured = QStringLiteral("127.0.0.1:23001,127.0.0.1:23002,127.0.0.1:23003");
    Settings::setValue(Settings::Client::RemoteHost, configured);
    app.parseArgs();
    QCOMPARE(app.getCurrentServerAddress().getPort(), 23001);
    app.tryNextServer();
    QCOMPARE(app.getCurrentServerAddress().getPort(), 23002);
    app.handleClientConnected();
    QCOMPARE(app.getCurrentServerAddress().getPort(), 23002);
    app.tryNextServer();
    QCOMPARE(app.getCurrentServerAddress().getPort(), 23001);
    app.tryNextServer();
    QCOMPARE(app.getCurrentServerAddress().getPort(), 23003);
    app.tryNextServer();
    QCOMPARE(app.getCurrentServerAddress().getPort(), 23002);
    QCOMPARE(Settings::value(Settings::Client::RemoteHost).toString(), configured);
  }

  void duplicateAndStaleRetriesDoNotRestartConnectedClient()
  {
    RetryEvents events;
    ClientApp app(&events);
    app.scheduleClientRestart(1);
    app.scheduleClientRestart(1);
    QCOMPARE(events.timers.size(), size_t(1));
    QCOMPARE(events.handlers.size(), size_t(1));
    auto *timer = events.timers.begin()->second.get();
    const auto lateCallback = events.handlers.at(timer);
    app.handleClientConnected();
    QVERIFY(events.timers.empty());
    QVERIFY(events.handlers.empty());
    lateCallback(Event(EventTypes::Timer, nullptr));
    QVERIFY(!app.getClientPtr());
    app.handleClientDisconnected();
    lateCallback(Event(EventTypes::Timer, nullptr));
    QCOMPARE(events.timers.size(), size_t(1));
    QVERIFY(!app.getClientPtr());
    app.stopClient();
    QVERIFY(events.timers.empty());
    QVERIFY(events.handlers.empty());
  }

  void destructionDisarmsOutstandingRetry()
  {
    RetryEvents events;
    {
      ClientApp app(&events);
      app.scheduleClientRestart(1);
      QCOMPARE(events.timers.size(), size_t(1));
    }
    QVERIFY(events.timers.empty());
    QVERIFY(events.handlers.empty());
  }

private:
  Arch m_arch;
  Log m_log;
  QTemporaryDir m_files;
  // Queued status messages stay local to this process. Never listen on the
  // installed application's IPC endpoint or start a platform computer.
  deskflow::core::ipc::CoreIpcServer m_ipc{nullptr};
};

QTEST_GUILESS_MAIN(ClientAppTests)
#include "ClientAppTests.moc"

/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Chris Rizzitello <sithlord48@gmail.com>
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "NetworkMonitorTests.h"

#include "gui/core/NetworkMonitor.h"

#include <QSignalSpy>

using namespace deskflow::gui;
void NetworkMonitorTests::testVirtualInterface()
{
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("vboxnet0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("vboXnet0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("vmnet0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("docker-bridge")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("virbr0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("veth0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("br-0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("tun0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("utun0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("awdl0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("p2p0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("llw0")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("anpi5")));
  QVERIFY(NetworkMonitor::isVirtualInterface(QStringLiteral("tap1")));

  QVERIFY(!NetworkMonitor::isVirtualInterface(QStringLiteral("eth0")));
  QVERIFY(!NetworkMonitor::isVirtualInterface(QStringLiteral("enp0s0f")));
  QVERIFY(!NetworkMonitor::isVirtualInterface(QStringLiteral("wifi")));
  QVERIFY(!NetworkMonitor::isVirtualInterface(QStringLiteral("wlan0")));
}
void NetworkMonitorTests::wiredLanLeadsSuggestionsAndWifiRemainsAvailable()
{
  const QList<NetworkMonitor::Candidate> adapters{
      {QHostAddress("10.0.0.1"), true, false},       {QHostAddress("10.0.0.5"), false, false},
      {QHostAddress("192.168.50.25"), true, false}, {QHostAddress("192.168.50.25"), false, true},
      {QHostAddress("fd00::1"), false, false},       {QHostAddress("fd00::2"), false, true}
  };
  QCOMPARE(
      NetworkMonitor::orderedAddresses(adapters),
      QStringList({"192.168.50.25", "10.0.0.5", "10.0.0.1", "fd00::2", "fd00::1"})
  );
}

void NetworkMonitorTests::wifiBeatsUnconfiguredEthernet()
{
  const QList<NetworkMonitor::Candidate> adapters{
      {QHostAddress("169.254.1.1"), false, true}, {QHostAddress("192.168.1.5"), false, false}
  };
  QCOMPARE(NetworkMonitor::orderedAddresses(adapters), QStringList({"192.168.1.5", "169.254.1.1"}));
  QCOMPARE(NetworkMonitor::orderedAddresses({adapters.first()}), QStringList({"169.254.1.1"}));
  QVERIFY(NetworkMonitor::orderedAddresses({}).isEmpty());
}

QTEST_MAIN(NetworkMonitorTests)

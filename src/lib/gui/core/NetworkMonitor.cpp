/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2025 - 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "NetworkMonitor.h"

#include <QAbstractSocket>
#include <QList>
#include <QNetworkInterface>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <utility>

namespace deskflow::gui {

bool NetworkMonitor::isVirtualInterface(const QString &interfaceName)
{
  // Common virtual network interface patterns
  static const auto virtualRegEx = QRegularExpression(
      QStringLiteral("^vboxnet|vmnet|docker|virbr|veth|br\\-|tun|utun|awdl|p2p|llw|anpi|tap|vEth"),
      QRegularExpression::CaseInsensitiveOption
  );
  return virtualRegEx.match(interfaceName).hasMatch();
}

NetworkMonitor::NetworkMonitor(QObject *parent) : QObject(parent), m_checkTimer(new QTimer(this))
{
  connect(m_checkTimer, &QTimer::timeout, this, &NetworkMonitor::updateNetworkState);
}

void NetworkMonitor::startMonitoring(int intervalMs)
{
  if (m_isMonitoring) {
    return;
  }

  updateNetworkState();

  m_checkTimer->start(intervalMs);
  m_isMonitoring = true;
}

void NetworkMonitor::stopMonitoring()
{
  if (!m_isMonitoring) {
    return;
  }

  m_checkTimer->stop();
  m_isMonitoring = false;
}

QStringList NetworkMonitor::validAddresses()
{
  QList<Candidate> candidates;
  const auto allInterfaces = QNetworkInterface::allInterfaces();
  for (const auto &interface : allInterfaces) {
    if (!(interface.flags() & QNetworkInterface::IsUp) || !(interface.flags() & QNetworkInterface::IsRunning) ||
        (interface.flags() & QNetworkInterface::IsLoopBack)) {
      continue;
    }

    const bool isP2P = (interface.flags() & QNetworkInterface::IsPointToPoint);
    const bool isVirtualType = interface.type() == QNetworkInterface::Virtual;
    const bool isVirtual = isVirtualInterface(interface.humanReadableName()) || isVirtualInterface(interface.name()) ||
                           isP2P || isVirtualType;
    const bool isWired = !isVirtual && interface.type() == QNetworkInterface::Ethernet;
    const auto addressEntries = interface.addressEntries();
    // link-local is only worth offering when it's a physical interface's only address, e.g. a direct ethernet cable
    const bool hasNonLinkLocal = std::ranges::any_of(addressEntries, [](const QNetworkAddressEntry &entry) {
      return !entry.ip().isLoopback() && !entry.ip().isLinkLocal();
    });
    const bool skipLinkLocal = isVirtual || hasNonLinkLocal;

    for (const auto &entry : addressEntries) {
      const QHostAddress address = entry.ip();

      if (address.isNull() || address.isLoopback() || (skipLinkLocal && address.isLinkLocal()))
        continue;
      candidates.append(Candidate{address, isVirtual, isWired});
    }
  }
  return orderedAddresses(std::move(candidates));
}

QStringList NetworkMonitor::orderedAddresses(QList<Candidate> candidates)
{
  // Change suggestions only. Never rebind an active socket or change a user's
  // explicit interface. Prefer Ethernet among equally usable LAN addresses.
  std::ranges::sort(candidates, [](const Candidate &a, const Candidate &b) {
    if (a.address.protocol() != b.address.protocol())
      return a.address.protocol() == QHostAddress::IPv4Protocol;
    if (a.isVirtual != b.isVirtual)
      return !a.isVirtual;
    if (a.address.isLinkLocal() != b.address.isLinkLocal())
      return !a.address.isLinkLocal();
    if (a.address.isPrivateUse() != b.address.isPrivateUse())
      return a.address.isPrivateUse();
    if (a.isWired != b.isWired)
      return a.isWired;
    if (a.address.protocol() == QHostAddress::IPv4Protocol)
      return a.address.toIPv4Address() < b.address.toIPv4Address();
    return a.address.toString() < b.address.toString();
  });

  // Deduplicate after sorting so an earlier virtual adapter cannot hide a
  // physical address with the same IP.
  QSet<QHostAddress> uniqueAddresses;
  QStringList ipList;
  for (const auto &candidate : std::as_const(candidates)) {
    if (!uniqueAddresses.contains(candidate.address)) {
      uniqueAddresses.insert(candidate.address);
      ipList.append(candidate.address.toString());
    }
  }
  return ipList;
}

void NetworkMonitor::setIpAddresses(const QStringList &newAddresses)
{
  if (newAddresses == m_lastAddresses)
    return;
  m_lastAddresses = newAddresses;
  Q_EMIT ipAddressesChanged(m_lastAddresses);
}

void NetworkMonitor::updateNetworkState()
{
  setIpAddresses(validAddresses());
}

} // namespace deskflow::gui

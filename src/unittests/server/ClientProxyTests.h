/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "arch/Arch.h"
#include "base/Log.h"

#include <QObject>

class ClientProxyTests : public QObject
{
  Q_OBJECT

private Q_SLOTS:
  void initTestCase();
  void microphoneRequiresPinnedPeerAndOptIn();
  void microphoneKeepsOnlyFreshFrames();
  void microphoneWaitsForWritableStreamAndTwoAcks();
  void closeQueuesMessageWithoutWaitingForPeer();
  void keyDown_data();
  void keyDown();
  void keyRepeat_data();
  void keyRepeat();
  void keyUp_data();
  void keyUp();

private:
  Arch m_arch;
  Log m_log;
};

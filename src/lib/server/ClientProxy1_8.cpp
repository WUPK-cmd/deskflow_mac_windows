/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2015 - 2021 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "base/Log.h"
#include "deskflow/KeyboardLayoutManager.h"
#include "deskflow/Microphone.h"
#include "deskflow/PacketStreamFilter.h"
#include "deskflow/ProtocolUtil.h"
#include "net/TCPSocket.h"

#include <algorithm>
#include <cstring>

#include "ClientProxy1_8.h"

ClientProxy1_8::ClientProxy1_8(
    const std::string &name, deskflow::IStream *adoptedStream, Server *server, IEventQueue *events,
    QString verifiedFingerprint
)
    : ClientProxy1_7(name, adoptedStream, server, events),
      m_verifiedFingerprint(std::move(verifiedFingerprint)),
      m_nextReport(
          qEnvironmentVariableIntValue("DESKFLOW_INPUT_STATS") == 1 ? Clock::now() + std::chrono::seconds(60)
                                                                    : Clock::time_point::max()
      )
{
  synchronizeLanguages();
}

void ClientProxy1_8::offerMicrophone(OptionsList &options, const QString &targetFingerprint)
{
  m_microphoneOffered = !targetFingerprint.isEmpty() && targetFingerprint == m_verifiedFingerprint;
  m_microphoneReady = false;
  if (m_microphoneOffered) {
    options.push_back(kOptionMicrophoneFollow);
    options.push_back(1);
  }
}

bool ClientProxy1_8::acceptsMicrophone() const
{
  return m_microphoneOffered && m_microphoneReady;
}

bool ClientProxy1_8::canSendMicrophone() const
{
  if (!acceptsMicrophone() || m_microphoneFramesPending >= m_microphoneSentAt.size())
    return false;

  const auto *filter = dynamic_cast<PacketStreamFilter *>(getStream());
  return filter && dynamic_cast<TCPSocket *>(filter->getStream()) && filter->canSendPriorityNow();
}

void ClientProxy1_8::sendMicrophone(const std::string &pcm)
{
  if (pcm.size() != deskflow::Microphone::kFrameBytes || !canSendMicrophone())
    return;

  // Keep the existing two-frame cap. Acks are count-only and arrive over TCP.
  m_microphoneSentAt[m_microphoneFramesPending++] = Clock::now();
  ProtocolUtil::writef(getStream(), deskflow::Microphone::kFrameMessage, &pcm);
}

bool ClientProxy1_8::parseMessage(const uint8_t *code)
{
  if (std::memcmp(code, deskflow::Microphone::kReadyMessage, 4) == 0) {
    m_microphoneReady = m_microphoneOffered;
    return true;
  }
  if (std::memcmp(code, deskflow::Microphone::kAckMessage, 4) == 0) {
    if (m_microphoneFramesPending) {
      const auto now = Clock::now();
      const auto wait = std::chrono::duration_cast<std::chrono::microseconds>(now - m_microphoneSentAt.front());
      m_microphoneSentAt.front() = m_microphoneSentAt.back();
      --m_microphoneFramesPending;
      ++m_framesAcknowledged;
      m_maxAckUs = std::max<int64_t>(m_maxAckUs, wait.count());
      if (now >= m_nextReport) {
        m_nextReport = now + std::chrono::seconds(60);
        LOG_INFO(
            "microphone totals: acknowledged=%llu maxAckUs=%lld", static_cast<unsigned long long>(m_framesAcknowledged),
            static_cast<long long>(m_maxAckUs)
        );
      }
    }
    return true;
  }
  return ClientProxy1_7::parseMessage(code);
}

void ClientProxy1_8::synchronizeLanguages() const
{
  deskflow::KeyboardLayoutManager layoutManager;
  auto localLayouts = layoutManager.getSerializedLocalLayouts();
  if (!localLayouts.empty()) {
    LOG_VERBOSE("send server languages to the client: %s", localLayouts.c_str());
    ProtocolUtil::writef(getStream(), kMsgDLanguageSynchronisation, &localLayouts);
  } else {
    LOG_ERR("failed to read server languages");
  }
}

void ClientProxy1_8::keyDown(KeyID key, KeyModifierMask mask, KeyButton button, const std::string &language)
{
  LOG_VERBOSE(
      "send key down to \"%s\" id=%d, mask=0x%04x, button=0x%04x, layout=%s", getName().c_str(), key, mask, button,
      language.c_str()
  );
  ProtocolUtil::writef(getStream(), kMsgDKeyDown, key, mask, button, &language);
}

void ClientProxy1_8::keyRepeat(
    KeyID key, KeyModifierMask mask, int32_t count, KeyButton button, const std::string &language
)
{
  LOG_VERBOSE(
      "send key repeat to \"%s\" id=%d, mask=0x%04x, count=%d, button=0x%04x, layout=%s", getName().c_str(), key, mask,
      count, button, language.c_str()
  );
  ProtocolUtil::writef(getStream(), kMsgDKeyRepeat, key, mask, count, button, &language);
}

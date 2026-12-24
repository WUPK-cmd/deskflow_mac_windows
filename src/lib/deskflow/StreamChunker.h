/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2013 - 2016 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "deskflow/ClipboardTypes.h"

#include <memory>
#include <string>
#include <vector>

namespace deskflow {
class IStream;
}

// One immutable payload per snapshot. Each transfer owns its own offset and
// sequence number, even when two logical clipboards share the same bytes.
class StreamChunker
{
public:
  using Payload = std::shared_ptr<const std::string>;
  static void sendClipboard(deskflow::IStream *stream, Payload data, ClipboardID id, uint32_t sequence);
  std::vector<uint8_t> nextPacket();
  bool done() const
  {
    return !m_data;
  }

private:
  StreamChunker(Payload data, ClipboardID id, uint32_t sequence);
  Payload m_data;
  ClipboardID m_id;
  uint32_t m_sequence;
  size_t m_offset = 0;
  enum class Phase
  {
    Start,
    Data,
    End
  };
  Phase m_phase = Phase::Start;
};

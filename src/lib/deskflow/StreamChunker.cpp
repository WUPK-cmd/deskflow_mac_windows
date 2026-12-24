/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2013 - 2016 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "deskflow/StreamChunker.h"

#include "deskflow/ClipboardChunk.h"
#include "deskflow/PacketStreamFilter.h"
#include "deskflow/ProtocolTypes.h"
#include "io/IStream.h"

#include <cassert>
#include <string_view>
#include <utility>

static constexpr size_t kChunkSize = 16 * 1024;

StreamChunker::StreamChunker(Payload data, ClipboardID id, uint32_t sequence)
    : m_data(std::move(data)),
      m_id(id),
      m_sequence(sequence)
{
}

void StreamChunker::sendClipboard(deskflow::IStream *stream, Payload data, ClipboardID id, uint32_t sequence)
{
  StreamChunker transfer(std::move(data), id, sequence);
  if (auto *filter = dynamic_cast<PacketStreamFilter *>(stream)) {
    filter->queueClipboard(std::move(transfer));
    return;
  }

  // Unfiltered streams have no scheduler. Use the same encoder for both paths.
  while (!transfer.done()) {
    const auto packet = transfer.nextPacket();
    stream->write(packet.data(), static_cast<uint32_t>(packet.size()));
  }
}

std::vector<uint8_t> StreamChunker::nextPacket()
{
  assert(!done());
  if (m_phase == Phase::Start) {
    m_phase = Phase::Data;
    return ClipboardChunk::encode(m_id, m_sequence, ChunkType::DataStart, std::to_string(m_data->size()));
  }
  if (m_phase == Phase::Data) {
    // Emit one data packet even for an empty payload, as in the original protocol.
    const auto chunk = std::string_view(*m_data).substr(m_offset, kChunkSize);
    m_offset += chunk.size();
    if (m_offset == m_data->size())
      m_phase = Phase::End;
    return ClipboardChunk::encode(m_id, m_sequence, ChunkType::DataChunk, chunk);
  }
  m_data.reset();
  return ClipboardChunk::encode(m_id, m_sequence, ChunkType::DataEnd, {});
}

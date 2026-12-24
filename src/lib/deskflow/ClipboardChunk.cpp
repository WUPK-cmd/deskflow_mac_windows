/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2015 - 2016 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "deskflow/ClipboardChunk.h"

#include "base/Log.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/ProtocolUtil.h"
#include "io/IStream.h"

#include <QtEndian>

#include <cstring>
#include <limits>

namespace {

void clearCachedData(std::string &dataCached)
{
  dataCached.clear();
  dataCached.shrink_to_fit();
}

bool wouldExceed(size_t currentSize, size_t extraSize, size_t limit)
{
  return currentSize > limit || extraSize > limit - currentSize;
}

} // namespace

std::vector<uint8_t> ClipboardChunk::encode(ClipboardID id, uint32_t sequence, uint8_t mark, std::string_view data)
{
  // DCLP%1i%4i%1i%s. Encode directly from a slice of the snapshot so the
  // scheduler only allocates the outgoing packet, never a temporary substring.
  constexpr size_t headerSize = 14;
  std::vector<uint8_t> packet(headerSize + data.size());
  std::memcpy(packet.data(), kMsgDClipboard, 4);
  packet[4] = id;
  qToBigEndian<quint32>(sequence, packet.data() + 5);
  packet[9] = mark;
  qToBigEndian<quint32>(static_cast<quint32>(data.size()), packet.data() + 10);
  if (!data.empty())
    std::memcpy(packet.data() + headerSize, data.data(), data.size());
  return packet;
}

TransferState ClipboardChunk::assemble(
    deskflow::IStream *stream, std::string &dataCached, ClipboardID &id, uint32_t &sequence,
    ClipboardChunkAssemblyState &state, size_t maxDataSize
)
{
  using enum TransferState;
  uint8_t mark;
  std::string data;
  auto reset = [&]() {
    state = {};
    clearCachedData(dataCached);
  };
  auto isOversize = [&]() { return state.expectedSize > maxDataSize; };

  if (!ProtocolUtil::readf(stream, kMsgDClipboard + 4, &id, &sequence, &mark, &data)) {
    reset();
    return Error;
  }

  if (id >= kClipboardEnd) {
    LOG_ERR("clipboard chunk invalid id: %d", id);
    reset();
    return Error;
  }

  if (mark == ChunkType::DataStart) {
    bool ok = false;
    const auto expected = QString::fromStdString(data).toULongLong(&ok);
    if (!ok || expected > std::numeric_limits<size_t>::max()) {
      LOG_ERR("clipboard invalid size header: %s", data.c_str());
      reset();
      return Error;
    }

    clearCachedData(dataCached);
    state.expectedSize = static_cast<size_t>(expected);
    state.active = true;

    if (isOversize()) {
      LOG_WARN("not receiving clipboard data, exceeds limit, size: %zu, limit: %zu", state.expectedSize, maxDataSize);
      return Oversize;
    }

    LOG_DEBUG("start receiving clipboard data, expected size=%zu", state.expectedSize);
    return Started;
  } else if (mark == ChunkType::DataChunk) {
    if (!state.active) {
      LOG_ERR("clipboard data chunk before start");
      reset();
      return Error;
    }

    // sender keeps streaming after an oversize start; drop silently, already logged at start
    if (isOversize()) {
      return Oversize;
    }

    if (wouldExceed(dataCached.size(), data.size(), state.expectedSize)) {
      LOG_ERR(
          "clipboard size exceeds declared, size: %zu, declared: %zu", dataCached.size() + data.size(),
          state.expectedSize
      );
      reset();
      return Error;
    }

    dataCached.append(data);
    return TransferState::InProgress;
  } else if (mark == ChunkType::DataEnd) {
    if (!state.active) {
      LOG_ERR("clipboard end chunk before start");
      reset();
      return Error;
    }

    // end of an oversize transfer: nothing was cached, so skip the size check; already logged at start
    if (isOversize()) {
      reset();
      return Oversize;
    }

    state.active = false;

    if (state.expectedSize != dataCached.size()) {
      LOG_ERR("corrupted clipboard data, expected size=%zu actual size=%zu", state.expectedSize, dataCached.size());
      reset();
      return Error;
    }
    return Finished;
  }

  LOG_ERR("unknown clipboard chunk mark");
  reset();
  return Error;
}

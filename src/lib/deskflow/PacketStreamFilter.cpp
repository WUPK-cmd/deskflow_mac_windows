/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2012 - 2016 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2004 Chris Schoeneman
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "deskflow/PacketStreamFilter.h"
#include "base/IEventQueue.h"
#include "base/Log.h"
#include "deskflow/KeyTypes.h"
#include "deskflow/Microphone.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/StreamChunker.h"
#include <QtEndian>
#include <QtGlobal>
#include <algorithm>

#include <cstring>
#include <iterator>

//
// PacketStreamFilter
//

PacketStreamFilter::PacketStreamFilter(IEventQueue *events, deskflow::IStream *stream, bool adoptStream)
    : StreamFilter(events, stream, adoptStream),
      m_nextReport(
          qEnvironmentVariableIntValue("DESKFLOW_INPUT_STATS") == 1 ? Clock::now() + std::chrono::seconds(60)
                                                                    : Clock::time_point::max()
      ),
      m_events(events)
{
  // do nothing
}

PacketStreamFilter::~PacketStreamFilter()
{
  std::scoped_lock lock{m_mutex};
  cancelOutput();
}

void PacketStreamFilter::close()
{
  std::scoped_lock lock{m_mutex};
  m_size = 0;
  m_buffer.pop(m_buffer.getSize());
  cancelOutput();
  StreamFilter::close();
}

uint32_t PacketStreamFilter::read(void *buffer, uint32_t n)
{
  if (n == 0) {
    return 0;
  }

  std::scoped_lock lock{m_mutex};

  // if not enough data yet then give up
  if (!isReadyNoLock()) {
    return 0;
  }

  // read no more than what's left in the buffered packet
  if (n > m_size) {
    n = m_size;
  }

  // read it
  if (buffer != nullptr) {
    memcpy(buffer, m_buffer.peek(n), n);
  }
  m_buffer.pop(n);
  m_size -= n;

  // get next packet's size if we've finished with this packet and
  // there's enough data to do so.
  if (readPacketSize() && m_inputShutdown && !isReadyNoLock()) {
    if (m_size != 0 || m_buffer.getSize() != 0) {
      rejectInput();
    } else {
      m_events->addEvent(Event(EventTypes::StreamInputShutdown, getEventTarget()));
    }
  }

  return n;
}

void PacketStreamFilter::write(const void *buffer, uint32_t count)
{
  if (count == 0)
    return;

  const auto *data = static_cast<const uint8_t *>(buffer);
  std::scoped_lock lock{m_mutex};
  if (m_outputShutdown) {
    m_events->addEvent(Event(EventTypes::StreamOutputError, getEventTarget()));
    return;
  }

  if (count == 5) {
    if (memcmp(data, kMsgDMouseDown, 4) == 0)
      m_mouseButtons.set(data[4]);
    else if (memcmp(data, kMsgDMouseUp, 4) == 0)
      m_mouseButtons.reset(data[4]);
  }

  const bool clipboard = count >= 4 && memcmp(data, kMsgDClipboard, 4) == 0;
  // Keep the uncontended input path allocation-free, including input arriving
  // during a clipboard cooldown when there are no earlier queued dependencies.
  if (m_output.empty() && !getStream()->hasPendingOutput() && !(clipboard && m_bulkTimer)) {
    writePacket(buffer, count);
    return;
  }

  OutputPacket packet{
      std::vector<uint8_t>(data, data + count),
      count == 8 && memcmp(data, kMsgDMouseMove, 4) == 0 && m_mouseButtons.none(), clipboard
  };
  if (count == 8 && memcmp(data, kMsgDMouseMove, 4) == 0)
    packet.moveQueuedAt = Clock::now();
  const bool micAck = count == 4 && memcmp(data, deskflow::Microphone::kAckMessage, 4) == 0;
  const bool heartbeat = count == 4 && memcmp(data, kMsgCKeepAlive, 4) == 0;
  if (micAck || heartbeat) {
    // Heartbeats and count-only audio acknowledgements have no dependency on
    // a clipboard, paste or no-op reply. Never merge two acknowledgements.
    if (micAck) {
      ++m_stats.priorityMicAcks;
      m_interactiveTurn = true;
    }
    m_output.push_front(std::move(packet));
  } else if (const auto order = inputOrder(data, count); order == InputOrder::Priority) {
    // A paste needs the new contents. Moving without a button down does not.
    // Keep clicks, dragging and screen changes on the original side of the paste.
    const bool freeMotion =
        packet.position || (count == 8 && memcmp(data, kMsgDMouseRelMove, 4) == 0 && m_mouseButtons.none());
    if (!freeMotion && m_motionBeforePaste != m_output.end()) {
      // Until a dependent action is waiting, keep pacing the image normally.
      // Filling the socket early would delay motion even if it jumps the queue.
      if (m_motionBeforePaste->transfer) {
        if (count == 4 && memcmp(data, kMsgCLeave, 4) == 0)
          m_motionBeforePaste->beforePasteAndLeave = true;
        else
          m_motionBeforePaste->pasteBurstLeft = kPasteBurstChunks;
      }
      m_motionBeforePaste = m_output.end();
    }
    const auto start = m_motionBeforePaste != m_output.end() ? m_motionBeforePaste : m_firstTrailingClipboard;
    if (start != m_output.end()) {
      ++m_stats.priorityPasses;
      m_interactiveTurn = true;
    }
    if (packet.position && start != m_output.begin() && std::prev(start)->position) {
      ++m_stats.coalescedPositions;
      *std::prev(start) = std::move(packet);
    } else {
      m_output.insert(start, std::move(packet));
    }
  } else {
    // Save the insertion point before appending a paste chord. Only motion may
    // use it until the next action. Repeats and releases stay behind the paste.
    if (order == InputOrder::Paste)
      m_motionBeforePaste = findClipboardBeforePaste();
    else if (order != InputOrder::PasteTail)
      m_motionBeforePaste = m_output.end();
    appendOutput(std::move(packet));
  }
  m_stats.peakQueueDepth = std::max(m_stats.peakQueueDepth, m_output.size());
  drainOutput();
}

void PacketStreamFilter::appendOutput(OutputPacket packet)
{
  m_output.push_back(std::move(packet));
  if (!m_output.back().clipboard)
    m_firstTrailingClipboard = m_output.end();
  else if (m_firstTrailingClipboard == m_output.end())
    m_firstTrailingClipboard = std::prev(m_output.end());
}

std::list<PacketStreamFilter::OutputPacket>::iterator PacketStreamFilter::findClipboardBeforePaste()
{
  if (m_firstTrailingClipboard != m_output.end())
    return m_firstTrailingClipboard;

  // Super/Meta presses remain ordered barriers on their own, so look past a
  // leading Super/Meta press when it is immediately completed by V to form a paste.
  auto it = m_output.end();
  while (it != m_output.begin()) {
    const auto prev = std::prev(it);
    const auto &pkt = prev->data;
    if (pkt.size() < 8)
      break;
    const bool pressOrRepeat = memcmp(pkt.data(), kMsgDKeyDown1_0, 4) == 0 ||
                               memcmp(pkt.data(), kMsgDKeyDown, 4) == 0 || memcmp(pkt.data(), kMsgDKeyRepeat, 4) == 0;
    const auto key = (uint32_t(pkt[4]) << 8) | uint32_t(pkt[5]);
    const auto mask = (uint32_t(pkt[6]) << 8) | uint32_t(pkt[7]);
    const bool superOrMeta = key == kKeySuper_L || key == kKeySuper_R || key == kKeyMeta_L || key == kKeyMeta_R;
    constexpr auto otherModifiers = KeyModifierControl | KeyModifierAlt | KeyModifierAltGr | KeyModifierShift;
    if (!pressOrRepeat || !superOrMeta || (mask & otherModifiers) != 0)
      break;
    it = prev;
  }

  auto clip = it;
  while (clip != m_output.begin() && std::prev(clip)->clipboard)
    --clip;
  return clip != it ? clip : m_output.end();
}

void PacketStreamFilter::queueClipboard(StreamChunker transfer)
{
  std::scoped_lock lock{m_mutex};
  if (m_outputShutdown) {
    m_events->addEvent(Event(EventTypes::StreamOutputError, getEventTarget()));
    return;
  }
  OutputPacket packet{{}, false, true};
  packet.transfer = std::make_unique<StreamChunker>(std::move(transfer));
  m_motionBeforePaste = m_output.end();
  appendOutput(std::move(packet));
  m_stats.peakQueueDepth = std::max(m_stats.peakQueueDepth, m_output.size());
  drainOutput();
}

bool PacketStreamFilter::canSendPriorityNow() const
{
  std::scoped_lock lock{m_mutex};
  return !m_outputShutdown && m_firstTrailingClipboard == m_output.begin() && !getStream()->hasPendingOutput();
}

PacketStreamFilter::OutputStats PacketStreamFilter::outputStats() const
{
  std::scoped_lock lock{m_mutex};
  return m_stats;
}

PacketStreamFilter::InputOrder PacketStreamFilter::inputOrder(const uint8_t *data, uint32_t count) const
{
  if (count < 4)
    return InputOrder::Ordered;

  // Hide/show must stay ordered with pointer events on both sides of a
  // switch. Neither needs to wait for the remaining chunks of an image.
  if (memcmp(data, kMsgCEnter, 4) == 0 || memcmp(data, kMsgCLeave, 4) == 0)
    return InputOrder::Priority;

  // After a display change the client ignores motion until its new shape
  // is acknowledged. Neither leg of that exchange depends on the clipboard.
  if ((count == 18 && memcmp(data, kMsgDInfo, 4) == 0) || (count == 4 && memcmp(data, kMsgCInfoAck, 4) == 0))
    return InputOrder::Priority;

  // A microphone frame queued behind a paced clipboard would also hold
  // every subsequent mouse move there. Keep frames in input order, after
  // entry and any paste, but ahead of trailing unsent clipboard chunks.
  if (count == 8 + deskflow::Microphone::kFrameBytes && memcmp(data, deskflow::Microphone::kFrameMessage, 4) == 0)
    return InputOrder::Priority;

  if (memcmp(data, kMsgDMouseMove, 4) == 0 || memcmp(data, kMsgDMouseRelMove, 4) == 0 ||
      memcmp(data, kMsgDMouseDown, 4) == 0 || memcmp(data, kMsgDMouseUp, 4) == 0 ||
      memcmp(data, kMsgDMouseWheel, 4) == 0)
    return InputOrder::Priority;

  // All supported key formats retain key and modifier fields at these offsets,
  // including legacy key messages and language-bearing DKDL/DKRP messages.
  const bool down = memcmp(data, kMsgDKeyDown1_0, 4) == 0 || memcmp(data, kMsgDKeyDown, 4) == 0;
  const bool up = (count == 8 || count == 10) && memcmp(data, kMsgDKeyUp, 4) == 0;
  const bool repeat = memcmp(data, kMsgDKeyRepeat, 4) == 0;
  if (count < 8 || (!down && !up && !repeat))
    return InputOrder::Ordered;
  const auto key = (uint32_t(data[4]) << 8) | uint32_t(data[5]);
  const auto mask = (uint32_t(data[6]) << 8) | uint32_t(data[7]);
  constexpr auto dependencyModifiers =
      KeyModifierControl | KeyModifierAlt | KeyModifierMeta | KeyModifierSuper | KeyModifierAltGr;
  const auto chordMask = mask & (dependencyModifiers | KeyModifierShift);
  const bool control = key == kKeyControl_L || key == kKeyControl_R;
  const bool superOrMeta = key == kKeySuper_L || key == kKeySuper_R || key == kKeyMeta_L || key == kKeyMeta_R;
  const bool shift = key == kKeyShift_L || key == kKeyShift_R;
  const bool v = key == 'v' || key == 'V';
  const bool insertKey = key == kKeyInsert || key == kKeyKP_Insert;
  const bool plainControl = chordMask == KeyModifierControl;
  const bool plainSuperOrMeta = chordMask == KeyModifierSuper || chordMask == KeyModifierMeta;
  const bool plainShift = chordMask == KeyModifierShift;
  const bool pasteCombo = ((plainControl || plainSuperOrMeta) && v) || (plainShift && insertKey);
  if (m_motionBeforePaste != m_output.end() &&
      ((up && (control || superOrMeta || shift || v || insertKey)) || (repeat && pasteCombo)))
    return InputOrder::PasteTail;
  if (down && pasteCombo)
    return InputOrder::Paste;

  // Ctrl alone and Select All do not read or replace the clipboard. A queued
  // paste still prevents their releases from passing the corresponding press.
  if (control && !(mask & (dependencyModifiers & ~KeyModifierControl)))
    return InputOrder::Priority;
  if ((key == 'a' || key == 'A') && plainControl)
    return InputOrder::Priority;
  if (mask & dependencyModifiers)
    return InputOrder::Ordered;
  if ((key >= kKeyMeta_L && key <= kKeySuper_R) || key == kKeyAltGr)
    return InputOrder::Ordered;
  if ((mask & KeyModifierShift) &&
      (key == kKeyInsert || key == kKeyDelete || key == kKeyKP_Insert || key == kKeyKP_Delete))
    return InputOrder::Ordered;
  return InputOrder::Priority;
}

void PacketStreamFilter::writePacket(const void *buffer, uint32_t count, bool paceBulk)
{
  constexpr uint32_t headerSize = 4;
  constexpr uint32_t smallPayloadSize = 64;
  uint8_t packet[headerSize + smallPayloadSize];
  qToBigEndian<quint32>(count, packet);

  // Enqueue small input packets in one write so the socket cannot send the header alone.
  if (count <= smallPayloadSize) {
    memcpy(packet + headerSize, buffer, count);
    getStream()->write(packet, headerSize + count);
  } else {
    getStream()->write(packet, headerSize);
    getStream()->write(buffer, count);
  }

  const auto *data = static_cast<const uint8_t *>(buffer);
  if (paceBulk && count >= 10 && memcmp(data, kMsgDClipboard, 4) == 0 && data[9] == ChunkType::DataChunk)
    startBulkTimer();
}

PacketStreamFilter::OutputPacket PacketStreamFilter::takeNextOutput()
{
  // Retain the node (and its position relative to a paste) through DataEnd.
  auto &front = m_output.front();
  if (front.transfer) {
    auto data = front.transfer->nextPacket();
    if (!front.transfer->done())
      return {std::move(data), false, true};
    front.data = std::move(data);
    m_bulkDelayMs = kNormalBulkDelayMs;
    m_clearTurns = 0;
  }
  if (m_firstTrailingClipboard == m_output.begin())
    ++m_firstTrailingClipboard;
  if (m_motionBeforePaste == m_output.begin()) {
    ++m_motionBeforePaste;
    if (m_motionBeforePaste != m_output.end() && !m_motionBeforePaste->clipboard)
      m_motionBeforePaste = m_output.end();
  }
  auto packet = std::move(m_output.front());
  m_output.pop_front();
  // Two clipboard IDs can refer to the same native snapshot. Continue only
  // through adjacent transfers. The paste itself stops this at its generation.
  if (packet.beforePasteAndLeave && !m_output.empty() && m_output.front().transfer)
    m_output.front().beforePasteAndLeave = true;
  if (packet.moveQueuedAt != Clock::time_point{}) {
    const auto now = Clock::now();
    const auto wait = std::chrono::duration_cast<std::chrono::microseconds>(now - packet.moveQueuedAt);
    ++m_stats.queuedMovesSent;
    m_stats.maxMoveWaitUs = std::max<int64_t>(m_stats.maxMoveWaitUs, wait.count());
    reportStats(now);
  }
  return packet;
}

void PacketStreamFilter::reportStats(Clock::time_point now)
{
  if (now < m_nextReport)
    return;
  m_nextReport = now + std::chrono::seconds(60);
  LOG_INFO(
      "output queue totals: peak=%zu priority=%llu merged=%llu queuedMoves=%llu maxMoveWaitUs=%lld "
      "priorityMicAcks=%llu bulkBackoffs=%llu bulkDelayMs=%d",
      m_stats.peakQueueDepth, static_cast<unsigned long long>(m_stats.priorityPasses),
      static_cast<unsigned long long>(m_stats.coalescedPositions),
      static_cast<unsigned long long>(m_stats.queuedMovesSent), static_cast<long long>(m_stats.maxMoveWaitUs),
      static_cast<unsigned long long>(m_stats.priorityMicAcks), static_cast<unsigned long long>(m_stats.bulkBackoffs),
      m_bulkDelayMs
  );
}

void PacketStreamFilter::writeHandoffBatch()
{
  // Once leave is queued after paste, no further pointer input can pass
  // this image. Group a bounded number of unchanged, length-prefixed frames
  // into one socket write. Never include a key or a control message.
  constexpr int maxFrames = 8;
  std::vector<uint8_t> bytes;
  for (int i = 0; i < maxFrames && !m_output.empty() && m_output.front().beforePasteAndLeave; ++i) {
    auto packet = takeNextOutput();
    const auto offset = bytes.size();
    if (i == 0)
      bytes.reserve(maxFrames * (sizeof(quint32) + packet.data.size()));
    bytes.resize(offset + sizeof(quint32));
    qToBigEndian<quint32>(static_cast<quint32>(packet.data.size()), bytes.data() + offset);
    bytes.insert(bytes.end(), packet.data.begin(), packet.data.end());
  }
  getStream()->write(bytes.data(), static_cast<uint32_t>(bytes.size()));
}

void PacketStreamFilter::drainOutput()
{
  // A buffered socket resumes here on output completion. Unbuffered streams can
  // consume the queue immediately without relying on a completion notification.
  while (!m_outputShutdown && !m_output.empty() && !getStream()->hasPendingOutput()) {
    if (m_output.front().clipboard && m_bulkTimer)
      break;
    if (m_output.front().beforePasteAndLeave) {
      writeHandoffBatch();
      // Buffered sockets already yield until StreamOutputFlushed. For a
      // synchronous stream, yield to the event loop between batches instead.
      if (getStream()->hasPendingOutput())
        break;
      if (!m_output.empty() && m_output.front().beforePasteAndLeave)
        startBulkTimer();
      continue;
    }
    auto packet = takeNextOutput();
    writePacket(packet.data.data(), static_cast<uint32_t>(packet.data.size()));
  }
}

void PacketStreamFilter::startBulkTimer()
{
  if (m_bulkTimer)
    return;
  // A click is blocked by a paste. Allow up to four chunks per
  // turn, still checking socket readiness between them.
  // Input or backpressure restores the usual one-chunk budget.
  if (!m_output.empty() && m_output.front().pasteBurstLeft) {
    auto &left = m_output.front().pasteBurstLeft;
    if (!m_interactiveTurn && m_bulkDelayMs <= kNormalBulkDelayMs && --left > 0)
      return;
    left = kPasteBurstChunks;
  }
  m_interactiveTurn = false;
  m_bulkTimer = m_events->newOneShotTimer(m_bulkDelayMs / 1000.0, nullptr);
  if (!m_bulkTimer)
    return;
  m_events->addHandler(EventTypes::Timer, m_bulkTimer, [this](const auto &) {
    std::scoped_lock lock{m_mutex};
    cancelBulkTimer();
    updateBulkPacing();
    const bool wasQueued = !m_output.empty();
    drainOutput();
    if (wasQueued && m_output.empty() && !getStream()->hasPendingOutput())
      m_events->addEvent(Event(EventTypes::StreamOutputFlushed, getEventTarget()));
  });
}

void PacketStreamFilter::updateBulkPacing()
{
  // A socket still busy at the end of a turn is a pressure signal, not a
  // measurement of network RTT. Back off quickly and accelerate cautiously.
  constexpr int minDelayMs = 3;
  constexpr int maxDelayMs = 10;
  if (getStream()->hasPendingOutput()) {
    m_bulkDelayMs = std::min(maxDelayMs, m_bulkDelayMs + 2);
    ++m_stats.bulkBackoffs;
    m_clearTurns = 0;
  } else {
    const int floor = m_interactiveTurn ? kNormalBulkDelayMs : minDelayMs;
    m_bulkDelayMs = std::max(floor, m_bulkDelayMs);
    if (m_interactiveTurn && m_bulkDelayMs == kNormalBulkDelayMs) {
      m_clearTurns = 0;
    } else if (++m_clearTurns == 4) {
      m_bulkDelayMs = std::max(floor, m_bulkDelayMs - 1);
      m_clearTurns = 0;
    }
  }
  if (m_nextReport != Clock::time_point::max())
    reportStats(Clock::now());
}

void PacketStreamFilter::cancelBulkTimer()
{
  if (!m_bulkTimer)
    return;
  m_events->removeHandler(EventTypes::Timer, m_bulkTimer);
  m_events->deleteTimer(m_bulkTimer);
  m_bulkTimer = nullptr;
}

void PacketStreamFilter::cancelOutput()
{
  m_outputShutdown = true;
  cancelBulkTimer();
  m_output.clear();
  m_firstTrailingClipboard = m_output.end();
  m_motionBeforePaste = m_output.end();
  m_mouseButtons.reset();
}

void PacketStreamFilter::flush()
{
  {
    std::scoped_lock lock{m_mutex};
    cancelBulkTimer();
    while (!m_output.empty()) {
      auto packet = takeNextOutput();
      writePacket(packet.data.data(), static_cast<uint32_t>(packet.data.size()), false);
    }
  }
  StreamFilter::flush();
}

void PacketStreamFilter::shutdownOutput()
{
  std::scoped_lock lock{m_mutex};
  cancelOutput();
  StreamFilter::shutdownOutput();
}

bool PacketStreamFilter::hasPendingOutput() const
{
  std::scoped_lock lock{m_mutex};
  return !m_output.empty() || getStream()->hasPendingOutput();
}

void PacketStreamFilter::shutdownInput()
{
  std::scoped_lock lock{m_mutex};
  m_size = 0;
  m_buffer.pop(m_buffer.getSize());
  StreamFilter::shutdownInput();
}

bool PacketStreamFilter::isReady() const
{
  std::scoped_lock lock{m_mutex};
  return isReadyNoLock();
}

uint32_t PacketStreamFilter::getSize() const
{
  std::scoped_lock lock{m_mutex};
  return isReadyNoLock() ? m_size : 0;
}

bool PacketStreamFilter::isReadyNoLock() const
{
  return (m_size != 0 && m_buffer.getSize() >= m_size);
}

bool PacketStreamFilter::readPacketSize()
{
  // note -- m_mutex must be locked on entry

  if (m_size == 0 && m_buffer.getSize() >= 4) {
    uint8_t buffer[4];
    memcpy(buffer, m_buffer.peek(sizeof(buffer)), sizeof(buffer));
    m_buffer.pop(sizeof(buffer));
    m_size =
        ((uint32_t)buffer[0] << 24) | ((uint32_t)buffer[1] << 16) | ((uint32_t)buffer[2] << 8) | (uint32_t)buffer[3];
    if (m_size == 0 || m_size > PROTOCOL_MAX_MESSAGE_LENGTH) {
      rejectInput();
      return false;
    }
  }
  return true;
}

void PacketStreamFilter::rejectInput()
{
  m_inputFailed = true;
  m_size = 0;
  m_buffer.pop(m_buffer.getSize());
  m_events->addEvent(Event(EventTypes::StreamInputFormatError, getEventTarget()));
}

bool PacketStreamFilter::readMore()
{
  if (m_inputFailed)
    return false;

  // note if we have whole packet
  bool wasReady = isReadyNoLock();

  // read more data
  char buffer[4096];
  uint32_t n = getStream()->read(buffer, sizeof(buffer));
  while (n > 0) {
    m_buffer.write(buffer, n);

    // if we don't yet have the next packet size then get it, if possible.
    // Note that we can't wait for whole pending data to arrive because it may be huge in
    // case of malicious or erroneous peer.
    if (!readPacketSize()) {
      return false;
    }

    n = getStream()->read(buffer, sizeof(buffer));
  }

  // note if we now have a whole packet
  bool isReady = isReadyNoLock();

  // if we weren't ready before but now we are then send a
  // input ready event apparently from the filtered stream.
  return (wasReady != isReady);
}

void PacketStreamFilter::filterEvent(const Event &event)
{
  if (event.getType() == EventTypes::StreamOutputFlushed) {
    std::scoped_lock lock{m_mutex};
    drainOutput();
    if (!m_output.empty() || getStream()->hasPendingOutput())
      return;
  } else if (event.getType() == EventTypes::StreamOutputError || event.getType() == EventTypes::StreamOutputShutdown ||
             event.getType() == EventTypes::SocketDisconnected) {
    std::scoped_lock lock{m_mutex};
    cancelOutput();
  } else if (event.getType() == EventTypes::StreamInputReady) {
    std::scoped_lock lock{m_mutex};
    if (!readMore()) {
      return;
    }
  } else if (event.getType() == EventTypes::StreamInputShutdown) {
    // discard this if we have buffered data
    std::scoped_lock lock{m_mutex};
    if (m_inputFailed)
      return;
    m_inputShutdown = true;
    if (isReadyNoLock()) {
      // Let the consumer read buffered packets before delivering shutdown.
      return;
    }
    if (m_size != 0 || m_buffer.getSize() != 0) {
      rejectInput();
      return;
    }
  }

  // pass event
  StreamFilter::filterEvent(event);
}

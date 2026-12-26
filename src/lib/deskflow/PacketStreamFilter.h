/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2012 - 2016 Synergy App Ltd
 * SPDX-FileCopyrightText: (C) 2004 Chris Schoeneman
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "io/StreamBuffer.h"
#include "io/StreamFilter.h"

#include <bitset>
#include <chrono>
#include <list>
#include <memory>
#include <mutex>
#include <vector>

class IEventQueue;
class EventQueueTimer;
class StreamChunker;

//! Packetizing stream filter
/*!
Filters a stream to read and write packets.
*/
class PacketStreamFilter : public StreamFilter
{
public:
  PacketStreamFilter(IEventQueue *events, deskflow::IStream *stream, bool adoptStream = true);
  ~PacketStreamFilter() override;

  void queueClipboard(StreamChunker transfer);
  // Real-time frames may pass bulk data, but must not wait behind a paste.
  bool canSendPriorityNow() const;

  // IStream overrides
  void close() override;
  uint32_t read(void *buffer, uint32_t n) override;
  void write(const void *buffer, uint32_t n) override;
  void flush() override;
  void shutdownInput() override;
  void shutdownOutput() override;
  bool isReady() const override;
  uint32_t getSize() const override;
  bool hasPendingOutput() const override;

  // Per-connection sender queue counters, excluding socket and remote processing time.
  struct OutputStats
  {
    size_t peakQueueDepth = 0;
    uint64_t priorityPasses = 0;
    uint64_t coalescedPositions = 0;
    uint64_t queuedMovesSent = 0;
    int64_t maxMoveWaitUs = 0;
    uint64_t priorityMicAcks = 0;
    uint64_t bulkBackoffs = 0;
  };
  OutputStats outputStats() const;

protected:
  // StreamFilter overrides
  void filterEvent(const Event &) override;

private:
  bool isReadyNoLock() const;
  bool readPacketSize();
  bool readMore();
  void rejectInput();
  void writePacket(const void *buffer, uint32_t count, bool paceBulk = true);
  void writeHandoffBatch();
  void drainOutput();
  void cancelOutput();
  void startBulkTimer();
  void cancelBulkTimer();
  void updateBulkPacing();
  enum class InputOrder
  {
    Ordered,
    Priority,
    Paste,
    PasteTail
  };
  InputOrder inputOrder(const uint8_t *data, uint32_t count) const;

  using Clock = std::chrono::steady_clock;
  void reportStats(Clock::time_point now);
  struct OutputPacket
  {
    std::vector<uint8_t> data;
    bool position;
    bool clipboard;
    bool beforePasteAndLeave = false;
    uint8_t pasteBurstLeft = 0;
    Clock::time_point moveQueuedAt{};
    std::unique_ptr<StreamChunker> transfer{};
  };
  void appendOutput(OutputPacket packet);
  std::list<OutputPacket>::iterator findClipboardBeforePaste();
  OutputPacket takeNextOutput();

private:
  mutable std::mutex m_mutex;
  uint32_t m_size = 0;
  StreamBuffer m_buffer;
  bool m_inputShutdown = false;
  bool m_inputFailed = false;
  OutputStats m_stats;
  Clock::time_point m_nextReport;
  std::list<OutputPacket> m_output;
  // Normal priority input can pass only a trailing run of clipboard chunks.
  std::list<OutputPacket>::iterator m_firstTrailingClipboard = m_output.end();
  // Only button-free motion can pass an image followed by a pending Ctrl+V.
  std::list<OutputPacket>::iterator m_motionBeforePaste = m_output.end();
  std::bitset<256> m_mouseButtons;
  bool m_outputShutdown = false;
  static constexpr int kNormalBulkDelayMs = 5;
  static constexpr uint8_t kPasteBurstChunks = 4;
  int m_bulkDelayMs = kNormalBulkDelayMs;
  int m_clearTurns = 0;
  bool m_interactiveTurn = false;
  EventQueueTimer *m_bulkTimer = nullptr;
  IEventQueue *m_events = nullptr;
};

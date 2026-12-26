// SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#include "OutputSchedulingTests.h"

#include "MockEventQueue.h"
#include "deskflow/KeyTypes.h"
#include "deskflow/Microphone.h"
#include "deskflow/PacketStreamFilter.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/ProtocolUtil.h"
#include "deskflow/StreamChunker.h"
#include "io/IStream.h"

#include <QByteArray>
#include <QList>
#include <QTest>
#include <QtEndian>

#include <deque>
#include <map>
#include <memory>
#include <string>

namespace {

class RecordingEventQueue : public MockEventQueue
{
public:
  struct Timer
  {
    double duration;
    void *target;
  };
  std::map<EventQueueTimer *, std::unique_ptr<Timer>> timers;

  EventQueueTimer *newOneShotTimer(double duration, void *target) override
  {
    auto timer = std::make_unique<Timer>(Timer{duration, target});
    auto *key = reinterpret_cast<EventQueueTimer *>(timer.get());
    if (!target)
      timer->target = key;
    timers.emplace(key, std::move(timer));
    return key;
  }

  void deleteTimer(EventQueueTimer *timer) override
  {
    timers.erase(timer);
  }

  void expireTimers()
  {
    std::vector<EventQueueTimer *> pending;
    for (const auto &[key, timer] : timers)
      pending.push_back(key);
    for (auto *key : pending) {
      if (const auto timer = timers.find(key); timer != timers.end())
        dispatchEvent(Event(EventTypes::Timer, timer->second->target));
    }
  }

  ~RecordingEventQueue() override
  {
    for (const auto &event : posted)
      Event::deleteData(event);
  }

  void addHandler(EventTypes type, void *target, const EventHandler &handler) override
  {
    m_handlers[target][type] = handler;
  }

  void removeHandler(EventTypes type, void *target) override
  {
    const auto targetHandlers = m_handlers.find(target);
    if (targetHandlers != m_handlers.end())
      targetHandlers->second.erase(type);
  }

  void removeHandlers(void *target) override
  {
    m_handlers.erase(target);
  }

  bool dispatchEvent(const Event &event) override
  {
    const auto targetHandlers = m_handlers.find(event.getTarget());
    if (targetHandlers == m_handlers.end())
      return false;

    auto found = targetHandlers->second.find(event.getType());
    if (found == targetHandlers->second.end())
      found = targetHandlers->second.find(EventTypes::Unknown);
    if (found == targetHandlers->second.end())
      return false;

    // A callback can unregister handlers while handling an event.
    const auto handler = found->second;
    handler(event);
    return true;
  }

  void addEvent(Event &&event) override
  {
    posted.push_back(std::move(event));
  }

  std::deque<Event> posted;

private:
  std::map<void *, std::map<EventTypes, EventHandler>, std::less<void *>> m_handlers;
};

class BufferedStream : public deskflow::IStream
{
public:
  explicit BufferedStream(bool buffered = true) : m_buffered(buffered)
  {
  }

  void close() override
  {
    m_closed = true;
    m_pending = false;
  }

  uint32_t read(void *, uint32_t) override
  {
    return 0;
  }

  void write(const void *data, uint32_t size) override
  {
    ++writeAttempts;
    if (m_closed)
      return;
    bytes.append(static_cast<const char *>(data), size);
    if (size)
      m_pending = m_buffered;
  }

  void flush() override
  {
    m_pending = false;
  }

  void shutdownInput() override
  {
  }

  void shutdownOutput() override
  {
    close();
  }

  void *getEventTarget() const override
  {
    return const_cast<BufferedStream *>(this);
  }

  bool isReady() const override
  {
    return false;
  }

  uint32_t getSize() const override
  {
    return 0;
  }

  bool hasPendingOutput() const override
  {
    return m_pending;
  }

  void makeBusy()
  {
    m_pending = true;
  }

  void completeOutput(RecordingEventQueue &events, bool advanceTimers = true)
  {
    m_pending = false;
    events.dispatchEvent(Event(EventTypes::StreamOutputFlushed, getEventTarget()));
    if (advanceTimers)
      events.expireTimers();
  }

  void drainOutput(RecordingEventQueue &events)
  {
    for (int i = 0; i < 100 && (m_pending || !events.timers.empty()); ++i)
      completeOutput(events);
  }

  QList<QByteArray> packets() const
  {
    QList<QByteArray> result;
    qsizetype offset = 0;
    while (bytes.size() - offset >= 4) {
      const auto size = qFromBigEndian<quint32>(bytes.constData() + offset);
      offset += 4;
      if (size > static_cast<quint32>(bytes.size() - offset))
        return {};
      result.append(bytes.mid(offset, size));
      offset += size;
    }
    if (offset != bytes.size())
      return {};
    return result;
  }

  QByteArray bytes;
  int writeAttempts = 0;

private:
  const bool m_buffered;
  bool m_pending = false;
  bool m_closed = false;
};

template <typename... Args> QByteArray message(const char *format, Args... args)
{
  BufferedStream stream(false);
  ProtocolUtil::writef(&stream, format, args...);
  return stream.bytes;
}

QByteArray position(int x, int y)
{
  return message(kMsgDMouseMove, x, y);
}

QByteArray clipboard(uint8_t mark, const std::string &data, ClipboardID id = 0, uint32_t sequence = 7)
{
  return message(kMsgDClipboard, id, sequence, mark, &data);
}

void write(PacketStreamFilter &filter, const QByteArray &packet)
{
  filter.write(packet.constData(), static_cast<uint32_t>(packet.size()));
}

} // namespace

void OutputSchedulingTests::keepsLatestUnsentAbsolutePosition()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();

  write(filter, position(1, 2));
  write(filter, position(3, 4));
  write(filter, position(5, 6));
  QVERIFY(stream.bytes.isEmpty());

  stream.completeOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{position(5, 6)}));
}

void OutputSchedulingTests::sendsOnePacketPerOutputCompletion()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  const auto start = clipboard(ChunkType::DataStart, "3");
  const auto data = clipboard(ChunkType::DataChunk, "ABC");
  const auto end = clipboard(ChunkType::DataEnd, "");

  write(filter, start);
  write(filter, data);
  write(filter, end);
  QCOMPARE(stream.packets(), (QList<QByteArray>{start}));
  stream.completeOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{start, data}));
  stream.completeOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{start, data, end}));
}

void OutputSchedulingTests::prioritizesPositionBeforeTrailingClipboardPackets()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto start = clipboard(ChunkType::DataStart, "3");
  const auto data = clipboard(ChunkType::DataChunk, "ABC");
  const auto end = clipboard(ChunkType::DataEnd, "");

  write(filter, start);
  write(filter, position(1, 2));
  write(filter, data);
  write(filter, position(3, 4));
  write(filter, end);
  stream.drainOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{position(3, 4), start, data, end}));
  QCOMPARE(filter.outputStats().priorityPasses, 2u);
}

void OutputSchedulingTests::respectsControlBarriers_data()
{
  QTest::addColumn<QByteArray>("barrier");
  QTest::addColumn<bool>("overtakesClipboard");
  QTest::newRow("enter") << message(kMsgCEnter, 1, 2, 3, 0) << true;
  QTest::newRow("leave") << message(kMsgCLeave) << true;
  QTest::newRow("display resize") << message(kMsgDInfo, 0, 0, 1920, 1080, 0, 1, 2) << true;
  QTest::newRow("display resize ack") << message(kMsgCInfoAck) << true;
  QTest::newRow("clipboard ownership") << message(kMsgCClipboard, 0, 7) << false;
}

void OutputSchedulingTests::ordinaryInputOvertakesTrailingClipboard_data()
{
  const std::string language = "en";
  QTest::addColumn<QByteArray>("input");
  QTest::newRow("legacy key down") << message(kMsgDKeyDown1_0, 0x61, 0);
  QTest::newRow("key down") << message(kMsgDKeyDown1_1, 0x61, 0, 0x1e);
  QTest::newRow("language key down") << message(kMsgDKeyDown, 0x61, 0, 0x1e, &language);
  QTest::newRow("key up") << message(kMsgDKeyUp, 0x61, 0, 0x1e);
  QTest::newRow("left control press") << message(kMsgDKeyDown1_1, kKeyControl_L, 0, 0x1d);
  QTest::newRow("right control press") << message(kMsgDKeyDown, kKeyControl_R, KeyModifierControl, 0x11d, &language);
  QTest::newRow("legacy control press") << message(kMsgDKeyDown1_0, kKeyControl_L, 0);
  QTest::newRow("control repeat") << message(kMsgDKeyRepeat1_1, kKeyControl_L, KeyModifierControl, 2, 0x1d);
  QTest::newRow("select all") << message(kMsgDKeyDown1_1, 'a', KeyModifierControl, 0x1e);
  QTest::newRow("select all caps") << message(kMsgDKeyDown1_0, 'A', KeyModifierControl | KeyModifierCapsLock);
  QTest::newRow("select all repeat") << message(kMsgDKeyRepeat, 'a', KeyModifierControl, 2, 0x1e, &language);
  QTest::newRow("select all release") << message(kMsgDKeyUp, 'a', KeyModifierControl, 0x1e);
  QTest::newRow("left control release") << message(kMsgDKeyUp, kKeyControl_L, 0, 0x1d);
  QTest::newRow("right control release") << message(kMsgDKeyUp, kKeyControl_R, KeyModifierControl, 0x1d);
  QTest::newRow("legacy control release") << message(kMsgDKeyUp1_0, kKeyControl_R, 0);
  QTest::newRow("key repeat") << message(kMsgDKeyRepeat1_1, 0x61, 0, 2, 0x1e);
  QTest::newRow("shift typing") << message(kMsgDKeyDown1_1, 0x41, KeyModifierShift, 0x1e);
  QTest::newRow("caps typing") << message(kMsgDKeyDown1_1, 0x41, KeyModifierCapsLock, 0x1e);
  QTest::newRow("button down") << message(kMsgDMouseDown, 1);
  QTest::newRow("button up") << message(kMsgDMouseUp, 1);
  QTest::newRow("wheel") << message(kMsgDMouseWheel, 0, 120);
  QTest::newRow("legacy wheel") << message(kMsgDMouseWheel1_0, 120);
  QTest::newRow("relative move") << message(kMsgDMouseRelMove, 4, 5);
}

void OutputSchedulingTests::ordinaryInputOvertakesTrailingClipboard()
{
  QFETCH(QByteArray, input);
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto data = clipboard(ChunkType::DataChunk, "ABC");
  write(filter, data);
  write(filter, input);
  stream.drainOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{input, data}));
}

void OutputSchedulingTests::modifiedKeysRemainClipboardBarriers_data()
{
  QTest::addColumn<QByteArray>("key");
  QTest::newRow("control chord") << message(kMsgDKeyDown1_1, 0x76, KeyModifierControl, 0x2f);
  QTest::newRow("alt chord") << message(kMsgDKeyUp, 0x61, KeyModifierAlt, 0x1e);
  QTest::newRow("meta repeat") << message(kMsgDKeyRepeat1_1, 0x63, KeyModifierMeta, 2, 0x2e);
  QTest::newRow("super chord") << message(kMsgDKeyDown1_0, 0x76, KeyModifierSuper);
  QTest::newRow("shift insert") << message(kMsgDKeyDown1_1, kKeyInsert, KeyModifierShift, 0x52);
  QTest::newRow("shift delete") << message(kMsgDKeyDown1_1, kKeyDelete, KeyModifierShift, 0x53);
  QTest::newRow("shift keypad insert") << message(kMsgDKeyDown1_1, kKeyKP_Insert, KeyModifierShift, 0x52);
  QTest::newRow("control alt A") << message(kMsgDKeyDown1_1, 'a', KeyModifierControl | KeyModifierAlt, 0x1e);
  QTest::newRow("control shift A") << message(kMsgDKeyDown1_1, 'A', KeyModifierControl | KeyModifierShift, 0x1e);
  QTest::newRow("control C") << message(kMsgDKeyDown1_1, 'c', KeyModifierControl, 0x2e);
  QTest::newRow("control shift V") << message(kMsgDKeyDown1_1, 'V', KeyModifierControl | KeyModifierShift, 0x2f);
  QTest::newRow("control with alt") << message(kMsgDKeyUp, kKeyControl_L, KeyModifierAlt, 0x1d);
  QTest::newRow("meta key itself") << message(kMsgDKeyDown1_1, kKeyMeta_R, 0, 0x5c);
}

void OutputSchedulingTests::modifiedKeysRemainClipboardBarriers()
{
  QFETCH(QByteArray, key);
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto data = clipboard(ChunkType::DataChunk, "ABC");
  const auto typing = message(kMsgDKeyDown1_1, 0x61, 0, 0x1e);
  const auto wheel = message(kMsgDMouseWheel, 0, 120);
  write(filter, data);
  write(filter, key);
  write(filter, typing);
  write(filter, wheel);
  stream.drainOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{data, key, typing, wheel}));
}

void OutputSchedulingTests::controlAndSelectionDoNotBlockHandoff()
{
  RecordingEventQueue events;
  BufferedStream stream(false);
  PacketStreamFilter filter(&events, &stream, false);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(32768, 'x'), 0, 7);
  auto expected = stream.packets();
  QCOMPARE(expected.size(), 2);
  const std::string lang = "zh";
  const QList<QByteArray> inputs{
      message(kMsgDKeyDown, kKeyControl_L, 0, 0x1d, &lang),
      position(1, 2),
      message(kMsgDKeyUp, kKeyControl_L, KeyModifierControl, 0x1d),
      message(kMsgCLeave),
      message(kMsgCEnter, 1, 2, 8, 0),
      message(kMsgDKeyDown, kKeyControl_R, KeyModifierControl, 0x11d, &lang),
      message(kMsgDKeyDown, 'a', KeyModifierControl, 0x1e, &lang),
      message(kMsgDKeyUp, 'a', KeyModifierControl, 0x1e),
      message(kMsgDKeyUp, kKeyControl_R, 0, 0x11d),
      position(2, 3),
      message(kMsgCLeave),
      message(kMsgCEnter, 2, 3, 9, 0),
      position(3, 4)
  };
  for (const auto &input : inputs) {
    write(filter, input);
    expected.append(input);
    QCOMPARE(stream.packets(), expected);
  }
  QVERIFY(filter.canSendPriorityNow());
  stream.drainOutput(events);
  expected.append(clipboard(ChunkType::DataChunk, std::string(16384, 'x')));
  expected.append(clipboard(ChunkType::DataEnd, ""));
  QCOMPARE(stream.packets(), expected);
}

void OutputSchedulingTests::pendingPasteAllowsMotionButKeepsFocus()
{
  RecordingEventQueue events;
  BufferedStream stream(false);
  PacketStreamFilter filter(&events, &stream, false);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(32768, 'x'), 0, 7);
  const std::string lang = "zh";
  const auto ctrl = message(kMsgDKeyDown, kKeyControl_L, KeyModifierControl, 0x1d, &lang);
  const auto paste = message(kMsgDKeyDown, 'v', KeyModifierControl, 0x2f, &lang);
  const auto vUp = message(kMsgDKeyUp, 'v', KeyModifierControl, 0x2f);
  const auto ctrlUp = message(kMsgDKeyUp, kKeyControl_L, 0, 0x1d);
  const auto delta = message(kMsgDMouseRelMove, -1, 3);
  const auto leave = message(kMsgCLeave);
  const auto enter = message(kMsgCEnter, 10, 20, 8, 0);
  auto expected = stream.packets();
  write(filter, ctrl);
  write(filter, paste);
  write(filter, position(3, 4));
  write(filter, vUp);
  write(filter, ctrlUp);
  write(filter, delta);
  write(filter, position(5, 6));
  write(filter, leave);
  write(filter, enter);
  write(filter, position(11, 21));
  expected += QList<QByteArray>{ctrl, position(3, 4), delta, position(5, 6)};
  QCOMPARE(stream.packets(), expected);
  QVERIFY(!filter.canSendPriorityNow());
  stream.drainOutput(events);
  expected += QList<QByteArray>{
      clipboard(ChunkType::DataChunk, std::string(16384, 'x')),
      clipboard(ChunkType::DataEnd, ""),
      paste,
      vUp,
      ctrlUp,
      leave,
      enter,
      position(11, 21)
  };
  QCOMPARE(stream.packets(), expected);
  QVERIFY(!filter.hasPendingOutput());
}

void OutputSchedulingTests::pendingPasteRespectsInputBoundaries_data()
{
  QTest::addColumn<QByteArray>("barrier");
  QTest::newRow("click") << message(kMsgDMouseDown, 1);
  QTest::newRow("wheel") << message(kMsgDMouseWheel, 0, 120);
  QTest::newRow("type") << message(kMsgDKeyDown1_1, 'z', 0, 0x2c);
  QTest::newRow("ownership") << message(kMsgCClipboard, 0, 8);
  QTest::newRow("leave") << message(kMsgCLeave);
  QTest::newRow("drag already active") << QByteArray();
}

void OutputSchedulingTests::pendingPasteRespectsInputBoundaries()
{
  QFETCH(QByteArray, barrier);
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  if (barrier.isEmpty())
    write(filter, message(kMsgDMouseDown, 1));
  const auto paste = message(kMsgDKeyDown1_1, 'V', KeyModifierControl, 0x2f);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>("ABC"), 0, 7);
  write(filter, paste);
  if (!barrier.isEmpty())
    write(filter, barrier);
  write(filter, position(4, 5));
  stream.drainOutput(events);
  const auto packets = stream.packets();
  const auto end = packets.indexOf(clipboard(ChunkType::DataEnd, ""));
  QVERIFY(end >= 0);
  QCOMPARE(packets.size() - end, barrier.isEmpty() ? 3 : 4);
  QCOMPARE(packets.at(end + 1), paste);
  if (!barrier.isEmpty())
    QCOMPARE(packets.at(end + 2), barrier);
  QCOMPARE(packets.last(), position(4, 5));
}

void OutputSchedulingTests::pendingPasteCoalescesMotionOnBusySocket()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto start = clipboard(ChunkType::DataStart, "3");
  const auto data = clipboard(ChunkType::DataChunk, "ABC");
  const auto end = clipboard(ChunkType::DataEnd, "");
  const auto paste = message(kMsgDKeyDown1_0, 'v', KeyModifierControl);
  const auto repeat = message(kMsgDKeyRepeat1_0, 'v', KeyModifierControl, 2);
  const auto release = message(kMsgDKeyUp1_0, 'v', KeyModifierControl);
  const auto ctrlUp = message(kMsgDKeyUp1_0, kKeyControl_L, 0);
  for (const auto &packet : {start, data, end, paste, repeat, release, ctrlUp})
    write(filter, packet);
  for (int i = 0; i < 1000; ++i)
    write(filter, position(i, 5));
  QCOMPARE(filter.outputStats().coalescedPositions, 999u);
  stream.completeOutput(events, false);
  stream.completeOutput(events, false);
  write(filter, position(1000, 5));
  stream.completeOutput(events, false);
  stream.completeOutput(events, false);
  write(filter, position(1001, 5));
  stream.drainOutput(events);
  const QList<QByteArray> expected{
      position(999, 5), start, position(1000, 5), data, position(1001, 5), end, paste, repeat, release, ctrlUp
  };
  QCOMPARE(stream.packets(), expected);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>("next"), 0, 8);
  write(filter, position(1002, 5));
  stream.completeOutput(events, false);
  QCOMPARE(stream.packets().last(), position(1002, 5));
}

void OutputSchedulingTests::pasteBurstIsBoundedAndBacksOff()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(16 * 16384, 'y'), 0, 7);
  stream.completeOutput(events, false);
  write(filter, message(kMsgDKeyDown1_1, 'v', KeyModifierControl, 0x2f));
  stream.completeOutput(events, false);
  QCOMPARE(stream.packets().size(), 2);
  events.expireTimers();
  // A paste alone must not fill the socket ahead of later pointer motion.
  QCOMPARE(events.timers.size(), size_t(1));
  stream.completeOutput(events, false);
  QCOMPARE(stream.packets().size(), 3);
  write(filter, message(kMsgDMouseDown, 1));
  events.expireTimers();
  // Each new chunk waits for socket completion, even when a paste is waiting.
  for (int i = 1; i < 4; ++i) {
    QCOMPARE(stream.packets().size(), 3 + i);
    QVERIFY(events.timers.empty());
    stream.completeOutput(events, false);
  }
  QCOMPARE(stream.packets().size(), 7);
  QCOMPARE(events.timers.size(), size_t(1));
  // Expire the turn while the fourth data packet is still in flight.
  events.expireTimers();
  QCOMPARE(filter.outputStats().bulkBackoffs, 1u);
  stream.completeOutput(events, false);
  QCOMPARE(stream.packets().size(), 8);
  QCOMPARE(events.timers.size(), size_t(1));
  stream.completeOutput(events, false);
  QCOMPARE(stream.packets().size(), 8);
  stream.drainOutput(events);
  QVERIFY(!filter.hasPendingOutput());
  QCOMPARE(stream.packets().size(), 20);
  QCOMPARE(stream.packets().last(), message(kMsgDMouseDown, 1));
  // The next transfer must begin at normal speed.
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(32768, 'z'), 0, 8);
  stream.completeOutput(events, false);
  QCOMPARE(events.timers.size(), size_t(1));
  QCOMPARE(events.timers.begin()->second->duration, 0.005);
}

void OutputSchedulingTests::pasteThenLeaveDrainsOnSocketCompletion()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  constexpr int chunks = 40;
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(chunks * 16384, 'x'), 0, 7);
  stream.completeOutput(events, false);
  QCOMPARE(stream.packets().size(), 2);
  const auto paste = message(kMsgDKeyDown1_1, 'v', KeyModifierControl, 0x2f);
  const auto leave = message(kMsgCLeave);
  write(filter, paste);
  write(filter, leave);
  stream.completeOutput(events, false);
  events.expireTimers();
  const auto first = stream.packets();
  QVERIFY(first.size() > 3);
  QVERIFY(first.size() < chunks);
  QVERIFY(stream.hasPendingOutput());
  const auto attempts = stream.writeAttempts;
  const auto heartbeat = message(kMsgCKeepAlive);
  write(filter, heartbeat);
  events.dispatchEvent(Event(EventTypes::StreamOutputFlushed, stream.getEventTarget()));
  QCOMPARE(stream.writeAttempts, attempts);
  stream.completeOutput(events, false);
  QCOMPARE(stream.packets().last(), heartbeat);
  // The socket already limits the sender to a single batch in flight.
  // No timer ticks should be needed for the rest of the handoff.
  for (int i = 0; i < chunks && filter.hasPendingOutput(); ++i)
    stream.completeOutput(events, false);
  QVERIFY(!filter.hasPendingOutput());
  QVERIFY(events.timers.empty());
  const auto packets = stream.packets();
  QCOMPARE(packets.count(clipboard(ChunkType::DataChunk, std::string(16384, 'x'))), chunks);
  QCOMPARE(packets.last(3), (QList<QByteArray>{clipboard(ChunkType::DataEnd, ""), paste, leave}));
}

void OutputSchedulingTests::superAndShiftInsertPasteAccelerateMotionAndHandoff()
{
  const std::string lang = "zh";
  // 1) Win/Command+V sequence: Super press is an ordered barrier on its own,
  //    but once completed by V, motion passes the image and CLeave batches it.
  {
    RecordingEventQueue events;
    BufferedStream stream;
    PacketStreamFilter filter(&events, &stream, false);
    constexpr int chunks = 32;
    StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(chunks * 16384, 'w'), 0, 9);
    stream.completeOutput(events, false);
    QCOMPARE(stream.packets().size(), 2);

    const auto superDown = message(kMsgDKeyDown, kKeySuper_L, 0, 0x5b, &lang);
    const auto vDown = message(kMsgDKeyDown, 'v', KeyModifierSuper, 0x2f, &lang);
    const auto vUp = message(kMsgDKeyUp, 'v', KeyModifierSuper, 0x2f);
    const auto superUp = message(kMsgDKeyUp, kKeySuper_L, 0, 0x5b);
    const auto move1 = position(10, 20);
    const auto move2 = position(30, 40);
    const auto leave = message(kMsgCLeave);

    write(filter, superDown);
    write(filter, vDown);
    stream.makeBusy();
    write(filter, move1);
    write(filter, vUp);
    write(filter, superUp);
    write(filter, move2);
    write(filter, leave);

    stream.completeOutput(events, false);
    events.expireTimers();
    for (int i = 0; i < chunks && filter.hasPendingOutput(); ++i)
      stream.completeOutput(events, false);
    QVERIFY(!filter.hasPendingOutput());

    const auto packets = stream.packets();
    const auto endIdx = packets.indexOf(clipboard(ChunkType::DataEnd, "", 0, 9));
    const auto moveIdx = packets.indexOf(move2);
    QVERIFY(moveIdx >= 0 && moveIdx < endIdx);
    QCOMPARE(packets.count(clipboard(ChunkType::DataChunk, std::string(16384, 'w'), 0, 9)), chunks);
    QCOMPARE(
        packets.last(6),
        (QList<QByteArray>{clipboard(ChunkType::DataEnd, "", 0, 9), superDown, vDown, vUp, superUp, leave})
    );
  }

  // 2) Shift+Insert sequence: Shift press already overtakes bulk; Insert completes
  //    the paste barrier while still permitting motion and leave batching.
  {
    RecordingEventQueue events;
    BufferedStream stream;
    PacketStreamFilter filter(&events, &stream, false);
    constexpr int chunks = 24;
    StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(chunks * 16384, 'i'), 0, 10);
    stream.completeOutput(events, false);

    const auto shiftDown = message(kMsgDKeyDown, kKeyShift_L, 0, 0x2a, &lang);
    const auto insDown = message(kMsgDKeyDown, kKeyInsert, KeyModifierShift, 0x52, &lang);
    const auto insUp = message(kMsgDKeyUp, kKeyInsert, KeyModifierShift, 0x52);
    const auto shiftUp = message(kMsgDKeyUp, kKeyShift_L, 0, 0x2a);
    const auto move = position(55, 66);
    const auto leave = message(kMsgCLeave);

    write(filter, shiftDown);
    write(filter, insDown);
    write(filter, move);
    write(filter, insUp);
    write(filter, shiftUp);
    write(filter, leave);

    stream.completeOutput(events, false);
    events.expireTimers();
    for (int i = 0; i < chunks && filter.hasPendingOutput(); ++i)
      stream.completeOutput(events, false);
    QVERIFY(!filter.hasPendingOutput());

    const auto packets = stream.packets();
    const auto endIdx = packets.indexOf(clipboard(ChunkType::DataEnd, "", 0, 10));
    const auto moveIdx = packets.indexOf(move);
    QVERIFY(moveIdx >= 0 && moveIdx < endIdx);
    QCOMPARE(packets.count(clipboard(ChunkType::DataChunk, std::string(16384, 'i'), 0, 10)), chunks);
    QCOMPARE(
        packets.last(5),
        (QList<QByteArray>{clipboard(ChunkType::DataEnd, "", 0, 10), insDown, insUp, shiftUp, leave})
    );
  }
}

void OutputSchedulingTests::pasteThenLeaveYieldsOnSynchronousStreams()
{
  RecordingEventQueue events;
  BufferedStream stream(false);
  PacketStreamFilter filter(&events, &stream, false);
  const auto paste = message(kMsgDKeyDown1_1, 'v', KeyModifierControl, 0x2f);
  const auto leave = message(kMsgCLeave);
  constexpr int chunks = 32;
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(chunks * 16384, 's'), 0, 7);
  write(filter, paste);
  write(filter, leave);
  const auto attempts = stream.writeAttempts;
  events.expireTimers();
  QCOMPARE(stream.writeAttempts, attempts + 1);
  const auto first = stream.packets();
  QVERIFY(first.size() > 2 && first.size() < chunks);
  QCOMPARE(events.timers.size(), size_t(1));
  QVERIFY(!stream.hasPendingOutput());
  stream.drainOutput(events);
  QVERIFY(!filter.hasPendingOutput());
  const auto packets = stream.packets();
  QCOMPARE(packets.count(clipboard(ChunkType::DataChunk, std::string(16384, 's'))), chunks);
  QCOMPARE(packets.last(3), (QList<QByteArray>{clipboard(ChunkType::DataEnd, ""), paste, leave}));
}

void OutputSchedulingTests::pasteThenLeavePreservesClipboardGenerations()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto ctrl = message(kMsgDKeyDown1_1, kKeyControl_L, 0, 0x1d);
  const auto paste = message(kMsgDKeyDown1_1, 'v', KeyModifierControl, 0x2f);
  const auto vUp = message(kMsgDKeyUp, 'v', KeyModifierControl, 0x2f);
  const auto ctrlUp = message(kMsgDKeyUp, kKeyControl_L, 0, 0x1d);
  const auto leave = message(kMsgCLeave);
  const auto enter = message(kMsgCEnter, 1, 2, 8, 0);
  QList<QByteArray> expected;
  for (int generation = 0; generation < 2; ++generation) {
    if (generation) {
      write(filter, enter);
      expected.append(enter);
    }
    expected.append(ctrl);
    const std::string block(16384, generation ? 'B' : 'A');
    const auto image = std::make_shared<const std::string>(block + block + "tail");
    for (ClipboardID id = 0; id < kClipboardEnd; ++id) {
      const auto sequence = 7 + generation;
      StreamChunker::sendClipboard(&filter, image, id, sequence);
      expected += QList<QByteArray>{
          clipboard(ChunkType::DataStart, std::to_string(image->size()), id, sequence),
          clipboard(ChunkType::DataChunk, block, id, sequence), clipboard(ChunkType::DataChunk, block, id, sequence),
          clipboard(ChunkType::DataChunk, "tail", id, sequence), clipboard(ChunkType::DataEnd, "", id, sequence)
      };
    }
    for (const auto &packet : {ctrl, paste, vUp, ctrlUp, leave})
      write(filter, packet);
    expected += QList<QByteArray>{paste, vUp, ctrlUp, leave};
  }
  for (int i = 0; i < expected.size() && filter.hasPendingOutput(); ++i)
    stream.completeOutput(events, false);
  QCOMPARE(stream.packets(), expected);
  QVERIFY(!filter.hasPendingOutput());
}

void OutputSchedulingTests::disconnectDuringPasteDropsPendingHandoff()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  auto image = std::make_shared<const std::string>(2 * 1024 * 1024, 'x');
  const std::weak_ptr<const std::string> held = image;
  StreamChunker::sendClipboard(&filter, std::move(image), 0, 7);
  write(filter, message(kMsgDKeyDown1_1, 'v', KeyModifierControl, 0x2f));
  write(filter, message(kMsgCLeave));
  stream.completeOutput(events);
  QVERIFY(!held.expired());
  const auto before = stream.bytes;
  events.dispatchEvent(Event(EventTypes::SocketDisconnected, stream.getEventTarget()));
  stream.completeOutput(events);
  QVERIFY(held.expired());
  QVERIFY(events.timers.empty());
  QCOMPARE(stream.bytes, before);
  for (const auto &packet : stream.packets())
    QVERIFY(packet.startsWith("DCLP") && quint8(packet[9]) != ChunkType::DataEnd);

  // A new connection using the same event queue starts with only the new clipboard.
  BufferedStream reconnected;
  PacketStreamFilter next(&events, &reconnected, false);
  StreamChunker::sendClipboard(&next, std::make_shared<const std::string>("new"), 0, 8);
  reconnected.drainOutput(events);
  QVERIFY(!next.hasPendingOutput());
  QCOMPARE(
      reconnected.packets(), (QList<QByteArray>{
                                 clipboard(ChunkType::DataStart, "3", 0, 8),
                                 clipboard(ChunkType::DataChunk, "new", 0, 8), clipboard(ChunkType::DataEnd, "", 0, 8)
                             })
  );
  QCOMPARE(stream.bytes, before);
}

void OutputSchedulingTests::heartbeatBypassesQueuedPasteBarrier()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto data = clipboard(ChunkType::DataChunk, "ABC");
  const auto paste = message(kMsgDKeyDown1_1, 0x76, KeyModifierControl, 0x2f);
  const auto heartbeat = message(kMsgCKeepAlive);
  write(filter, data);
  write(filter, paste);
  write(filter, heartbeat);
  stream.drainOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{heartbeat, data, paste}));
}

void OutputSchedulingTests::bulkFeedWaitsForTimerWhileInputRemainsImmediate()
{
  RecordingEventQueue events;
  BufferedStream stream(false);
  PacketStreamFilter filter(&events, &stream, false);
  const auto first = clipboard(ChunkType::DataChunk, "ABC");
  const auto second = clipboard(ChunkType::DataChunk, "DEF");
  const auto typing = message(kMsgDKeyDown1_1, 0x61, 0, 0x1e);
  write(filter, first);
  write(filter, second);
  QCOMPARE(stream.packets(), (QList<QByteArray>{first}));
  QCOMPARE(events.timers.size(), size_t(1));
  write(filter, typing);
  QCOMPARE(stream.packets(), (QList<QByteArray>{first, typing}));
  events.dispatchEvent(Event(EventTypes::StreamOutputFlushed, stream.getEventTarget()));
  QCOMPARE(stream.packets(), (QList<QByteArray>{first, typing}));
  events.expireTimers();
  QCOMPARE(stream.packets(), (QList<QByteArray>{first, typing, second}));
}

void OutputSchedulingTests::microphoneDoesNotTrapMotionBehindClipboard()
{
  RecordingEventQueue events;
  BufferedStream stream(false);
  PacketStreamFilter filter(&events, &stream, false);
  const auto enter = message(kMsgCEnter, 0, 50, 7, 0);
  const auto first = clipboard(ChunkType::DataChunk, "ABC");
  const auto second = clipboard(ChunkType::DataChunk, "DEF");
  const std::string payload(deskflow::Microphone::kFrameBytes, '\0');
  const auto frame = message(deskflow::Microphone::kFrameMessage, &payload);
  const auto paste = message(kMsgDKeyDown1_1, 0x76, KeyModifierControl, 0x2f);
  write(filter, enter);
  write(filter, first);
  write(filter, second);
  QVERIFY(filter.canSendPriorityNow());
  write(filter, frame);
  write(filter, position(4, 50));
  QCOMPARE(stream.packets(), (QList<QByteArray>{enter, first, frame, position(4, 50)}));
  write(filter, paste);
  QVERIFY(!filter.canSendPriorityNow());
  write(filter, frame);
  events.expireTimers();
  QVERIFY(filter.canSendPriorityNow());
  QCOMPARE(stream.packets(), (QList<QByteArray>{enter, first, frame, position(4, 50), second, paste, frame}));
}

void OutputSchedulingTests::microphoneAcksBypassReverseTransferAndNoops()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  const auto ack = message(deskflow::Microphone::kAckMessage);
  const auto noop = message(kMsgCNoop);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>("image"), 1, 8);
  stream.completeOutput(events, false);
  write(filter, noop);
  write(filter, ack);
  write(filter, ack);
  write(filter, ack + "x");
  stream.completeOutput(events, false);
  stream.completeOutput(events, false);
  const QList<QByteArray> early{
      clipboard(ChunkType::DataStart, "5", 1, 8), clipboard(ChunkType::DataChunk, "image", 1, 8), ack, ack
  };
  QCOMPARE(stream.packets(), early);
  QCOMPARE(filter.outputStats().priorityMicAcks, 2u);
  stream.drainOutput(events);
  QCOMPARE(stream.packets(), early + QList<QByteArray>({clipboard(ChunkType::DataEnd, "", 1, 8), noop, ack + "x"}));
}

void OutputSchedulingTests::bulkPacingAdaptsToPressureAndRecovers()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(64 * 16384, 'p'), 0, 7);
  stream.completeOutput(events, false);
  QCOMPARE(events.timers.size(), size_t(1));
  QCOMPARE(events.timers.begin()->second->duration, 0.005);
  // Expire the timer while the socket is still busy. No additional write
  // can take place until the socket subsequently reports completion.
  for (int i = 0; i < 5; ++i) {
    const auto before = stream.writeAttempts;
    events.expireTimers();
    QCOMPARE(stream.writeAttempts, before);
    stream.completeOutput(events, false);
    QCOMPARE(events.timers.size(), size_t(1));
    QVERIFY(events.timers.begin()->second->duration <= 0.010);
  }
  QCOMPARE(events.timers.begin()->second->duration, 0.010);
  QCOMPARE(filter.outputStats().bulkBackoffs, 5u);
  for (int i = 0; i < 40; ++i) {
    stream.completeOutput(events);
    QCOMPARE(events.timers.size(), size_t(1));
    QVERIFY(events.timers.begin()->second->duration >= 0.003);
  }
  QCOMPARE(events.timers.begin()->second->duration, 0.003);
  stream.drainOutput(events);
  QVERIFY(!filter.hasPendingOutput());
  QCOMPARE(stream.packets().size(), 66);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>("new"), 1, 8);
  stream.completeOutput(events, false);
  QCOMPARE(events.timers.begin()->second->duration, 0.005);
}

void OutputSchedulingTests::bulkPacingProtectsActiveInput()
{
  RecordingEventQueue events;
  BufferedStream stream(false);
  PacketStreamFilter filter(&events, &stream, false);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(20 * 16384, 'p'), 0, 7);
  for (int i = 0; i < 10; ++i)
    events.expireTimers();
  QCOMPARE(events.timers.size(), size_t(1));
  QCOMPARE(events.timers.begin()->second->duration, 0.003);
  write(filter, position(99, 1));
  QCOMPARE(stream.packets().last(), position(99, 1));
  events.expireTimers();
  QCOMPARE(events.timers.begin()->second->duration, 0.005);
  for (int i = 0; i < 6; ++i) {
    write(filter, message(deskflow::Microphone::kAckMessage));
    events.expireTimers();
    QCOMPARE(events.timers.begin()->second->duration, 0.005);
  }
}

void OutputSchedulingTests::rapidReentryDoesNotWaitForClipboardOrKeypress()
{
  RecordingEventQueue events;
  BufferedStream stream(false);
  PacketStreamFilter filter(&events, &stream, false);
  const auto first = clipboard(ChunkType::DataChunk, "ABC");
  const auto second = clipboard(ChunkType::DataChunk, "DEF");
  const auto leave = message(kMsgCLeave);
  const auto enter = message(kMsgCEnter, 0, 70, 8, 0);
  write(filter, first);
  write(filter, second);
  write(filter, position(0, 42));
  write(filter, leave);
  write(filter, enter);
  write(filter, position(5, 70));
  const QList<QByteArray> expected{first, position(0, 42), leave, enter, position(5, 70)};
  QCOMPARE(stream.packets(), expected);
  events.expireTimers();
  QCOMPARE(stream.packets(), expected + QList<QByteArray>{second});
}

void OutputSchedulingTests::destructionCancelsBulkTimer()
{
  RecordingEventQueue events;
  BufferedStream stream(false);
  auto filter = std::make_unique<PacketStreamFilter>(&events, &stream, false);
  write(*filter, clipboard(ChunkType::DataChunk, "ABC"));
  QCOMPARE(events.timers.size(), size_t(1));
  auto *timer = events.timers.begin()->first;
  write(*filter, clipboard(ChunkType::DataChunk, "DEF"));
  filter.reset();
  QVERIFY(events.timers.empty());
  const auto attempts = stream.writeAttempts;
  QVERIFY(!events.dispatchEvent(Event(EventTypes::Timer, timer)));
  QCOMPARE(stream.writeAttempts, attempts);
}

void OutputSchedulingTests::terminationCancelsBulkTimer_data()
{
  QTest::addColumn<int>("termination");
  QTest::newRow("close") << 0;
  QTest::newRow("shutdown output") << 1;
  QTest::newRow("output failure") << 2;
  QTest::newRow("socket disconnect") << 3;
}

void OutputSchedulingTests::terminationCancelsBulkTimer()
{
  QFETCH(int, termination);
  RecordingEventQueue events;
  BufferedStream stream(false);
  PacketStreamFilter filter(&events, &stream, false);
  write(filter, clipboard(ChunkType::DataChunk, "ABC"));
  QCOMPARE(events.timers.size(), size_t(1));
  auto *timer = events.timers.begin()->first;
  write(filter, clipboard(ChunkType::DataChunk, "DEF"));
  if (termination == 0)
    filter.close();
  else if (termination == 1)
    filter.shutdownOutput();
  else
    events.dispatchEvent(Event(
        termination == 2 ? EventTypes::StreamOutputError : EventTypes::SocketDisconnected, stream.getEventTarget()
    ));
  QVERIFY(events.timers.empty());
  const auto attempts = stream.writeAttempts;
  QVERIFY(!events.dispatchEvent(Event(EventTypes::Timer, timer)));
  stream.completeOutput(events);
  QCOMPARE(stream.writeAttempts, attempts);
}

void OutputSchedulingTests::inputKeepsRelativeOrderWhileOvertakingBulk()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto data = clipboard(ChunkType::DataChunk, "ABC");
  const QList<QByteArray> inputs{
      position(1, 2),
      message(kMsgDKeyDown1_1, 0x61, 0, 0x1e),
      message(kMsgDKeyUp, 0x61, 0, 0x1e),
      message(kMsgDMouseDown, 1),
      position(3, 4),
      position(5, 6),
      message(kMsgDMouseUp, 1),
      message(kMsgDMouseWheel, 0, 120),
      message(kMsgDMouseRelMove, 7, 8)
  };
  write(filter, data);
  for (const auto &packet : inputs)
    write(filter, packet);
  stream.drainOutput(events);
  auto expected = inputs;
  expected.append(data);
  QCOMPARE(stream.packets(), expected);
}

void OutputSchedulingTests::respectsControlBarriers()
{
  QFETCH(QByteArray, barrier);
  QFETCH(bool, overtakesClipboard);
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto start = clipboard(ChunkType::DataStart, "3");
  const auto data = clipboard(ChunkType::DataChunk, "ABC");

  write(filter, start);
  write(filter, position(1, 2));
  write(filter, barrier);
  write(filter, data);
  write(filter, position(3, 4));
  stream.drainOutput(events);
  if (overtakesClipboard)
    QCOMPARE(stream.packets(), (QList<QByteArray>{position(1, 2), barrier, position(3, 4), start, data}));
  else
    QCOMPARE(stream.packets(), (QList<QByteArray>{position(1, 2), start, barrier, position(3, 4), data}));
}

void OutputSchedulingTests::preservesClipboardBeforePasteKeys()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto start = clipboard(ChunkType::DataStart, "3");
  const auto data = clipboard(ChunkType::DataChunk, "ABC");
  const auto end = clipboard(ChunkType::DataEnd, "");
  const auto controlDown = message(kMsgDKeyDown1_1, 0xffe3, 2, 0x1d);
  const auto pasteDown = message(kMsgDKeyDown1_1, 0x76, 2, 0x2f);

  write(filter, start);
  write(filter, data);
  write(filter, end);
  write(filter, controlDown);
  write(filter, pasteDown);
  const auto release = message(kMsgDKeyUp, kKeyControl_L, 0, 0x1d);
  write(filter, release);
  stream.drainOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{start, data, end, controlDown, pasteDown, release}));
}

void OutputSchedulingTests::preservesDragMovesUntilEveryButtonIsReleased()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto leftDown = message(kMsgDMouseDown, 1);
  const auto rightDown = message(kMsgDMouseDown, 2);
  const auto leftUp = message(kMsgDMouseUp, 1);
  const auto rightUp = message(kMsgDMouseUp, 2);

  const QList<QByteArray> beforeRelease{leftDown, position(1, 1), position(2, 2), rightDown, position(3, 3),
                                        leftUp,   position(4, 4), position(5, 5), rightUp};
  for (const auto &packet : beforeRelease)
    write(filter, packet);
  write(filter, position(6, 6));
  write(filter, position(7, 7));
  stream.drainOutput(events);
  auto expected = beforeRelease;
  expected.append(position(7, 7));
  QCOMPARE(stream.packets(), expected);
}

void OutputSchedulingTests::preservesRelativeMotion()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto first = message(kMsgDMouseRelMove, 4, -2);
  const auto second = message(kMsgDMouseRelMove, -3, 5);
  write(filter, first);
  write(filter, second);
  stream.drainOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{first, second}));
}

void OutputSchedulingTests::ignoresStaleAndRepeatedOutputCompletion()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  write(filter, position(1, 1));
  write(filter, position(2, 2));
  write(filter, position(3, 3));
  events.dispatchEvent(Event(EventTypes::StreamOutputFlushed, stream.getEventTarget()));
  QCOMPARE(stream.packets(), (QList<QByteArray>{position(1, 1)}));
  stream.completeOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{position(1, 1), position(3, 3)}));
  stream.completeOutput(events);
  stream.completeOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{position(1, 1), position(3, 3)}));
}

void OutputSchedulingTests::closeCancelsPendingPackets()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  write(filter, position(1, 2));
  write(filter, clipboard(ChunkType::DataStart, "3"));
  filter.close();
  const auto attempts = stream.writeAttempts;
  stream.completeOutput(events);
  stream.completeOutput(events);
  QVERIFY(stream.bytes.isEmpty());
  QCOMPARE(stream.writeAttempts, attempts);
}

void OutputSchedulingTests::shutdownOutputCancelsPendingPackets()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  write(filter, clipboard(ChunkType::DataStart, "3"));
  write(filter, position(1, 2));
  filter.shutdownOutput();
  const auto attempts = stream.writeAttempts;
  stream.completeOutput(events);
  stream.completeOutput(events);
  QVERIFY(stream.bytes.isEmpty());
  QCOMPARE(stream.writeAttempts, attempts);
}

void OutputSchedulingTests::flushDrainsScheduledPacketsBeforeReturning()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto start = clipboard(ChunkType::DataStart, "3");
  const auto data = clipboard(ChunkType::DataChunk, "ABC");
  const auto end = clipboard(ChunkType::DataEnd, "");
  const auto key = message(kMsgDKeyDown1_1, 0x76, 2, 0x2f);
  write(filter, start);
  write(filter, position(1, 2));
  write(filter, data);
  write(filter, position(3, 4));
  write(filter, end);
  write(filter, key);

  filter.flush();

  const QList<QByteArray> expected{position(3, 4), start, data, end, key};
  QCOMPARE(stream.packets(), expected);
  QVERIFY(!stream.hasPendingOutput());
  stream.completeOutput(events);
  QCOMPARE(stream.packets(), expected);
}

void OutputSchedulingTests::outputFailureCancelsPendingPackets_data()
{
  QTest::addColumn<int>("eventType");
  QTest::newRow("output error") << static_cast<int>(EventTypes::StreamOutputError);
  QTest::newRow("output shutdown") << static_cast<int>(EventTypes::StreamOutputShutdown);
  QTest::newRow("socket disconnected") << static_cast<int>(EventTypes::SocketDisconnected);
}

void OutputSchedulingTests::outputFailureCancelsPendingPackets()
{
  QFETCH(int, eventType);
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  const auto sent = position(1, 2);
  write(filter, sent);
  write(filter, clipboard(ChunkType::DataStart, "3"));
  write(filter, position(3, 4));
  const auto attempts = stream.writeAttempts;

  QVERIFY(events.dispatchEvent(Event(static_cast<EventTypes>(eventType), stream.getEventTarget())));
  stream.completeOutput(events);
  stream.completeOutput(events);
  write(filter, position(5, 6));

  QCOMPARE(stream.packets(), (QList<QByteArray>{sent}));
  QCOMPARE(stream.writeAttempts, attempts);
}

void OutputSchedulingTests::unbufferedOutputPreservesImmediateOrder()
{
  RecordingEventQueue events;
  BufferedStream stream(false);
  PacketStreamFilter filter(&events, &stream, false);
  const QList<QByteArray> expected{position(1, 2), position(3, 4),           message(kMsgDMouseDown, 1),
                                   position(5, 6), message(kMsgDMouseUp, 1), message(kMsgCLeave)};
  for (const auto &packet : expected)
    write(filter, packet);
  QCOMPARE(stream.packets(), expected);
}

void OutputSchedulingTests::streamsHaveIndependentPendingPositions()
{
  RecordingEventQueue events;
  BufferedStream first;
  BufferedStream second;
  PacketStreamFilter firstFilter(&events, &first, false);
  PacketStreamFilter secondFilter(&events, &second, false);
  first.makeBusy();
  second.makeBusy();
  write(firstFilter, position(1, 2));
  write(secondFilter, position(3, 4));
  write(firstFilter, position(5, 6));
  write(secondFilter, position(7, 8));

  first.completeOutput(events);
  QCOMPARE(first.packets(), (QList<QByteArray>{position(5, 6)}));
  QVERIFY(second.bytes.isEmpty());
  second.completeOutput(events);
  QCOMPARE(second.packets(), (QList<QByteArray>{position(7, 8)}));
}

void OutputSchedulingTests::clipboardChunksAreBoundedAndTransfersStaySerialized()
{
  RecordingEventQueue events;
  std::string first(2 * 16 * 1024 + 17, '\0');
  for (size_t i = 0; i < first.size(); ++i)
    first[i] = static_cast<char>(i % 256);
  const std::string second(16 * 1024, 'Z');
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(first), 0, 7);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(second), 1, 8);
  QCOMPARE(filter.outputStats().peakQueueDepth, 2u);
  QVERIFY(events.posted.empty());
  stream.drainOutput(events);

  ClipboardID activeId = kClipboardEnd;
  QList<int> completed;
  std::string assembled;
  size_t expectedSize = 0;
  for (const auto &packet : stream.packets()) {
    QVERIFY(packet.size() >= 14);
    QCOMPARE(packet.first(4), QByteArray("DCLP"));
    const auto id = static_cast<ClipboardID>(packet[4]);
    const auto sequence = qFromBigEndian<quint32>(packet.constData() + 5);
    const auto mark = static_cast<uint8_t>(packet[9]);
    const auto size = qFromBigEndian<quint32>(packet.constData() + 10);
    const auto data = packet.mid(14);
    QCOMPARE(data.size(), static_cast<qsizetype>(size));
    QCOMPARE(sequence, id == 0 ? 7u : 8u);
    if (mark == ChunkType::DataStart) {
      QCOMPARE(activeId, kClipboardEnd);
      activeId = id;
      expectedSize = data.toULongLong();
      assembled.clear();
    } else if (mark == ChunkType::DataChunk) {
      QCOMPARE(id, activeId);
      QVERIFY2(size <= 16 * 1024, "A clipboard data chunk exceeds the 16 KiB scheduling budget");
      assembled.append(data.constData(), size);
    } else {
      QCOMPARE(mark, static_cast<uint8_t>(ChunkType::DataEnd));
      QCOMPARE(id, activeId);
      QCOMPARE(assembled.size(), expectedSize);
      QCOMPARE(assembled, id == 0 ? first : second);
      completed.append(id);
      activeId = kClipboardEnd;
    }
  }
  QCOMPARE(activeId, kClipboardEnd);
  QCOMPARE(completed, (QList<int>{0, 1}));
}

void OutputSchedulingTests::largeClipboardUsesOneQueueEntryAndPreservesPaste()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  constexpr size_t size = 16 * 1024 * 1024;
  auto payload = std::make_shared<const std::string>(size, 'x');
  std::weak_ptr<const std::string> held = payload;
  StreamChunker::sendClipboard(&filter, std::move(payload), 0, 7);
  QCOMPARE(filter.outputStats().peakQueueDepth, 1u);
  QVERIFY(events.posted.empty());
  QVERIFY(stream.bytes.isEmpty());
  QVERIFY(!held.expired());

  stream.completeOutput(events, false);
  stream.completeOutput(events, false);
  const auto move = position(3, 42);
  const auto paste = message(kMsgDKeyDown1_1, 0x76, KeyModifierControl, 0x2f);
  write(filter, move);
  write(filter, paste);
  stream.completeOutput(events, false);
  QCOMPARE(stream.packets().last(), move);
  for (int i = 0; i < 1030 && filter.hasPendingOutput(); ++i)
    stream.completeOutput(events);
  QVERIFY(!filter.hasPendingOutput());
  QVERIFY(held.expired());
  const auto packets = stream.packets();
  QCOMPARE(packets.size(), 1028);
  QCOMPARE(packets.first(), clipboard(ChunkType::DataStart, std::to_string(size)));
  const auto expected = clipboard(ChunkType::DataChunk, std::string(16 * 1024, 'x'));
  QCOMPARE(packets.count(expected), 1024);
  QCOMPARE(packets.at(2), move);
  QCOMPARE(packets.at(packets.size() - 2), clipboard(ChunkType::DataEnd, ""));
  QCOMPARE(packets.last(), paste);
}

void OutputSchedulingTests::clipboardCancellationReleasesPayload_data()
{
  QTest::addColumn<int>("reason");
  QTest::newRow("shutdown") << 0;
  QTest::newRow("disconnect") << 1;
  QTest::newRow("failed write") << 2;
  QTest::newRow("destroy") << 3;
}

void OutputSchedulingTests::clipboardCancellationReleasesPayload()
{
  QFETCH(int, reason);
  RecordingEventQueue events;
  BufferedStream stream;
  auto filter = std::make_unique<PacketStreamFilter>(&events, &stream, false);
  auto data = std::make_shared<const std::string>(128 * 1024, 'y');
  std::weak_ptr<const std::string> held = data;
  StreamChunker::sendClipboard(filter.get(), data, 0, 7);
  StreamChunker::sendClipboard(filter.get(), std::move(data), 1, 8);
  stream.completeOutput(events, false);
  QVERIFY(!held.expired());
  QVERIFY(!events.timers.empty());
  const auto before = stream.bytes;
  if (reason == 0)
    filter->shutdownOutput();
  else if (reason == 3)
    filter.reset();
  else
    events.dispatchEvent(
        Event(reason == 1 ? EventTypes::SocketDisconnected : EventTypes::StreamOutputError, stream.getEventTarget())
    );
  QVERIFY(held.expired());
  QVERIFY(events.timers.empty());
  stream.completeOutput(events);
  QCOMPARE(stream.bytes, before);
}

void OutputSchedulingTests::clipboardFlushDrainsEmptyAndPartialTransfers()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>(), 0, 7);
  StreamChunker::sendClipboard(&filter, std::make_shared<const std::string>("xyz"), 1, 8);
  stream.completeOutput(events, false);
  filter.flush();
  QVERIFY(!filter.hasPendingOutput());
  QVERIFY(events.timers.empty());
  const QList<QByteArray> expected{
      clipboard(ChunkType::DataStart, "0"),
      clipboard(ChunkType::DataChunk, ""),
      clipboard(ChunkType::DataEnd, ""),
      clipboard(ChunkType::DataStart, "3", 1, 8),
      clipboard(ChunkType::DataChunk, "xyz", 1, 8),
      clipboard(ChunkType::DataEnd, "", 1, 8)
  };
  QCOMPARE(stream.packets(), expected);
}

void OutputSchedulingTests::reportsCompletionOnlyWhenAllScheduledOutputIsDrained()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  int completions = 0;
  events.addHandler(EventTypes::StreamOutputFlushed, filter.getEventTarget(), [&](const auto &) { ++completions; });
  write(filter, clipboard(ChunkType::DataStart, "3"));
  write(filter, clipboard(ChunkType::DataChunk, "ABC"));
  write(filter, clipboard(ChunkType::DataEnd, ""));
  stream.completeOutput(events);
  QCOMPARE(completions, 0);
  stream.completeOutput(events);
  QCOMPARE(completions, 0);
  stream.completeOutput(events);
  QCOMPARE(completions, 1);
}

void OutputSchedulingTests::reportsWriteErrorAfterOutputShutdown()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  filter.shutdownOutput();
  write(filter, position(1, 2));
  QCOMPARE(events.posted.size(), size_t(1));
  QVERIFY(events.posted.front().getType() == EventTypes::StreamOutputError);
  QCOMPARE(events.posted.front().getTarget(), filter.getEventTarget());
  QCOMPARE(stream.writeAttempts, 0);
}

void OutputSchedulingTests::coalescesLargeBurstToOneFinalPosition()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  for (int i = 0; i < 10000; ++i)
    write(filter, position(i, i));
  QVERIFY(stream.bytes.isEmpty());
  stream.drainOutput(events);
  QCOMPARE(stream.packets(), (QList<QByteArray>{position(9999, 9999)}));
  const auto stats = filter.outputStats();
  QCOMPARE(stats.peakQueueDepth, 1u);
  QCOMPARE(stats.coalescedPositions, 9999u);
  QCOMPARE(stats.queuedMovesSent, 1u);
  QCOMPARE(stats.priorityPasses, 0u);
}

void OutputSchedulingTests::coalescesMotionDuringLargeClipboardBacklog()
{
  RecordingEventQueue events;
  BufferedStream stream;
  PacketStreamFilter filter(&events, &stream, false);
  stream.makeBusy();
  const auto data = clipboard(ChunkType::DataChunk, "abc");
  const auto end = clipboard(ChunkType::DataEnd, "");
  const auto paste = message(kMsgDKeyDown1_1, 0x76, 2, 0x2f);
  write(filter, end);
  write(filter, paste);
  constexpr int chunks = 2048;
  for (int i = 0; i < chunks; ++i)
    write(filter, data);
  const auto move = position(40, 50);
  for (int i = 0; i < 10000; ++i)
    write(filter, move);
  const auto last = position(45, 55);
  write(filter, last);
  for (int i = 0; i < 4; ++i)
    stream.completeOutput(events);
  write(filter, position(60, 70));
  filter.flush();
  const auto packets = stream.packets();
  QCOMPARE(packets.size(), chunks + 4);
  QCOMPARE(packets.first(5), (QList<QByteArray>{end, paste, last, data, position(60, 70)}));
  for (int i = 5; i < packets.size(); ++i)
    QCOMPARE(packets.at(i), data);
}

QTEST_MAIN(OutputSchedulingTests)

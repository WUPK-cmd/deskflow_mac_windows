/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "ServerProxyTests.h"

#include "base/Event.h"
#include "base/IEventQueue.h"
#include "client/Client.h"
#include "client/ServerProxy.h"
#include "client/ServerProxy1_8.h"
#include "deskflow/AppUtil.h"
#include "deskflow/Clipboard.h"
#include "deskflow/ClipboardChunk.h"
#include "deskflow/Computer.h"
#include "deskflow/OptionTypes.h"
#include "deskflow/PacketStreamFilter.h"
#include "deskflow/PlatformComputer.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/ProtocolUtil.h"
#include "deskflow/StreamChunker.h"
#include "io/IStream.h"
#include "net/IDataSocket.h"
#include "net/ISocketFactory.h"

#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

class TestAppUtil : public AppUtil
{
public:
  int run() override
  {
    return 0;
  }

  std::vector<std::string> getKeyboardLayoutList() override
  {
    return {"en"};
  }

  std::string getCurrentLanguageCode() override
  {
    return "en";
  }
};

class FakeStream : public deskflow::IStream
{
public:
  void push(const std::string &bytes)
  {
    m_chunks.push_back(bytes);
  }

  void close() override
  {
    m_chunks.clear();
    m_inputShutdown = true;
  }

  uint32_t read(void *buffer, uint32_t size) override
  {
    if (m_inputShutdown || m_chunks.empty() || size == 0) {
      return 0;
    }

    auto &front = m_chunks.front();
    const size_t bytesToRead = std::min(static_cast<size_t>(size), front.size());
    if (buffer != nullptr) {
      std::memcpy(buffer, front.data(), bytesToRead);
    }

    front.erase(0, bytesToRead);
    if (front.empty()) {
      m_chunks.pop_front();
    }
    return static_cast<uint32_t>(bytesToRead);
  }

  void write(const void *bytes, uint32_t size) override
  {
    m_written.append(static_cast<const char *>(bytes), size);
  }

  std::string takeWritten()
  {
    return std::exchange(m_written, {});
  }

  void flush() override
  {
  }

  void shutdownInput() override
  {
    close();
  }

  void shutdownOutput() override
  {
  }

  void *getEventTarget() const override
  {
    return const_cast<FakeStream *>(this);
  }

  bool isReady() const override
  {
    return !m_inputShutdown && !m_chunks.empty();
  }

  uint32_t getSize() const override
  {
    size_t total = 0;
    for (const auto &chunk : m_chunks) {
      total += chunk.size();
    }
    return static_cast<uint32_t>(std::min<size_t>(total, UINT32_MAX));
  }

private:
  std::deque<std::string> m_chunks;
  std::string m_written;
  bool m_inputShutdown = false;
};

class InMemoryDataSocket : public IDataSocket
{
public:
  explicit InMemoryDataSocket(IEventQueue *events) : IDataSocket(events)
  {
  }
  void bind(const NetworkAddress &) override
  {
  }
  void connect(const NetworkAddress &) override
  {
  }
  bool isFatal() const override
  {
    return false;
  }
  void close() override
  {
    m_stream.close();
  }
  uint32_t read(void *buffer, uint32_t n) override
  {
    return m_stream.read(buffer, n);
  }
  void write(const void *buffer, uint32_t n) override
  {
    m_stream.write(buffer, n);
  }
  void flush() override
  {
  }
  void shutdownInput() override
  {
    m_stream.shutdownInput();
  }
  void shutdownOutput() override
  {
    m_stream.shutdownOutput();
  }
  void *getEventTarget() const override
  {
    return const_cast<InMemoryDataSocket *>(this);
  }
  bool isReady() const override
  {
    return m_stream.isReady();
  }
  uint32_t getSize() const override
  {
    return m_stream.getSize();
  }
  void pushPacket(const std::string &payload)
  {
    char header[4];
    qToBigEndian<quint32>(static_cast<quint32>(payload.size()), header);
    m_stream.push(std::string(header, sizeof(header)) + payload);
  }
  std::string takeWritten()
  {
    return m_stream.takeWritten();
  }

private:
  FakeStream m_stream;
};

class SingleSocketFactory : public ISocketFactory
{
public:
  explicit SingleSocketFactory(InMemoryDataSocket *socket) : m_socket(socket)
  {
  }
  IDataSocket *create(IArchNetwork::AddressFamily, SecurityLevel) const override
  {
    return m_socket;
  }
  IListenSocket *createListen(IArchNetwork::AddressFamily, SecurityLevel) const override
  {
    return nullptr;
  }

private:
  InMemoryDataSocket *m_socket = nullptr;
};

class RecordingEventQueue : public IEventQueue
{
public:
  ~RecordingEventQueue() override
  {
    for (const auto &event : m_addedEvents) {
      Event::deleteData(event);
    }
  }

  int loop() override
  {
    return 0;
  }

  void adoptBuffer(IEventQueueBuffer *) override
  {
  }

  bool getEvent(Event &, double = -1.0) override
  {
    return false;
  }

  bool dispatchEvent(const Event &event) override
  {
    auto handler = m_handlers.find(HandlerKey{event.getType(), event.getTarget()});
    if (handler == m_handlers.end()) {
      handler = m_handlers.find(HandlerKey{EventTypes::Unknown, event.getTarget()});
    }
    if (handler == m_handlers.end()) {
      return false;
    }

    const auto callback = handler->second;
    callback(event);
    return true;
  }

  void addEvent(Event &&event) override
  {
    m_addedEvents.emplace_back(std::move(event));
  }

  EventQueueTimer *newTimer(double, void *) override
  {
    return timer();
  }

  EventQueueTimer *newOneShotTimer(double, void *) override
  {
    return timer();
  }

  void deleteTimer(EventQueueTimer *) override
  {
  }

  void addHandler(EventTypes type, void *target, const EventHandler &handler) override
  {
    m_handlers[HandlerKey{type, target}] = handler;
  }

  void removeHandler(EventTypes type, void *target) override
  {
    m_handlers.erase(HandlerKey{type, target});
  }

  void removeHandlers(void *target) override
  {
    for (auto it = m_handlers.begin(); it != m_handlers.end();) {
      if (it->first.target == target) {
        it = m_handlers.erase(it);
      } else {
        ++it;
      }
    }
  }

  void waitForReady() const override
  {
  }

  void *getSystemTarget() override
  {
    return this;
  }

  EventQueueTimer *timer()
  {
    return reinterpret_cast<EventQueueTimer *>(&m_timerStorage);
  }

  const std::vector<Event> &addedEvents() const
  {
    return m_addedEvents;
  }

private:
  struct HandlerKey
  {
    EventTypes type;
    void *target;

    bool operator<(const HandlerKey &other) const
    {
      if (type != other.type) {
        return static_cast<uint32_t>(type) < static_cast<uint32_t>(other.type);
      }
      return std::less<void *>{}(target, other.target);
    }
  };

  int m_timerStorage = 0;
  std::map<HandlerKey, EventHandler> m_handlers;
  std::vector<Event> m_addedEvents;
};

class TestServerProxy : public ServerProxy
{
public:
  using ServerProxy::ServerProxy;

  bool parseHandshakeMessageReturnsDisconnect(const uint8_t *code)
  {
    return parseHandshakeMessage(code) == ConnectionResult::Disconnect;
  }
};

// The receiver is real; only the OS and connection factory are inert. No native
// input, clipboard access, connection, or application event loop is started.
class InertPlatformComputer : public PlatformComputer
{
public:
  explicit InertPlatformComputer(IEventQueue *events) : PlatformComputer(events)
  {
  }
  void *getEventTarget() const override
  {
    return const_cast<InertPlatformComputer *>(this);
  }
  bool getClipboard(ClipboardID, IClipboard *) const override
  {
    return false;
  }
  void getShape(int32_t &x, int32_t &y, int32_t &w, int32_t &h) const override
  {
    x = y = 0;
    w = 1920;
    h = 1080;
  }
  void getCursorPos(int32_t &x, int32_t &y) const override
  {
    x = y = 50;
  }
  void reconfigure(uint32_t) override
  {
  }
  uint32_t activeSides() override
  {
    return 0;
  }
  void warpCursor(int32_t, int32_t) override
  {
  }
  uint32_t registerHotKey(KeyID, KeyModifierMask) override
  {
    return 0;
  }
  void unregisterHotKey(uint32_t) override
  {
  }
  void fakeInputBegin() override
  {
  }
  void fakeInputEnd() override
  {
  }
  int32_t getJumpZoneSize() const override
  {
    return 0;
  }
  bool isAnyMouseButtonDown(uint32_t &) const override
  {
    return false;
  }
  void getCursorCenter(int32_t &, int32_t &) const override
  {
  }
  void fakeMouseButton(ButtonID, bool) override
  {
  }
  void fakeMouseMove(int32_t, int32_t) override
  {
  }
  void fakeMouseRelativeMove(int32_t, int32_t) const override
  {
  }
  void fakeMouseWheel(ScrollDelta) const override
  {
  }
  void enable() override
  {
  }
  void disable() override
  {
  }
  void enter() override
  {
  }
  bool canLeave() override
  {
    return true;
  }
  void leave() override
  {
  }
  bool setClipboard(ClipboardID, const IClipboard *) override
  {
    return false;
  }
  void checkClipboards() override
  {
  }
  void openScreensaver(bool) override
  {
  }
  void closeScreensaver() override
  {
  }
  void screensaver(bool) override
  {
  }
  void resetOptions() override
  {
  }
  void setOptions(const OptionsList &) override
  {
  }
  void setSequenceNumber(uint32_t) override
  {
  }
  bool isPrimary() const override
  {
    return false;
  }
  std::string getSecureInputApp() const override
  {
    return {};
  }
  void setHalfDuplexMask(KeyModifierMask) override
  {
  }

protected:
  void updateButtons() override
  {
  }
  IKeyState *getKeyState() const override
  {
    return nullptr;
  }
  void handleSystemEvent(const Event &) override
  {
  }
};

class InertSocketFactory : public ISocketFactory
{
public:
  IDataSocket *create(IArchNetwork::AddressFamily, SecurityLevel) const override
  {
    return nullptr;
  }
  IListenSocket *createListen(IArchNetwork::AddressFamily, SecurityLevel) const override
  {
    return nullptr;
  }
};

class RecordingClient : public Client
{
public:
  RecordingClient(IEventQueue *events, deskflow::Computer *computer)
      : Client(events, "input-test", NetworkAddress("unused", 24800), new InertSocketFactory, computer)
  {
  }
  void handshakeComplete() override
  {
  }
  void setOptions(const OptionsList &) override
  {
  }
  void enter(int32_t, int32_t, uint32_t, KeyModifierMask, bool) override
  {
    calls.push_back("enter");
  }
  bool leave() override
  {
    calls.push_back("leave");
    return true;
  }
  void mouseDown(ButtonID id) override
  {
    calls.push_back(QString("down:%1").arg(id));
  }
  void mouseUp(ButtonID id) override
  {
    calls.push_back(QString("up:%1").arg(id));
  }
  void mouseMove(int32_t x, int32_t y) override
  {
    calls.push_back(QString("move:%1,%2").arg(x).arg(y));
  }
  std::string clipboardBytes;
  std::vector<std::string> pasted;
  void setClipboard(ClipboardID id, const IClipboard *clipboard) override
  {
    if (id == kClipboardClipboard)
      clipboardBytes = IClipboard::marshall(clipboard);
    calls.push_back("clipboard");
  }
  void mouseRelativeMove(int32_t x, int32_t y) override
  {
    calls.push_back(QString("relative:%1,%2").arg(x).arg(y));
  }
  struct KeyEvent
  {
    enum Action
    {
      Down,
      Repeat,
      Up
    };
    Action action;
    KeyID key;
    KeyModifierMask mask;
    KeyButton button;
    int32_t count;
    std::string language;
    bool operator==(const KeyEvent &) const = default;
  };
  std::vector<KeyEvent> keys;
  void keyDown(KeyID key, KeyModifierMask mask, KeyButton button, const std::string &language) override
  {
    keys.push_back({KeyEvent::Down, key, mask, button, 1, language});
    if (key == 'v' && mask == KeyModifierSuper) {
      pasted.push_back(clipboardBytes);
      calls.push_back("paste");
    }
  }
  void keyRepeat(KeyID key, KeyModifierMask mask, int32_t count, KeyButton button, const std::string &language) override
  {
    keys.push_back({KeyEvent::Repeat, key, mask, button, count, language});
  }
  void keyUp(KeyID key, KeyModifierMask mask, KeyButton button) override
  {
    keys.push_back({KeyEvent::Up, key, mask, button, 1, {}});
    calls.push_back("keyUp");
  }
  void mouseWheel(int32_t x, int32_t y) override
  {
    calls.push_back(QString("wheel:%1,%2").arg(x).arg(y));
  }
  QStringList calls;
};

template <typename Proxy> class ProtocolReceiver
{
public:
  ProtocolReceiver()
      : computer(new InertPlatformComputer(&events), &events),
        client(&events, &computer),
        proxy(&client, &stream, &events)
  {
    // The normal options message completes the real protocol handshake.
    OptionsList options;
    send(kMsgDSetOptions, &options);
    pump();
  }

  template <typename... Args> void send(const char *format, Args... args)
  {
    ProtocolUtil::writef(&stream, format, args...);
    stream.push(stream.takeWritten());
  }
  void pump()
  {
    events.dispatchEvent(Event(EventTypes::StreamInputReady, stream.getEventTarget()));
  }

  RecordingEventQueue events;
  FakeStream stream;
  deskflow::Computer computer;
  RecordingClient client;
  Proxy proxy;
};

using InputReceiver = ProtocolReceiver<ServerProxy>;

Client *undereferenceableClient()
{
  // These paths must queue cleanup without calling through to Client.
  return reinterpret_cast<Client *>(0x1);
}

TestAppUtil &testAppUtil()
{
  static TestAppUtil util;
  return util;
}

const Client::DisconnectRequest *disconnectRequest(const RecordingEventQueue &events)
{
  if (events.addedEvents().size() != 1) {
    return nullptr;
  }
  return static_cast<const Client::DisconnectRequest *>(events.addedEvents().front().getDataObject());
}

} // namespace

void ServerProxyTests::initTestCase()
{
#ifdef Q_OS_WIN
  m_arch.init();
#endif
  QStandardPaths::setTestModeEnabled(true);
  static QTemporaryDir settings;
  QVERIFY(settings.isValid());
  Settings::setSettingsFile(settings.filePath("settings.ini"));
  Settings::setStateFile(settings.filePath("state.ini"));
  (void)testAppUtil();
  m_log.setFilter(LogLevel::Level::Debug);
}

void ServerProxyTests::handleKeepAliveAlarm_timeout_queuesDisconnectRequest()
{
  RecordingEventQueue events;
  FakeStream stream;
  ServerProxy proxy(undereferenceableClient(), &stream, &events);

  QVERIFY(events.dispatchEvent(Event(EventTypes::Timer, events.timer())));

  QCOMPARE(events.addedEvents().size(), static_cast<size_t>(1));
  const auto &event = events.addedEvents().front();
  QVERIFY(event.getType() == EventTypes::ClientDisconnectRequested);
  QCOMPARE(event.getTarget(), stream.getEventTarget());

  const auto *request = disconnectRequest(events);
  QVERIFY(request != nullptr);
  QVERIFY(request->kind() == Client::DisconnectRequest::Kind::Disconnect);
  QCOMPARE(QString::fromUtf8(request->message()), QStringLiteral("server is not responding"));
}

void ServerProxyTests::handleData_incompleteMessage_queuesDisconnectRequest()
{
  RecordingEventQueue events;
  FakeStream stream;
  stream.push("DF");
  ServerProxy proxy(undereferenceableClient(), &stream, &events);

  QVERIFY(events.dispatchEvent(Event(EventTypes::StreamInputReady, stream.getEventTarget())));

  QCOMPARE(events.addedEvents().size(), static_cast<size_t>(1));
  const auto &event = events.addedEvents().front();
  QVERIFY(event.getType() == EventTypes::ClientDisconnectRequested);
  QCOMPARE(event.getTarget(), stream.getEventTarget());

  const auto *request = disconnectRequest(events);
  QVERIFY(request != nullptr);
  QVERIFY(request->kind() == Client::DisconnectRequest::Kind::Disconnect);
  QCOMPARE(QString::fromUtf8(request->message()), QStringLiteral("incomplete message from server"));
}

void ServerProxyTests::parseHandshakeMessage_protocolError_queuesRefusalRequest()
{
  RecordingEventQueue events;
  FakeStream stream;
  TestServerProxy proxy(undereferenceableClient(), &stream, &events);

  QVERIFY(proxy.parseHandshakeMessageReturnsDisconnect(reinterpret_cast<const uint8_t *>(kMsgEBad)));
  QCOMPARE(events.addedEvents().size(), static_cast<size_t>(1));
  const auto *request = disconnectRequest(events);
  QVERIFY(request != nullptr);
  QVERIFY(request->kind() == Client::DisconnectRequest::Kind::Refuse);
  QVERIFY(request->refusalReason() == deskflow::core::ConnectionRefusal::ProtocolError);
  QCOMPARE(QString::fromUtf8(request->message()), QStringLiteral("server reported a protocol error"));
}

void ServerProxyTests::clipboardReturn_preservesEntrySequenceAndBytes()
{
  ProtocolReceiver<ServerProxy1_8> receiver;
  receiver.send(kMsgCEnter, 4, 5, 0x12345678, 0);
  receiver.pump();
  receiver.stream.takeWritten();
  const auto payload = std::make_shared<const std::string>("A\0B", 3);
  receiver.proxy.onGrabClipboard(1);
  receiver.proxy.onClipboardChanged(1, payload);
  FakeStream expected;
  const std::string size = "3";
  const std::string empty;
  ProtocolUtil::writef(&expected, kMsgCClipboard, 1, 0x12345678);
  ProtocolUtil::writef(&expected, kMsgDClipboard, 1, 0x12345678, ChunkType::DataStart, &size);
  ProtocolUtil::writef(&expected, kMsgDClipboard, 1, 0x12345678, ChunkType::DataChunk, payload.get());
  ProtocolUtil::writef(&expected, kMsgDClipboard, 1, 0x12345678, ChunkType::DataEnd, &empty);
  QCOMPARE(receiver.stream.takeWritten(), expected.takeWritten());
}

void ServerProxyTests::sendClipboard_exactLimitIsAcceptedAndOverLimitIsRejected()
{
  class ClipboardPlatformComputer : public InertPlatformComputer
  {
  public:
    using InertPlatformComputer::InertPlatformComputer;
    std::string text;
    IClipboard::Time timestamp = 1;
    bool getClipboard(ClipboardID, IClipboard *dst) const override
    {
      if (!dst || !dst->open(timestamp))
        return false;
      dst->empty();
      dst->add(IClipboard::Format::Text, text);
      dst->close();
      return true;
    }
  };

  Settings::setValue(Settings::Security::TlsEnabled, false);
  Settings::setValue(Settings::Core::Interface, QString());

  class TestClient : public Client
  {
  public:
    using Client::Client;
    void handshakeComplete() override
    {
    }
  };

  RecordingEventQueue events;
  auto *platform = new ClipboardPlatformComputer(&events);
  deskflow::Computer computer(platform, &events);
  auto *rawSocket = new InMemoryDataSocket(&events);
  TestClient client(
      &events, "mac-client", NetworkAddress("127.0.0.1", 24800), new SingleSocketFactory(rawSocket), &computer
  );
  client.connect();

  QVERIFY(events.dispatchEvent(Event(EventTypes::DataSocketConnected, rawSocket->getEventTarget())));

  FakeStream builder;
  std::string hello = std::string("Barrier") + kMsgHelloArgs;
  ProtocolUtil::writef(&builder, hello.c_str(), kProtocolMajorVersion, 6);
  rawSocket->pushPacket(builder.takeWritten());
  QVERIFY(events.dispatchEvent(Event(EventTypes::StreamInputReady, rawSocket->getEventTarget())));

  OptionsList options{kOptionClipboardSharing, 1, kOptionClipboardSharingSize, 1};
  ProtocolUtil::writef(&builder, kMsgDSetOptions, &options);
  rawSocket->pushPacket(builder.takeWritten());
  QVERIFY(events.dispatchEvent(Event(EventTypes::StreamInputReady, rawSocket->getEventTarget())));
  QCOMPARE(client.getMaximumClipboardReceiveSizeBytes(), size_t(1024));
  rawSocket->takeWritten();

  Clipboard probe;
  QVERIFY(probe.open(1));
  QVERIFY(probe.empty());
  probe.add(IClipboard::Format::Text, "");
  probe.close();
  const size_t overhead = probe.marshall().size();
  QVERIFY(overhead < 1024);

  // Exact 1024-byte marshalled clipboard must be accepted and streamed.
  platform->text = std::string(1024 - overhead, 'A');
  platform->timestamp = 10;
  IComputer::ClipboardInfo grabInfo{kClipboardClipboard, 1};
  QVERIFY(events.dispatchEvent(
      Event(EventTypes::ClipboardGrabbed, computer.getEventTarget(), &grabInfo, Event::EventFlags::DontFreeData)
  ));
  events.dispatchEvent(Event(EventTypes::Timer, events.timer()));
  const auto exactSent = QByteArray::fromStdString(rawSocket->takeWritten());
  QVERIFY(exactSent.contains("CCLP"));
  QVERIFY(exactSent.contains("DCLP"));

  // 1025-byte marshalled clipboard exceeds the 1 KB limit and must not send DCLP.
  platform->text = std::string(1025 - overhead, 'B');
  platform->timestamp = 20;
  QVERIFY(events.dispatchEvent(
      Event(EventTypes::ClipboardGrabbed, computer.getEventTarget(), &grabInfo, Event::EventFlags::DontFreeData)
  ));
  events.dispatchEvent(Event(EventTypes::Timer, events.timer()));
  const auto overSent = QByteArray::fromStdString(rawSocket->takeWritten());
  QVERIFY(overSent.contains("CCLP"));
  QVERIFY(!overSent.contains("DCLP"));
}

void ServerProxyTests::typingBurst_preservesKeysRepeatsAndReleases()
{
  using Key = RecordingClient::KeyEvent;
  ProtocolReceiver<ServerProxy1_8> receiver;
  const std::string language = "en";
  std::vector<Key> expected;
  for (int i = 0; i < 256; ++i) {
    const KeyID key = i % 2 ? 'a' : 's';
    const KeyButton button = i % 2 ? 0x1e : 0x1f;
    receiver.send(kMsgDKeyDown, key, 0, button, &language);
    expected.push_back({Key::Down, key, 0, button, 1, language});
    receiver.send(kMsgDMouseMove, i, i);
    if (i % 16 == 0) {
      receiver.send(kMsgDKeyRepeat, key, 0, 3, button, &language);
      expected.push_back({Key::Repeat, key, 0, button, 3, language});
    }
    receiver.send(kMsgDKeyUp, key, 0, button);
    expected.push_back({Key::Up, key, 0, button, 1, {}});
  }
  receiver.pump();
  QCOMPARE(receiver.client.keys.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i)
    QVERIFY2(receiver.client.keys[i] == expected[i], qPrintable(QString("key event %1").arg(i)));
}

void ServerProxyTests::controlMapping_preservesSideAndReleases()
{
  using Key = RecordingClient::KeyEvent;
  ProtocolReceiver<ServerProxy1_8> receiver;
  OptionsList options{kOptionModifierMapForControl, kKeyModifierIDSuper};
  receiver.send(kMsgDSetOptions, &options);
  const std::string language = "en";
  receiver.send(kMsgDKeyDown, kKeyControl_R, KeyModifierControl, 0x11d, &language);
  receiver.send(kMsgDKeyDown, 'c', KeyModifierControl, 0x2e, &language);
  receiver.send(kMsgDKeyUp, 'c', KeyModifierControl, 0x2e);
  receiver.send(kMsgDKeyUp, kKeyControl_R, 0, 0x11d);
  receiver.send(kMsgDKeyDown, 'a', 0, 0x1e, &language);
  receiver.send(kMsgDKeyUp, 'a', 0, 0x1e);
  receiver.pump();
  const std::vector<Key> expected{
      {Key::Down, kKeySuper_R, KeyModifierSuper, 0x11d, 1, language},
      {Key::Down, 'c', KeyModifierSuper, 0x2e, 1, language},
      {Key::Up, 'c', KeyModifierSuper, 0x2e, 1, {}},
      {Key::Up, kKeySuper_R, 0, 0x11d, 1, {}},
      {Key::Down, 'a', 0, 0x1e, 1, language},
      {Key::Up, 'a', 0, 0x1e, 1, {}}
  };
  QVERIFY(receiver.client.keys == expected);
}

void ServerProxyTests::pasteThenLeave_usesCurrentClipboardBeforeMappedKey()
{
  ProtocolReceiver<ServerProxy1_8> receiver;
  OptionsList options{kOptionModifierMapForControl, kKeyModifierIDSuper};
  receiver.send(kMsgDSetOptions, &options);
  receiver.pump();

  RecordingEventQueue events;
  FakeStream wire;
  PacketStreamFilter sender(&events, &wire, false);
  const std::string language = "zh";
  std::vector<std::string> expected;
  for (int generation = 1; generation <= 2; ++generation) {
    ProtocolUtil::writef(&sender, kMsgCEnter, 10, 20, generation, 0);
    Clipboard image;
    QVERIFY(image.open(0));
    QVERIFY(image.empty());
    image.add(IClipboard::Format::Text, "图片 " + std::to_string(generation));
    image.add(IClipboard::Format::Bitmap, std::string(256 * 1024 + 3, generation == 1 ? '\0' : 'B'));
    image.close();
    expected.push_back(image.marshall());
    StreamChunker::sendClipboard(&sender, std::make_shared<const std::string>(expected.back()), kClipboardClipboard, 0);
    ProtocolUtil::writef(&sender, kMsgDKeyDown, kKeyControl_L, KeyModifierControl, 0x1d, &language);
    ProtocolUtil::writef(&sender, kMsgDKeyDown, 'v', KeyModifierControl, 0x2f, &language);
    ProtocolUtil::writef(&sender, kMsgDKeyUp, 'v', KeyModifierControl, 0x2f);
    ProtocolUtil::writef(&sender, kMsgDKeyUp, kKeyControl_L, 0, 0x1d);
    ProtocolUtil::writef(&sender, kMsgCLeave);
  }
  for (int i = 0; i < 64 && sender.hasPendingOutput(); ++i)
    QVERIFY(events.dispatchEvent(Event(EventTypes::Timer, events.timer())));
  QVERIFY(!sender.hasPendingOutput());

  // Feed the sender's length-prefixed messages through the v1.8 client parser.
  // Record the contents at Command+V, before leave or a later image can replace them.
  const auto bytes = wire.takeWritten();
  for (size_t offset = 0; offset < bytes.size();) {
    QVERIFY(bytes.size() - offset >= sizeof(quint32));
    const auto size = qFromBigEndian<quint32>(bytes.data() + offset);
    offset += sizeof(quint32);
    QVERIFY(size > 0 && size <= bytes.size() - offset);
    receiver.stream.push(bytes.substr(offset, size));
    offset += size;
  }
  receiver.pump();
  QVERIFY(receiver.client.pasted == expected);
  const QStringList onePass{"enter", "clipboard", "paste", "keyUp", "keyUp", "leave"};
  QCOMPARE(receiver.client.calls, onePass + onePass);
}

void ServerProxyTests::mouseMove_idleBatch_coalescesToLatest()
{
  InputReceiver receiver;
  receiver.send(kMsgDMouseMove, 10, 20);
  receiver.send(kMsgDMouseMove, 30, 40);
  receiver.send(kMsgDMouseMove, 50, 60);
  receiver.pump();
  QCOMPARE(receiver.client.calls, QStringList({"move:50,60"}));
}

void ServerProxyTests::mouseMove_afterDisplayChange_resumesOnAckWithoutKeypress()
{
  InputReceiver receiver;
  receiver.proxy.onInfoChanged();
  QVERIFY(receiver.stream.takeWritten().starts_with("DINF"));
  receiver.send(kMsgDMouseMove, 10, 20);
  receiver.send(kMsgCInfoAck);
  receiver.send(kMsgDMouseMove, 30, 40);
  receiver.pump();
  QCOMPARE(receiver.client.calls, QStringList({"move:30,40"}));
}

void ServerProxyTests::mouseMove_dragBatch_preservesEveryPosition()
{
  InputReceiver receiver;
  receiver.send(kMsgDMouseDown, kButtonLeft);
  receiver.send(kMsgDMouseMove, 10, 20);
  receiver.send(kMsgDMouseMove, 30, 40);
  receiver.send(kMsgDMouseMove, 50, 60);
  receiver.send(kMsgDMouseUp, kButtonLeft);
  receiver.pump();
  QCOMPARE(receiver.client.calls, QStringList({"down:1", "move:10,20", "move:30,40", "move:50,60", "up:1"}));
}

void ServerProxyTests::mouseMove_multipleButtons_staysReliableUntilLastRelease()
{
  InputReceiver receiver;
  receiver.send(kMsgDMouseDown, kButtonLeft);
  receiver.send(kMsgDMouseDown, kButtonRight);
  receiver.send(kMsgDMouseUp, kButtonLeft);
  receiver.send(kMsgDMouseMove, 10, 20);
  receiver.send(kMsgDMouseMove, 30, 40);
  receiver.send(kMsgDMouseUp, kButtonRight);
  receiver.send(kMsgDMouseMove, 50, 60);
  receiver.send(kMsgDMouseMove, 70, 80);
  receiver.pump();
  QCOMPARE(
      receiver.client.calls, QStringList({"down:1", "down:3", "up:1", "move:10,20", "move:30,40", "up:3", "move:70,80"})
  );
}

void ServerProxyTests::mouseMove_inputBarriers_preserveOrder()
{
  InputReceiver receiver;
  receiver.send(kMsgDMouseMove, 10, 20);
  receiver.send(kMsgDMouseMove, 30, 40);
  receiver.send(kMsgDKeyUp, 65, 0, 1);
  receiver.send(kMsgDMouseMove, 50, 60);
  receiver.send(kMsgDMouseWheel, 0, 120);
  receiver.send(kMsgDMouseDown, kButtonLeft);
  receiver.send(kMsgDMouseMove, 70, 80);
  receiver.send(kMsgDMouseMove, 90, 100);
  receiver.send(kMsgDMouseUp, kButtonLeft);
  receiver.pump();
  QCOMPARE(
      receiver.client.calls,
      QStringList({"move:30,40", "keyUp", "move:50,60", "wheel:0,120", "down:1", "move:70,80", "move:90,100", "up:1"})
  );
}

void ServerProxyTests::mouseMove_leaveAndEnter_clearHeldButtons()
{
  InputReceiver receiver;
  receiver.send(kMsgDMouseDown, kButtonLeft);
  receiver.send(kMsgCLeave);
  receiver.send(kMsgCEnter, 0, 0, 1, 0);
  receiver.send(kMsgDMouseMove, 10, 20);
  receiver.send(kMsgDMouseMove, 30, 40);
  receiver.pump();
  QCOMPARE(receiver.client.calls, QStringList({"down:1", "leave", "enter", "move:30,40"}));
}

void ServerProxyTests::mouseMove_reentryWhileClipboardInFlight_showsMotionBeforeClipboardWrite()
{
  InputReceiver receiver;
  const std::string size("4");
  const std::string emptyClipboard(4, '\0');
  const std::string end;
  receiver.send(kMsgDClipboard, 0, 0, ChunkType::DataStart, &size);
  receiver.send(kMsgDClipboard, 0, 0, ChunkType::DataChunk, &emptyClipboard);
  receiver.send(kMsgCLeave);
  receiver.send(kMsgCEnter, 0, 50, 2, 0);
  receiver.send(kMsgDMouseMove, 4, 50);
  receiver.send(kMsgDMouseMove, 8, 51);
  receiver.send(kMsgDClipboard, 0, 0, ChunkType::DataEnd, &end);
  receiver.pump();
  QCOMPARE(receiver.client.calls, QStringList({"leave", "enter", "move:8,51", "clipboard"}));
}

void ServerProxyTests::mouseRelativeMove_batch_accumulatesDeltas()
{
  InputReceiver receiver;
  receiver.send(kMsgDMouseRelMove, 10, 20);
  receiver.send(kMsgDMouseRelMove, 30, 40);
  receiver.send(kMsgDMouseRelMove, 50, 60);
  receiver.pump();
  QCOMPARE(receiver.client.calls, QStringList({"relative:90,120"}));
}

void ServerProxyTests::mouseMove_relativeThenAbsolute_flushesRelativeFirst()
{
  InputReceiver receiver;
  receiver.send(kMsgDMouseRelMove, 10, 20);
  receiver.send(kMsgDMouseRelMove, 30, 40);
  receiver.send(kMsgDMouseMove, 50, 60);
  receiver.send(kMsgDMouseMove, 70, 80);
  receiver.pump();
  QCOMPARE(receiver.client.calls, QStringList({"relative:40,60", "move:70,80"}));
}

void ServerProxyTests::mouseMove_absoluteThenRelative_flushesAbsoluteFirst()
{
  InputReceiver receiver;
  receiver.send(kMsgDMouseMove, 10, 20);
  receiver.send(kMsgDMouseMove, 30, 40);
  receiver.send(kMsgDMouseRelMove, 50, 60);
  receiver.pump();
  QCOMPARE(receiver.client.calls, QStringList({"move:30,40", "relative:50,60"}));
}

QTEST_MAIN(ServerProxyTests)

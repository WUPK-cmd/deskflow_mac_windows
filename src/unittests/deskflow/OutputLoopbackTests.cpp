// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#include "OutputLoopbackTests.h"

#include "MockEventQueue.h"
#include "common/Settings.h"
#include "deskflow/KeyTypes.h"
#include "deskflow/Microphone.h"
#include "deskflow/PacketStreamFilter.h"
#include "deskflow/ProtocolTypes.h"
#include "deskflow/ProtocolUtil.h"
#include "deskflow/StreamChunker.h"
#include "net/FingerprintDatabase.h"
#include "net/NetworkAddress.h"
#include "net/SecureListenSocket.h"
#include "net/SecureSocket.h"
#include "net/SecureUtils.h"
#include "net/SocketMultiplexer.h"
#include "net/TCPSocket.h"

#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QNetworkProxy>
#include <QSslCertificate>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QtEndian>

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace {

// SocketMultiplexer posts from its own thread. Run handlers only on the test thread,
// exactly as the application's event loop does, and release each event's payload once.
class LoopbackEventQueue : public MockEventQueue
{
public:
  struct Timer
  {
    std::chrono::steady_clock::time_point deadline;
    void *target;
    bool posted = false;
  };
  EventQueueTimer *newOneShotTimer(double duration, void *target) override
  {
    auto timer = std::make_unique<Timer>();
    timer->deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(qRound64(duration * 1000));
    auto *key = reinterpret_cast<EventQueueTimer *>(timer.get());
    timer->target = target ? target : key;
    m_timers.emplace(key, std::move(timer));
    return key;
  }
  void deleteTimer(EventQueueTimer *timer) override
  {
    m_timers.erase(timer);
  }

  ~LoopbackEventQueue() override
  {
    for (const auto &event : m_pending)
      Event::deleteData(event);
  }

  void addEvent(Event &&event) override
  {
    const std::lock_guard lock(m_mutex);
    m_pending.push_back(std::move(event));
  }

  void addHandler(EventTypes type, void *target, const EventHandler &handler) override
  {
    m_handlers[{type, target}] = handler;
  }

  void removeHandler(EventTypes type, void *target) override
  {
    m_handlers.erase({type, target});
  }

  void removeHandlers(void *target) override
  {
    for (auto it = m_handlers.begin(); it != m_handlers.end();) {
      if (it->first.second == target)
        it = m_handlers.erase(it);
      else
        ++it;
    }
  }

  bool dispatchEvent(const Event &event) override
  {
    auto handler = m_handlers.find({event.getType(), event.getTarget()});
    if (handler == m_handlers.end())
      handler = m_handlers.find({EventTypes::Unknown, event.getTarget()});
    if (handler == m_handlers.end())
      return false;
    const auto callback = handler->second;
    callback(event);
    return true;
  }

  void drain()
  {
    const auto now = std::chrono::steady_clock::now();
    for (const auto &[key, timer] : m_timers) {
      if (!timer->posted && now >= timer->deadline) {
        timer->posted = true;
        addEvent(Event(EventTypes::Timer, timer->target));
      }
    }
    // A bounded turn lets the Qt peer make progress even under a stream of flush events.
    for (int i = 0; i < 256; ++i) {
      Event event;
      {
        const std::lock_guard lock(m_mutex);
        if (m_pending.empty())
          return;
        event = std::move(m_pending.front());
        m_pending.pop_front();
      }
      dispatchEvent(event);
      Event::deleteData(event);
    }
  }

private:
  struct HandlerLess
  {
    bool operator()(const std::pair<EventTypes, void *> &a, const std::pair<EventTypes, void *> &b) const
    {
      if (a.first != b.first)
        return a.first < b.first;
      return std::less<void *>{}(a.second, b.second);
    }
  };

  std::mutex m_mutex;
  std::deque<Event> m_pending;
  std::map<std::pair<EventTypes, void *>, EventHandler, HandlerLess> m_handlers;
  std::map<EventQueueTimer *, std::unique_ptr<Timer>> m_timers;
};

class ProbeServer : public QTcpServer
{
public:
  bool tls = false;
  QSslCertificate certificate;
  QSslKey key;
  QSslSocket *tlsPeer = nullptr;

protected:
  void incomingConnection(qintptr descriptor) override
  {
    if (!tls) {
      QTcpServer::incomingConnection(descriptor);
      return;
    }
    tlsPeer = new QSslSocket(this);
    tlsPeer->setLocalCertificate(certificate);
    tlsPeer->setPrivateKey(key);
    tlsPeer->setPeerVerifyMode(QSslSocket::VerifyNone);
    tlsPeer->setSocketDescriptor(descriptor);
    tlsPeer->startServerEncryption();
  }
};

bool waitFor(LoopbackEventQueue &events, const std::function<bool()> &condition)
{
  // Wake immediately on peer activity. The test sender uses a separate
  // event queue, so poll it even when Qt has no incoming data.
  QTimer poll;
  poll.setTimerType(Qt::PreciseTimer);
  poll.start(1);
  QElapsedTimer timer;
  timer.start();
  while (timer.elapsed() < 10000) {
    events.drain();
    QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents);
    if (condition())
      return true;
  }
  return false;
}

} // namespace

void OutputLoopbackTests::initTestCase()
{
#ifdef Q_OS_WIN
  m_arch.init();
#endif
  m_log.setFilter(LogLevel::Level::Warning);
}

void OutputLoopbackTests::realTcpStreamPreservesClipboardAndInputOrdering()
{
  // Only a new ephemeral localhost endpoint is used. No desktop input or OS clipboard
  // API is called, and the user's Deskflow listener is never contacted.
  QTcpServer listener;
  listener.setProxy(QNetworkProxy::NoProxy);
  QVERIFY2(listener.listen(QHostAddress::LocalHost, 0), qPrintable(listener.errorString()));

  LoopbackEventQueue events;
  SocketMultiplexer multiplexer;
  auto *socket = new TCPSocket(&events, &multiplexer);
  PacketStreamFilter stream(&events, socket, true);
  bool connected = false;
  bool failed = false;
  events.addHandler(EventTypes::DataSocketConnected, stream.getEventTarget(), [&](const Event &) { connected = true; });
  events.addHandler(EventTypes::DataSocketConnectionFailed, stream.getEventTarget(), [&](const Event &) {
    failed = true;
  });
  events.addHandler(EventTypes::StreamOutputError, stream.getEventTarget(), [&](const Event &) { failed = true; });
  NetworkAddress address("127.0.0.1", listener.serverPort());
  address.resolve();
  socket->connect(address);
  QVERIFY(waitFor(events, [&] { return failed || (connected && listener.hasPendingConnections()); }));
  QVERIFY(!failed);
  QVERIFY(connected);
  std::unique_ptr<QTcpSocket> peer(listener.nextPendingConnection());
  QVERIFY(peer != nullptr);
  peer->setReadBufferSize(4096);

  ProtocolUtil::writef(&stream, kMsgDMouseMove, 10, 20);
  std::string payload(256 * 1024, '\x5a');
  payload[0] = '\0';
  payload[16 * 1024 - 1] = '\xff';
  payload[16 * 1024] = '\0';
  StreamChunker::sendClipboard(&stream, std::make_shared<const std::string>(payload), 0, 7);
  for (int i = 0; i < 100; ++i)
    ProtocolUtil::writef(&stream, kMsgDMouseMove, 100 + i, 200 + i);
  ProtocolUtil::writef(&stream, kMsgDKeyDown1_1, 0x76, KeyModifierControl, 0x2f);
  ProtocolUtil::writef(&stream, kMsgDMouseDown, 1);
  ProtocolUtil::writef(&stream, kMsgDMouseMove, 300, 220);
  ProtocolUtil::writef(&stream, kMsgDMouseMove, 310, 230);
  ProtocolUtil::writef(&stream, kMsgDMouseUp, 1);
  ProtocolUtil::writef(&stream, kMsgDMouseMove, 320, 240);
  ProtocolUtil::writef(&stream, kMsgCLeave);

  // Deliberately let the peer's read buffer remain full for a short interval. Exact
  // coalescing counts are covered by deterministic tests, not OS buffer timing.
  QTest::qWait(30);
  QByteArray buffered;
  std::vector<QByteArray> packets;
  const auto receive = [&] {
    buffered.append(peer->readAll());
    while (buffered.size() >= 4) {
      const auto size = qFromBigEndian<quint32>(buffered.constData());
      if (size > 1024 * 1024)
        return true;
      if (buffered.size() < 4 + qsizetype(size))
        break;
      packets.push_back(buffered.mid(4, size));
      buffered.remove(0, 4 + size);
    }
    return failed || (!packets.empty() && packets.back() == QByteArray("COUT"));
  };
  QVERIFY(waitFor(events, receive));
  QVERIFY(!failed);
  QVERIFY(buffered.isEmpty());
  QVERIFY(!packets.empty());
  QCOMPARE(packets.back(), QByteArray("COUT"));

  QByteArray restoredClipboard;
  int clipboardEnd = -1;
  int paste = -1;
  int lastPointerBeforePaste = -1;
  int down = -1;
  int up = -1;
  int dragMoves = 0;
  bool started = false;
  for (size_t i = 0; i < packets.size(); ++i) {
    const auto &packet = packets[i];
    const auto tag = packet.first(4);
    if (tag == "DCLP") {
      QVERIFY(packet.size() >= 14);
      QCOMPARE(quint8(packet[4]), quint8(0));
      QCOMPARE(qFromBigEndian<quint32>(packet.constData() + 5), quint32(7));
      const auto size = qFromBigEndian<quint32>(packet.constData() + 10);
      QCOMPARE(packet.size(), qsizetype(14 + size));
      const auto data = packet.mid(14);
      switch (quint8(packet[9])) {
      case 1:
        QVERIFY(!started);
        started = true;
        QCOMPARE(data, QByteArray("262144"));
        break;
      case 2:
        QVERIFY(started);
        QVERIFY(clipboardEnd < 0);
        restoredClipboard += data;
        break;
      case 3:
        QVERIFY(started);
        QVERIFY(clipboardEnd < 0);
        clipboardEnd = int(i);
        QVERIFY(data.isEmpty());
        break;
      default:
        QFAIL("Unexpected clipboard chunk mark");
      }
    } else if (tag == "DKDN") {
      paste = int(i);
      QCOMPARE(packet, QByteArray::fromHex("444b444e00760002002f"));
      QVERIFY(clipboardEnd >= 0 && clipboardEnd < paste);
      QVERIFY(lastPointerBeforePaste >= 0);
      QCOMPARE(packets[size_t(lastPointerBeforePaste)], QByteArray::fromHex("444d4d5600c7012b"));
    } else if (tag == "DMDN") {
      down = int(i);
    } else if (tag == "DMUP") {
      up = int(i);
    } else if (tag == "DMMV") {
      if (paste < 0)
        lastPointerBeforePaste = int(i);
      if (down >= 0 && up < 0)
        ++dragMoves;
    }
  }
  QCOMPARE(restoredClipboard, QByteArray::fromStdString(payload));
  QVERIFY(paste > clipboardEnd);
  QVERIFY(down > paste);
  QVERIFY(up > down);
  QCOMPARE(dragMoves, 2);
  QCOMPARE(packets[packets.size() - 2], QByteArray::fromHex("444d4d56014000f0"));
  QCOMPARE(peer->state(), QAbstractSocket::ConnectedState);
  stream.close();
  events.drain();
}

void OutputLoopbackTests::concurrentSecureSocketHandshakes_completeIndependently()
{
  QTemporaryDir isolated;
  QVERIFY(isolated.isValid());
  Settings::setSettingsFile(isolated.filePath("settings.ini"));
  Settings::setStateFile(isolated.filePath("state.ini"));

  const auto pem = isolated.filePath("pair.pem");
  deskflow::generatePemSelfSignedCert(pem);
  Settings::setValue(Settings::Security::Certificate, pem);
  QFile file(pem);
  QVERIFY(file.open(QIODevice::ReadOnly));
  const QSslCertificate certificate(file.readAll(), QSsl::Pem);
  QVERIFY(!certificate.isNull());

  FingerprintDatabase trusted;
  trusted.addTrusted({QCryptographicHash::Sha256, certificate.digest(QCryptographicHash::Sha256)});
  QVERIFY(QDir().mkpath(QFileInfo(Settings::tlsTrustedServersDb()).absolutePath()));
  QVERIFY(QDir().mkpath(QFileInfo(Settings::tlsTrustedClientsDb()).absolutePath()));
  QVERIFY(trusted.write(Settings::tlsTrustedServersDb()));
  QVERIFY(trusted.write(Settings::tlsTrustedClientsDb()));

  LoopbackEventQueue events;
  SocketMultiplexer multiplexer;
  SecureListenSocket listener(&events, &multiplexer, IArchNetwork::AddressFamily::INet, SecurityLevel::PeerAuth);

  std::unique_ptr<NetworkAddress> listenAddr;
  for (int port = 45100; port < 45200 && !listenAddr; ++port) {
    auto candidate = std::make_unique<NetworkAddress>("127.0.0.1", port);
    candidate->resolve();
    try {
      listener.bind(*candidate);
      listenAddr = std::move(candidate);
    } catch (...) {
    }
  }
  QVERIFY(listenAddr != nullptr);

  std::vector<std::unique_ptr<IDataSocket>> accepted;
  int serverAccepted = 0;
  int clientConnected = 0;
  bool failed = false;

  events.addHandler(EventTypes::ListenSocketConnecting, listener.getEventTarget(), [&](const Event &) {
    if (auto sock = listener.accept()) {
      auto *target = sock->getEventTarget();
      events.addHandler(EventTypes::ClientListenerAccepted, target, [&](const Event &) { ++serverAccepted; });
      events.addHandler(EventTypes::ClientListenerDisconnectedOnAccept, target, [&](const Event &) { failed = true; });
      accepted.push_back(std::move(sock));
    }
  });

  auto startClient = [&]() {
    auto sock =
        std::make_unique<SecureSocket>(&events, &multiplexer, IArchNetwork::AddressFamily::INet, SecurityLevel::PeerAuth);
    sock->initSsl(false);
    events.addHandler(EventTypes::DataSocketSecureConnected, sock->getEventTarget(), [&](const Event &) {
      ++clientConnected;
    });
    events.addHandler(EventTypes::DataSocketConnectionFailed, sock->getEventTarget(), [&](const Event &) {
      failed = true;
    });
    sock->connect(*listenAddr);
    return sock;
  };

  auto clientA = startClient();
  auto clientB = startClient();

  QVERIFY(waitFor(events, [&] { return failed || (serverAccepted == 2 && clientConnected == 2); }));
  QVERIFY(!failed);
  QCOMPARE(accepted.size(), size_t(2));

  clientA->write("PING1", 5);
  clientB->write("PING2", 5);

  std::string recv0;
  std::string recv1;
  QVERIFY(waitFor(events, [&] {
    char buf[16];
    if (uint32_t n = accepted[0]->read(buf, sizeof(buf)); n > 0)
      recv0.append(buf, n);
    if (uint32_t n = accepted[1]->read(buf, sizeof(buf)); n > 0)
      recv1.append(buf, n);
    return recv0.size() == 5 && recv1.size() == 5;
  }));
  QVERIFY((recv0 == "PING1" && recv1 == "PING2") || (recv0 == "PING2" && recv1 == "PING1"));

  clientA->close();
  clientB->close();
  for (auto &sock : accepted)
    sock->close();
  listener.close();
  events.drain();
}

void OutputLoopbackTests::pausedReceiverPreservesPriorityAndBulkPacing_data()
{
  QTest::addColumn<bool>("tls");
  QTest::addColumn<int>("imageWidth");
  QTest::newRow("plain TCP") << false << 0;
  QTest::newRow("TLS") << true << 0;
  QTest::newRow("TLS 1080p") << true << 1920;
  QTest::newRow("TLS 1440p") << true << 2560;
}

void OutputLoopbackTests::pausedReceiverPreservesPriorityAndBulkPacing()
{
  QFETCH(bool, tls);
  QFETCH(int, imageWidth);
  if (tls && !QSslSocket::supportsSsl())
    QSKIP("Qt TLS backend unavailable");
  QTemporaryDir isolated;
  QVERIFY(isolated.isValid());
  Settings::setSettingsFile(isolated.filePath("settings.ini"));
  Settings::setStateFile(isolated.filePath("state.ini"));
  ProbeServer listener;
  listener.tls = tls;
  listener.setProxy(QNetworkProxy::NoProxy);
  if (tls) {
    const auto pem = isolated.filePath("probe.pem");
    deskflow::generatePemSelfSignedCert(pem);
    Settings::setValue(Settings::Security::Certificate, pem);
    QFile file(pem);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const auto bytes = file.readAll();
    listener.certificate = QSslCertificate(bytes, QSsl::Pem);
    listener.key = QSslKey(bytes, QSsl::Rsa, QSsl::Pem);
    QVERIFY(!listener.certificate.isNull());
    QVERIFY(!listener.key.isNull());
    FingerprintDatabase trusted;
    trusted.addTrusted({QCryptographicHash::Sha256, listener.certificate.digest(QCryptographicHash::Sha256)});
    QVERIFY(QDir().mkpath(QFileInfo(Settings::tlsTrustedServersDb()).absolutePath()));
    QVERIFY(trusted.write(Settings::tlsTrustedServersDb()));
  }
  QVERIFY(listener.listen(QHostAddress::LocalHost, 0));

  LoopbackEventQueue events;
  SocketMultiplexer multiplexer;
  TCPSocket *socket;
  if (tls) {
    auto *secure = new SecureSocket(&events, &multiplexer, IArchNetwork::AddressFamily::INet, SecurityLevel::Encrypted);
    secure->initSsl(false);
    socket = secure;
  } else {
    socket = new TCPSocket(&events, &multiplexer);
  }
  PacketStreamFilter stream(&events, socket, true);
  bool connected = false;
  bool failed = false;
  events.addHandler(
      tls ? EventTypes::DataSocketSecureConnected : EventTypes::DataSocketConnected, stream.getEventTarget(),
      [&](const auto &) { connected = true; }
  );
  events.addHandler(EventTypes::StreamOutputError, stream.getEventTarget(), [&](const auto &) { failed = true; });
  events.addHandler(EventTypes::StreamInputShutdown, stream.getEventTarget(), [&](const auto &) { failed = true; });
  NetworkAddress address("127.0.0.1", listener.serverPort());
  address.resolve();
  socket->connect(address);
  QVERIFY(waitFor(events, [&] {
    return failed || (connected &&
                      (tls ? listener.tlsPeer && listener.tlsPeer->isEncrypted() : listener.hasPendingConnections()));
  }));
  QVERIFY(!failed);
  std::unique_ptr<QTcpSocket> peer(tls ? listener.tlsPeer : listener.nextPendingConnection());
  QVERIFY(peer);
  peer->setReadBufferSize(1024);

  // Use distinct data across chunk boundaries so a duplicated or swapped
  // chunk cannot pass the byte comparison. Include a short final chunk.
  const auto payloadSize = imageWidth ? imageWidth * (imageWidth * 9 / 16) * 4 + 37 : 512 * 1024;
  std::string payload(payloadSize, 'Z');
  for (size_t i = 0; i < payload.size(); ++i)
    payload[i] = static_cast<char>((i * 17 + i / 251) & 0xff);
  StreamChunker::sendClipboard(&stream, std::make_shared<const std::string>(payload), 0, 7);
  // Pause application reads while the real send thread can progress. Filtering
  // events still runs, reproducing a sender with a non-reading peer.
  QElapsedTimer paused;
  paused.start();
  while (paused.elapsed() < 30) {
    events.drain();
    QTest::qWait(1);
  }
  QVERIFY2(stream.hasPendingOutput(), "bulk was entirely fed into TCP/TLS during the paused receiver interval");
  ProtocolUtil::writef(&stream, kMsgDKeyUp, kKeyControl_L, 0, 0x1d);
  ProtocolUtil::writef(&stream, kMsgCInfoAck);
  const std::string frame(deskflow::Microphone::kFrameBytes, '\0');
  if (tls)
    ProtocolUtil::writef(&stream, deskflow::Microphone::kFrameMessage, &frame);
  ProtocolUtil::writef(&stream, kMsgDKeyDown1_1, 0x61, 0, 0x1e);
  ProtocolUtil::writef(&stream, kMsgDMouseDown, 1);
  ProtocolUtil::writef(&stream, kMsgDMouseMove, 1, 2);
  ProtocolUtil::writef(&stream, kMsgDMouseMove, 3, 4);
  ProtocolUtil::writef(&stream, kMsgDMouseUp, 1);
  ProtocolUtil::writef(&stream, kMsgDMouseWheel, 0, 120);
  ProtocolUtil::writef(&stream, kMsgDMouseRelMove, 5, 6);
  const std::string language = "zh";
  ProtocolUtil::writef(&stream, kMsgDKeyDown, kKeyControl_L, 0, 0x1d, &language);
  ProtocolUtil::writef(&stream, kMsgDKeyDown, 'a', KeyModifierControl, 0x1e, &language);
  ProtocolUtil::writef(&stream, kMsgDKeyUp, 'a', KeyModifierControl, 0x1e);
  ProtocolUtil::writef(&stream, kMsgDKeyUp, kKeyControl_L, 0, 0x1d);
  ProtocolUtil::writef(&stream, kMsgCLeave);
  ProtocolUtil::writef(&stream, kMsgCEnter, 10, 20, 8, 0);
  ProtocolUtil::writef(&stream, kMsgDKeyDown, kKeyControl_R, 0, 0x11d, &language);
  QElapsedTimer handoff;
  handoff.start();
  ProtocolUtil::writef(&stream, kMsgDKeyDown, 'v', KeyModifierControl, 0x2f, &language);
  ProtocolUtil::writef(&stream, kMsgDKeyUp, 'v', KeyModifierControl, 0x2f);
  ProtocolUtil::writef(&stream, kMsgDKeyUp, kKeyControl_R, 0, 0x11d);
  ProtocolUtil::writef(&stream, kMsgCKeepAlive);
  if (tls) {
    ProtocolUtil::writef(&stream, deskflow::Microphone::kAckMessage);
    ProtocolUtil::writef(&stream, deskflow::Microphone::kAckMessage);
  }
  ProtocolUtil::writef(&stream, kMsgDMouseMove, 12, 21);
  ProtocolUtil::writef(&stream, kMsgCLeave);
  // The small cases exercise a slow reader throughout. For larger images
  // let the peer read normally once the handoff has been queued.
  if (imageWidth)
    peer->setReadBufferSize(0);

  QByteArray buffered;
  QList<QByteArray> packets;
  int leaves = 0;
  QVERIFY(waitFor(events, [&] {
    buffered.append(peer->readAll());
    while (buffered.size() >= 4) {
      const auto size = qFromBigEndian<quint32>(buffered.constData());
      if (size > 1024 * 1024)
        return true;
      if (buffered.size() < 4 + qsizetype(size))
        break;
      packets.append(buffered.mid(4, size));
      if (packets.last() == "COUT")
        ++leaves;
      buffered.remove(0, 4 + size);
    }
    return failed || leaves == 2;
  }));
  QVERIFY(!failed);
  QVERIFY(buffered.isEmpty());
  const auto elapsed = handoff.elapsed();
  QByteArray assembled;
  QList<QByteArray> controls;
  int end = -1;
  int typing = -1;
  int microphone = -1;
  int lastMotion = -1;
  int heartbeat = -1;
  int earlyAcks = 0;
  int paste = -1;
  for (qsizetype i = 0; i < packets.size(); ++i) {
    const auto &packet = packets[i];
    if (packet.startsWith("DCLP")) {
      QVERIFY(packet.size() >= 14);
      QVERIFY(end < 0);
      QCOMPARE(quint8(packet[4]), quint8(0));
      QCOMPARE(qFromBigEndian<quint32>(packet.constData() + 5), quint32(7));
      QCOMPARE(qFromBigEndian<quint32>(packet.constData() + 10), quint32(packet.size() - 14));
      if (quint8(packet[9]) == ChunkType::DataChunk)
        assembled += packet.mid(14);
      if (quint8(packet[9]) == ChunkType::DataEnd)
        end = int(i);
    } else if (packet.startsWith("DMIC")) {
      microphone = int(i);
      QCOMPARE(packet.mid(8), QByteArray::fromStdString(frame));
    } else if (packet == "CMIA") {
      QVERIFY(end < 0);
      ++earlyAcks;
    } else if (packet.startsWith("CALV")) {
      heartbeat = int(i);
    } else if (packet.startsWith("DKDL") && qFromBigEndian<quint16>(packet.constData() + 4) == 'v') {
      paste = int(i);
    } else {
      if (packet == "COUT" && paste < 0)
        QVERIFY(end < 0);
      if (packet.startsWith("DKDN"))
        typing = int(i);
      if (packet.startsWith("DMMV"))
        lastMotion = int(i);
      controls.append(packet.first(4));
    }
  }
  QCOMPARE(assembled, QByteArray::fromStdString(payload));
  QVERIFY(lastMotion >= 0 && lastMotion < end);
  if (tls)
    QVERIFY(microphone >= 0 && microphone < typing);
  QVERIFY(typing >= 0 && typing < end);
  QVERIFY(heartbeat >= 0 && heartbeat < end);
  QCOMPARE(earlyAcks, tls ? 2 : 0);
  QVERIFY(paste > end);
  QCOMPARE(packets.at(lastMotion), QByteArray::fromHex("444d4d56 000c 0015"));
  QCOMPARE(
      packets.mid(paste + 1),
      (QList<QByteArray>{
          QByteArray::fromHex("444b5550 0076 0002 002f"), QByteArray::fromHex("444b5550 efe4 0000 011d"), "COUT"
      })
  );
  QCOMPARE(
      controls, (QList<QByteArray>{"DKUP", "CIAK", "DKDN", "DMDN", "DMMV", "DMMV", "DMUP", "DMWM", "DMRM", "DKDL",
                                   "DKDL", "DKUP", "DKUP", "COUT", "CINN", "DKDL", "DMMV", "DKUP", "DKUP", "COUT"})
  );
  if (imageWidth)
    qInfo(
        "TLS handoff bytes=%d ctrlVToLeaveMs=%lld payloadAndOrderVerified=1", payloadSize,
        static_cast<long long>(elapsed)
    );
  stream.close();
  events.drain();
}

QTEST_GUILESS_MAIN(OutputLoopbackTests)

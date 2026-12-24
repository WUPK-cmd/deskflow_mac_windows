/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Synergy App Ltd
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "ClientProxyTests.h"

#include "../deskflow/MockEventQueue.h"
#include "deskflow/AppUtil.h"
#include "deskflow/Microphone.h"
#include "deskflow/PacketStreamFilter.h"
#include "io/IStream.h"
#include "net/SocketMultiplexer.h"
#include "net/TCPSocket.h"
#include "server/ClientProxy1_0.h"
#include "server/ClientProxy1_1.h"
#include "server/ClientProxy1_6.h"
#include "server/ClientProxy1_7.h"
#include "server/ClientProxy1_8.h"

#include <memory>
#include <string>
#include <vector>

#include <QByteArray>
#include <QTest>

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

class CapturingStream : public deskflow::IStream
{
public:
  QByteArray take()
  {
    auto bytes = m_buffer;
    m_buffer.clear();
    return bytes;
  }

  void write(const void *buffer, uint32_t n) override
  {
    m_buffer.append(static_cast<const char *>(buffer), n);
  }

  void close() override
  {
  }

  uint32_t read(void *, uint32_t) override
  {
    return 0;
  }

  void flush() override
  {
    ++flushCalls;
  }

  void shutdownInput() override
  {
  }

  void shutdownOutput() override
  {
  }

  void *getEventTarget() const override
  {
    return const_cast<CapturingStream *>(this);
  }

  bool isReady() const override
  {
    return false;
  }

  uint32_t getSize() const override
  {
    return 0;
  }

  int flushCalls = 0;

private:
  QByteArray m_buffer;
};

// An unconnected socket that only counts bytes. No audio device is opened.
class CountingSocket : public TCPSocket
{
public:
  using TCPSocket::TCPSocket;
  void write(const void *, uint32_t size) override
  {
    written += size;
  }
  bool hasPendingOutput() const override
  {
    return busy;
  }
  uint32_t written = 0;
  bool busy = false;
};

class MicrophoneTestProxy : public ClientProxy1_8
{
public:
  using ClientProxy1_8::ClientProxy1_8;
  using ClientProxy1_8::parseMessage;
};

std::unique_ptr<ClientProxy> makeProxy(int minor, deskflow::IStream *stream, IEventQueue *events)
{
  // the 1.4 and later constructors assert the server pointer is non-null but only store it
  auto *server = reinterpret_cast<Server *>(0x1);

  std::unique_ptr<ClientProxy> proxy;
  switch (minor) {
  case 0:
    proxy = std::make_unique<ClientProxy1_0>("client", stream, events);
    break;
  case 1:
    proxy = std::make_unique<ClientProxy1_1>("client", stream, events);
    break;
  case 6:
    proxy = std::make_unique<ClientProxy1_6>("client", stream, server, events);
    break;
  case 7:
    proxy = std::make_unique<ClientProxy1_7>("client", stream, server, events);
    break;
  case 8:
    proxy = std::make_unique<ClientProxy1_8>("client", stream, server, events, QString{});
    break;
  default:
    break;
  }
  return proxy;
}

struct ProxyUnderTest
{
  MockEventQueue events;
  CapturingStream *stream = new CapturingStream;
  std::unique_ptr<ClientProxy> proxy;

  explicit ProxyUnderTest(int minor) : proxy(makeProxy(minor, stream, &events))
  {
    // drop the query-info and layout-sync messages the constructors send
    stream->take();
  }
};

const KeyID kKey = 0x61;
const KeyModifierMask kMask = 0;
const KeyButton kButton = 0x1e;
const int32_t kCount = 3;
const std::string kLang = "en";

} // namespace

void ClientProxyTests::initTestCase()
{
#ifdef Q_OS_WIN
  m_arch.init();
#endif
  // the 1.8 constructor reads the keyboard layouts through AppUtil::instance()
  static TestAppUtil appUtil;
}

void ClientProxyTests::microphoneRequiresPinnedPeerAndOptIn()
{
  MockEventQueue events;
  auto *server = reinterpret_cast<Server *>(0x1);
  const QString fingerprint(64, QLatin1Char('a'));
  const auto *ready = reinterpret_cast<const uint8_t *>(deskflow::Microphone::kReadyMessage);
  MicrophoneTestProxy unverified("mac", new CapturingStream, server, &events, {});
  MicrophoneTestProxy verified("mac", new CapturingStream, server, &events, fingerprint);

  OptionsList options;
  unverified.offerMicrophone(options, fingerprint);
  QVERIFY(options.empty());
  QVERIFY(unverified.parseMessage(ready));
  QVERIFY(!unverified.acceptsMicrophone());

  verified.offerMicrophone(options, QString(64, QLatin1Char('b')));
  QVERIFY(options.empty());
  QVERIFY(verified.parseMessage(ready));
  QVERIFY(!verified.acceptsMicrophone());

  verified.offerMicrophone(options, fingerprint);
  QCOMPARE(options, (OptionsList{kOptionMicrophoneFollow, 1}));
  QVERIFY(!verified.acceptsMicrophone());
  QVERIFY(verified.parseMessage(ready));
  QVERIFY(verified.acceptsMicrophone());

  options.clear();
  verified.offerMicrophone(options, {});
  QVERIFY(options.empty());
  QVERIFY(!verified.acceptsMicrophone());
}

void ClientProxyTests::microphoneKeepsOnlyFreshFrames()
{
  using namespace std::chrono_literals;
  using Slot = deskflow::Microphone::FrameSlot;
  const auto now = Slot::Clock::now();
  Slot slot;
  slot.put("old", now);
  slot.put("fresh", now + 20ms);
  QCOMPARE(slot.take(now + 30ms), QByteArray("fresh"));
  QVERIFY(slot.take(now + 31ms).isEmpty());
  slot.put("expired", now);
  QVERIFY(slot.take(now + 40ms).isEmpty());
  slot.put("prior route", now);
  slot.clear();
  QVERIFY(slot.take(now + 1ms).isEmpty());
}

void ClientProxyTests::microphoneWaitsForWritableStreamAndTwoAcks()
{
  using deskflow::Microphone;
  MockEventQueue events;
  SocketMultiplexer multiplexer;
  auto *socket = new CountingSocket(&events, &multiplexer);
  auto *filter = new PacketStreamFilter(&events, socket);
  const QString fingerprint(64, QLatin1Char('a'));
  MicrophoneTestProxy proxy("mac", filter, reinterpret_cast<Server *>(0x1), &events, fingerprint);
  const std::string silence(Microphone::kFrameBytes, '\0');
  const auto *ack = reinterpret_cast<const uint8_t *>(Microphone::kAckMessage);
  const auto *ready = reinterpret_cast<const uint8_t *>(Microphone::kReadyMessage);
  constexpr uint32_t packetBytes = 4 + 8 + Microphone::kFrameBytes;
  socket->written = 0;
  OptionsList options;
  proxy.offerMicrophone(options, fingerprint);
  proxy.sendMicrophone(silence);
  QCOMPARE(socket->written, 0u);
  QVERIFY(proxy.parseMessage(ready));
  QVERIFY(proxy.parseMessage(ack)); // Stray ack must not create credit.
  socket->busy = true;
  QVERIFY(!proxy.canSendMicrophone());
  proxy.sendMicrophone(silence);
  socket->busy = false;
  QVERIFY(proxy.canSendMicrophone());
  proxy.sendMicrophone("short");
  QCOMPARE(socket->written, 0u);
  proxy.sendMicrophone(silence);
  proxy.sendMicrophone(silence);
  QVERIFY(!proxy.canSendMicrophone());
  proxy.sendMicrophone(silence);
  QCOMPARE(socket->written, 2 * packetBytes);
  QVERIFY(proxy.parseMessage(ack));
  QVERIFY(proxy.canSendMicrophone());
  proxy.sendMicrophone(silence);
  QCOMPARE(socket->written, 3 * packetBytes);
  QVERIFY(!proxy.canSendMicrophone());
  QVERIFY(proxy.parseMessage(ack));
  QVERIFY(proxy.parseMessage(ack));
  QVERIFY(proxy.canSendMicrophone());
  proxy.offerMicrophone(options, {});
  QVERIFY(!proxy.canSendMicrophone());
  proxy.sendMicrophone(silence);
  QCOMPARE(socket->written, 3 * packetBytes);
}

void ClientProxyTests::closeQueuesMessageWithoutWaitingForPeer()
{
  ProxyUnderTest test(0);
  test.proxy->close("CBYE");
  QCOMPARE(test.stream->take(), QByteArray("CBYE"));
  QCOMPARE(test.stream->flushCalls, 0);
}

// These formats are frozen because shipped third-party clients parse them byte
// for byte: Synergy 1.4 through 1.14.1 negotiate 1.4 through 1.7, Barrier and
// Input Leap negotiate 1.6, and Synergy 1.14.2 onwards and Deskflow negotiate 1.8.
void ClientProxyTests::keyDown_data()
{
  QTest::addColumn<int>("minor");
  QTest::addColumn<QByteArray>("expected");

  QTest::newRow("1.0") << 0 << "DKDN" + QByteArray::fromHex("0061 0000");
  QTest::newRow("1.1") << 1 << "DKDN" + QByteArray::fromHex("0061 0000 001e");
  QTest::newRow("1.6") << 6 << "DKDN" + QByteArray::fromHex("0061 0000 001e");
  QTest::newRow("1.7") << 7 << "DKDN" + QByteArray::fromHex("0061 0000 001e");
  QTest::newRow("1.8") << 8 << "DKDL" + QByteArray::fromHex("0061 0000 001e 00000002") + "en";
}

void ClientProxyTests::keyDown()
{
  QFETCH(int, minor);
  QFETCH(QByteArray, expected);

  ProxyUnderTest test(minor);
  test.proxy->keyDown(kKey, kMask, kButton, kLang);
  QCOMPARE(test.stream->take(), expected);
}

void ClientProxyTests::keyRepeat_data()
{
  QTest::addColumn<int>("minor");
  QTest::addColumn<QByteArray>("expected");

  QTest::newRow("1.0") << 0 << "DKRP" + QByteArray::fromHex("0061 0000 0003");
  QTest::newRow("1.1") << 1 << "DKRP" + QByteArray::fromHex("0061 0000 0003 001e");
  QTest::newRow("1.6") << 6 << "DKRP" + QByteArray::fromHex("0061 0000 0003 001e");
  QTest::newRow("1.7") << 7 << "DKRP" + QByteArray::fromHex("0061 0000 0003 001e");
  QTest::newRow("1.8") << 8 << "DKRP" + QByteArray::fromHex("0061 0000 0003 001e 00000002") + "en";
}

void ClientProxyTests::keyRepeat()
{
  QFETCH(int, minor);
  QFETCH(QByteArray, expected);

  ProxyUnderTest test(minor);
  test.proxy->keyRepeat(kKey, kMask, kCount, kButton, kLang);
  QCOMPARE(test.stream->take(), expected);
}

void ClientProxyTests::keyUp_data()
{
  QTest::addColumn<int>("minor");
  QTest::addColumn<QByteArray>("expected");

  QTest::newRow("1.0") << 0 << "DKUP" + QByteArray::fromHex("0061 0000");
  QTest::newRow("1.1") << 1 << "DKUP" + QByteArray::fromHex("0061 0000 001e");
  QTest::newRow("1.6") << 6 << "DKUP" + QByteArray::fromHex("0061 0000 001e");
  QTest::newRow("1.7") << 7 << "DKUP" + QByteArray::fromHex("0061 0000 001e");
  QTest::newRow("1.8") << 8 << "DKUP" + QByteArray::fromHex("0061 0000 001e");
}

void ClientProxyTests::keyUp()
{
  QFETCH(int, minor);
  QFETCH(QByteArray, expected);

  ProxyUnderTest test(minor);
  test.proxy->keyUp(kKey, kMask, kButton);
  QCOMPARE(test.stream->take(), expected);
}

QTEST_MAIN(ClientProxyTests)

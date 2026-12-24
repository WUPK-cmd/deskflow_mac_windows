// SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception

#pragma once

#include <QByteArray>

#include <chrono>
#include <memory>
#include <utility>

class QString;

namespace deskflow {

class Microphone
{
public:
  enum class Route
  {
    Muted,
    Local,
    Remote
  };

  // The wire format is 20 ms of 48 kHz mono signed 16-bit little-endian PCM.
  static constexpr int kSamples = 960;
  static constexpr int kFrameBytes = kSamples * 2;
  static constexpr auto kFrameMessage = "DMIC%s";
  static constexpr auto kReadyMessage = "CMIR";
  static constexpr auto kAckMessage = "CMIA";

  // Accessed under the worker's route lock. Keep only the newest frame
  // through brief socket stalls and never replay stale sound on recovery.
  class FrameSlot
  {
  public:
    using Clock = std::chrono::steady_clock;
    void put(QByteArray frame, Clock::time_point now = Clock::now())
    {
      m_frame = std::move(frame);
      m_received = now;
    }
    QByteArray take(Clock::time_point now = Clock::now())
    {
      QByteArray frame;
      frame.swap(m_frame);
      if (now - m_received >= std::chrono::milliseconds(40))
        return {};
      return frame;
    }
    void clear()
    {
      m_frame.clear();
    }

  private:
    QByteArray m_frame;
    Clock::time_point m_received{};
  };

  static std::unique_ptr<Microphone> open(const QString &inputName, const QString &outputName);
  ~Microphone();

  void setRoute(Route route);
  QByteArray takeFrame();
  void receiveFrame(QByteArray frame);

private:
  class Worker;
  explicit Microphone(std::unique_ptr<Worker> worker);
  std::unique_ptr<Worker> m_worker;
};

} // namespace deskflow

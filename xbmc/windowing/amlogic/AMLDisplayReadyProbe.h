/*
 *  Copyright (C) 2026 Team CoreELEC
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <atomic>
#include <string>
#include <thread>

// Ends the "delay after refresh rate change" early once the display chain
// shows a picture again, instead of always waiting for the full delay.
//
// Epson projectors (ESC/VP21 over TCP port 3629): while a projector resyncs
// to a new HDMI mode it stops answering ESC/VP21 entirely, then answers again
// ("SIGNAL=01") about when the picture comes back. The probe asks "SIGNAL?"
// every 100 ms and reports ready on the first answer after a silence. If the
// projector never goes silent (no resync, standby, unreachable), it never
// reports ready and the user's delay stays the maximum wait.
class CAMLDisplayReadyProbe
{
public:
  explicit CAMLDisplayReadyProbe(std::string host);
  ~CAMLDisplayReadyProbe();

  CAMLDisplayReadyProbe(const CAMLDisplayReadyProbe&) = delete;
  CAMLDisplayReadyProbe& operator=(const CAMLDisplayReadyProbe&) = delete;

  bool IsReady() const { return m_ready.load(); }

private:
  void Run();
  int Connect();

  const std::string m_host;
  std::atomic<bool> m_stop{false};
  std::atomic<bool> m_ready{false};
  std::thread m_thread;
};

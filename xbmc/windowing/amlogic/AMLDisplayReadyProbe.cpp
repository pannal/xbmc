/*
 *  Copyright (C) 2026 Team CoreELEC
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AMLDisplayReadyProbe.h"

#include "utils/log.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace
{
constexpr const char* PORT = "3629";
constexpr int PERIOD_MS = 100; // one "SIGNAL?" per period while answered
constexpr int SILENT_MS = 1000; // no answer for this long = projector resyncing
constexpr char HELLO[] = {'E', 'S', 'C', '/', 'V', 'P', '.', 'n', 'e', 't', 0x10, 0x03, 0, 0, 0, 0};

using Clock = std::chrono::steady_clock;

long long MsSince(Clock::time_point t)
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
}

// Waits up to timeoutMs for fd to get events, waking every PERIOD_MS to honour
// stop (the owner joins this thread from the render thread). With fd < 0 it
// just sleeps. Returns >0 ready, 0 timeout or stop, <0 error.
int WaitFor(int fd, short events, int timeoutMs, const std::atomic<bool>& stop)
{
  for (int waited = 0; waited < timeoutMs && !stop.load(); waited += PERIOD_MS)
  {
    pollfd p{fd, events, 0};
    const int r = poll(&p, 1, PERIOD_MS);
    if (r != 0)
      return r < 0 && errno == EINTR ? 0 : r;
  }
  return 0;
}
} // namespace

CAMLDisplayReadyProbe::CAMLDisplayReadyProbe(std::string host)
  : m_host(std::move(host)), m_thread(&CAMLDisplayReadyProbe::Run, this)
{
}

CAMLDisplayReadyProbe::~CAMLDisplayReadyProbe()
{
  m_stop = true;
  if (m_thread.joinable())
    m_thread.join();
}

int CAMLDisplayReadyProbe::Connect()
{
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(m_host.c_str(), PORT, &hints, &res) != 0 || !res)
    return -1;

  int fd = socket(res->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen) != 0 && errno != EINPROGRESS)
  {
    close(fd);
    fd = -1;
  }
  freeaddrinfo(res);
  if (fd < 0)
    return -1;

  int err = 0;
  socklen_t len = sizeof(err);
  if (WaitFor(fd, POLLOUT, SILENT_MS, m_stop) <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 ||
      err != 0 || send(fd, HELLO, sizeof(HELLO), MSG_NOSIGNAL) != sizeof(HELLO))
  {
    close(fd);
    return -1;
  }
  char reply[64];
  if (WaitFor(fd, POLLIN, SILENT_MS, m_stop) <= 0 || recv(fd, reply, sizeof(reply), 0) <= 0)
  {
    close(fd);
    return -1;
  }
  return fd;
}

void CAMLDisplayReadyProbe::Run()
{
  const auto start = Clock::now();
  bool everConnected = false;
  bool warned = false;
  bool silent = false; // lost the picture: no answer, or SIGNAL=00/FF
  int fd = -1;
  std::string answer;

  while (!m_stop.load())
  {
    if (fd < 0)
    {
      fd = Connect();
      if (fd < 0)
      {
        // Only a projector we have already reached can be "resyncing".
        if (everConnected && !silent)
        {
          silent = true;
          CLog::Log(LOGINFO, "CAMLDisplayReadyProbe: {} unreachable after {} ms", m_host,
                    MsSince(start));
        }
        if (!everConnected && !std::exchange(warned, true))
          CLog::Log(LOGWARNING, "CAMLDisplayReadyProbe: cannot reach {}:{} (ESC/VP21)", m_host,
                    PORT);
        WaitFor(-1, 0, PERIOD_MS, m_stop);
        continue;
      }
      everConnected = true;
    }

    const auto asked = Clock::now();
    if (send(fd, "SIGNAL?\r", 8, MSG_NOSIGNAL) != 8)
    {
      close(fd);
      fd = -1;
      continue;
    }

    const int r = WaitFor(fd, POLLIN, SILENT_MS, m_stop);
    if (m_stop.load())
      break;
    if (r == 0)
    {
      if (!silent)
      {
        silent = true;
        CLog::Log(LOGINFO, "CAMLDisplayReadyProbe: {} silent after {} ms (resyncing)", m_host,
                  MsSince(start));
      }
      continue; // ask again; queued answers are drained below
    }

    char buf[128];
    const ssize_t n = r > 0 ? recv(fd, buf, sizeof(buf), 0) : -1;
    if (n <= 0)
    {
      close(fd);
      fd = -1;
      continue;
    }
    answer.append(buf, n);
    if (answer.size() > 256)
      answer.erase(0, answer.size() - 64);

    if (!silent && (answer.find("SIGNAL=00") != std::string::npos ||
                    answer.find("SIGNAL=FF") != std::string::npos))
    {
      silent = true;
      CLog::Log(LOGINFO, "CAMLDisplayReadyProbe: {} lost the signal after {} ms", m_host,
                MsSince(start));
      answer.clear();
    }
    else if (silent && answer.find("SIGNAL=01") != std::string::npos)
    {
      CLog::Log(LOGINFO, "CAMLDisplayReadyProbe: {} shows the picture again after {} ms", m_host,
                MsSince(start));
      m_ready = true;
      break;
    }
    if (!silent)
      answer.clear();

    const auto spent = MsSince(asked);
    if (spent < PERIOD_MS)
      WaitFor(-1, 0, PERIOD_MS - static_cast<int>(spent), m_stop);
  }

  if (fd >= 0)
    close(fd);
}

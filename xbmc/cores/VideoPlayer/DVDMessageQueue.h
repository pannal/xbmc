/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDMessage.h"
#include "threads/CriticalSection.h"
#include "threads/Event.h"

#include <algorithm>
#include <initializer_list>
#include <atomic>
#include <list>
#include <string>

struct DVDMessageListItem
{
  DVDMessageListItem(std::shared_ptr<CDVDMsg> msg, int prio) : message(std::move(msg))
  {
    priority = prio;
  }
  DVDMessageListItem() { priority = 0; }
  DVDMessageListItem(const DVDMessageListItem&) = delete;
  ~DVDMessageListItem() = default;

  DVDMessageListItem& operator=(const DVDMessageListItem&) = delete;

  std::shared_ptr<CDVDMsg> message;
  int priority;
};

enum MsgQueueReturnCode
{
  MSGQ_OK = 1,
  MSGQ_TIMEOUT = 0,
  MSGQ_ABORT = -1, // negative for legacy, not an error actually
  MSGQ_NOT_INITIALIZED = -2,
  MSGQ_INVALID_MSG = -3,
  MSGQ_OUT_OF_MEMORY = -4
};

#define MSGQ_IS_ERROR(c)    (c < 0)

class CDVDMessageQueue
{
public:
  static constexpr int PRIORITY_CONTROLS = 3;

  explicit CDVDMessageQueue(const std::string &owner);
  virtual ~CDVDMessageQueue();

  void Init();
  void Flush(CDVDMsg::Message message = CDVDMsg::DEMUXER_PACKET);
  void Abort();
  void End();

  MsgQueueReturnCode Put(const std::shared_ptr<CDVDMsg>& pMsg, int priority = 0);
  MsgQueueReturnCode PutBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority = 0);

  // Atomically append only if none of these message types is pending in either queue.
  // Returns false if blocked, aborted or not initialized.
  bool PutIfNoMessages(const std::shared_ptr<CDVDMsg>& pMsg,
                       std::initializer_list<CDVDMsg::Message> types);

  /**
   * msg,       message type from DVDMessage.h
   * timeout,   total wait budget in msec, including ineligible-message wakeups
   * priority,  minimum priority to get, outputs returned packets priority
   * lifecyclePending, 0: normal, 1: decode resync/pause only, 2: parent started/abort only,
   *                   3: priority controls while a video picture awaits output
   */
  MsgQueueReturnCode Get(std::shared_ptr<CDVDMsg>& pMsg,
                         std::chrono::milliseconds timeout,
                         int& priority,
                         int lifecyclePending = 0);
  MsgQueueReturnCode Get(std::shared_ptr<CDVDMsg>& pMsg, std::chrono::milliseconds timeout)
  {
    int priority = 0;
    return Get(pMsg, timeout, priority);
  }

  int GetDataSize() const { return m_iDataSize; }
  int GetTimeSize() const;
  double GetTimeSizeSeconds() const;
  bool HasMessages() const
  {
    std::unique_lock<CCriticalSection> lock(m_section);
    return !m_messages.empty() || !m_prioMessages.empty();
  }
  // True when a message of a type not in 'ignored' is queued.
  bool HasMessagesExcept(std::initializer_list<CDVDMsg::Message> ignored) const
  {
    std::unique_lock<CCriticalSection> lock(m_section);
    auto other = [&](const auto& item) {
      return std::none_of(ignored.begin(), ignored.end(),
                          [&](CDVDMsg::Message type) { return item.message->IsType(type); });
    };
    return std::any_of(m_messages.begin(), m_messages.end(), other) ||
           std::any_of(m_prioMessages.begin(), m_prioMessages.end(), other);
  }
  unsigned GetPacketCount(CDVDMsg::Message type);
  // Counts queued messages of type, except the message identified by excluded.
  unsigned GetPacketCount(CDVDMsg::Message type, const void* excluded);
  // Counts queued user time seeks (not trick-play steps), except the message identified by excluded.
  unsigned GetUserTimeSeekCount(const void* excluded = nullptr) const
  {
    std::unique_lock<CCriticalSection> lock(m_section);
    if (!m_bInitialized)
      return 0;
    const auto userSeek = [excluded](const auto& item) {
      return item.message->IsType(CDVDMsg::PLAYER_SEEK) && item.message.get() != excluded &&
             !std::static_pointer_cast<CDVDMsgPlayerSeek>(item.message)->GetTrickPlay();
    };
    return std::count_if(m_messages.begin(), m_messages.end(), userSeek) +
           std::count_if(m_prioMessages.begin(), m_prioMessages.end(), userSeek);
  }
  bool ReceivedAbortRequest() { return m_bAbortRequest; }
  void WaitUntilEmpty();

  // non messagequeue related functions
  // Fullness is data-based. A caller that lowers the time cap with timeBound
  // (Blu-ray menu-domain low latency) also makes the time level count, so the
  // cap actually limits read-ahead instead of only the reported level.
  bool IsFull() const
  {
    return GetLevel(true) == 100 || (m_timeBound && GetLevel(false) == 100);
  }
  int GetLevel(bool data_level = false) const;

  void SetMaxDataSize(int iMaxDataSize) { m_iMaxDataSize = iMaxDataSize; }
  void SetMaxTimeSize(double sec, bool timeBound = false)
  {
    std::unique_lock<CCriticalSection> lock(m_section);
    m_TimeSize = 1.0 / std::max(1.0, sec);
    m_timeBound = timeBound;
  }
  int GetMaxDataSize() const { return m_iMaxDataSize; }
  double GetMaxTimeSize() const
  {
    std::unique_lock<CCriticalSection> lock(m_section);
    return m_TimeSize;
  }
  bool IsInited() const { return m_bInitialized; }
  bool IsDataBased() const;

private:
  MsgQueueReturnCode Put(const std::shared_ptr<CDVDMsg>& pMsg, int priority, bool front);
  void FlushLocked(CDVDMsg::Message type, std::list<DVDMessageListItem>& removed);
  void UpdateTimeFront();
  void UpdateTimeBack();

  CEvent m_hEvent;
  mutable CCriticalSection m_section;

  std::atomic<bool> m_bAbortRequest = false;
  std::atomic<bool> m_bInitialized{false};
  bool m_drain = false;
  std::atomic<bool> m_timeBound = false;

  uint64_t m_iDataSize;
  double m_TimeFront;
  double m_TimeBack;
  double m_TimeSize;

  uint64_t m_iMaxDataSize;
  std::string m_owner;

  std::list<DVDMessageListItem> m_messages;
  std::list<DVDMessageListItem> m_prioMessages;
};

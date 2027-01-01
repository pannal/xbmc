/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DVDMessageQueue.h"

#include "cores/VideoPlayer/Interface/DemuxPacket.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "utils/log.h"

#include <algorithm>
#include <math.h>
#include <mutex>

using namespace std::chrono_literals;

CDVDMessageQueue::CDVDMessageQueue(const std::string &owner) : m_hEvent(true), m_owner(owner)
{
  m_iDataSize     = 0;

  m_TimeBack = DVD_NOPTS_VALUE;
  m_TimeFront = DVD_NOPTS_VALUE;
  m_TimeSize = 1.0 / 4.0; /* 4 seconds */
  m_iMaxDataSize = 0;
}

CDVDMessageQueue::~CDVDMessageQueue()
{
  // remove all remaining messages
  Flush(CDVDMsg::NONE);
}

void CDVDMessageQueue::Init()
{
  // Display callbacks may already be posting while the stream opens.
  std::unique_lock<CCriticalSection> lock(m_section);
  m_iDataSize = 0;
  m_bAbortRequest = false;
  m_TimeBack = DVD_NOPTS_VALUE;
  m_TimeFront = DVD_NOPTS_VALUE;
  m_drain = false;
  m_bInitialized = true;
}

void CDVDMessageQueue::Flush(CDVDMsg::Message type)
{
  // A queued stream change can own a decoder. Closing it may wait for a
  // display callback that posts to this queue, so release messages after unlock.
  std::list<DVDMessageListItem> removed;
  std::unique_lock<CCriticalSection> lock(m_section);
  FlushLocked(type, removed);
}

void CDVDMessageQueue::FlushLocked(CDVDMsg::Message type, std::list<DVDMessageListItem>& removed)
{
  const auto detach = [&](auto& messages) {
    if (type == CDVDMsg::NONE)
    {
      removed.splice(removed.end(), messages);
      return;
    }

    for (auto it = messages.begin(); it != messages.end();)
    {
      auto current = it++;
      if (current->message->IsType(type))
        removed.splice(removed.end(), messages, current);
    }
  };
  detach(m_messages);
  detach(m_prioMessages);

  if (type == CDVDMsg::DEMUXER_PACKET || type == CDVDMsg::NONE)
  {
    m_iDataSize = 0;
    m_TimeBack = DVD_NOPTS_VALUE;
    m_TimeFront = DVD_NOPTS_VALUE;
  }
}

void CDVDMessageQueue::Abort()
{
  std::unique_lock<CCriticalSection> lock(m_section);

  m_bAbortRequest = true;

  // inform waiter for abort action
  m_hEvent.Set();
}

void CDVDMessageQueue::End()
{
  // Mark the queue closed atomically with detaching its messages. As in
  // Flush(), removed must outlive the lock.
  std::list<DVDMessageListItem> removed;
  std::unique_lock<CCriticalSection> lock(m_section);

  FlushLocked(CDVDMsg::NONE, removed);

  m_bInitialized = false;
  m_bAbortRequest = false;
}

MsgQueueReturnCode CDVDMessageQueue::Put(const std::shared_ptr<CDVDMsg>& pMsg, int priority)
{
  return Put(pMsg, priority, true);
}

MsgQueueReturnCode CDVDMessageQueue::PutBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority)
{
  return Put(pMsg, priority, false);
}

bool CDVDMessageQueue::PutIfNoMessages(const std::shared_ptr<CDVDMsg>& pMsg,
                                      std::initializer_list<CDVDMsg::Message> types)
{
  std::unique_lock<CCriticalSection> lock(m_section);
  const auto blocked = [&](const auto& item) {
    return std::any_of(types.begin(), types.end(),
                       [&](CDVDMsg::Message type) { return item.message->IsType(type); });
  };
  if (m_bAbortRequest || std::any_of(m_messages.begin(), m_messages.end(), blocked) ||
      std::any_of(m_prioMessages.begin(), m_prioMessages.end(), blocked))
    return false;

  // CCriticalSection is recursive: keep the predicate and insertion serialized
  // with producers without changing normal queue ordering or priority.
  return Put(pMsg) == MSGQ_OK;
}

MsgQueueReturnCode CDVDMessageQueue::Put(const std::shared_ptr<CDVDMsg>& pMsg,
                                         int priority,
                                         bool front)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_bInitialized)
  {
    CLog::Log(LOGWARNING, "CDVDMessageQueue({})::Put MSGQ_NOT_INITIALIZED", m_owner);
    return MSGQ_NOT_INITIALIZED;
  }
  if (!pMsg)
  {
    CLog::Log(LOGFATAL, "CDVDMessageQueue({})::Put MSGQ_INVALID_MSG", m_owner);
    return MSGQ_INVALID_MSG;
  }

  if (priority > 0)
  {
    int prio = priority;
    if (!front)
      prio++;

    auto it = std::find_if(m_prioMessages.begin(), m_prioMessages.end(),
                           [prio](const DVDMessageListItem &item){
                             return prio <= item.priority;
                           });
    m_prioMessages.emplace(it, pMsg, priority);
  }
  else
  {
    if (m_messages.empty())
    {
      m_iDataSize = 0;
      m_TimeBack = DVD_NOPTS_VALUE;
      m_TimeFront = DVD_NOPTS_VALUE;
    }

    if (front)
      m_messages.emplace_front(pMsg, priority);
    else
      m_messages.emplace_back(pMsg, priority);
  }

  if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET) && priority == 0)
  {
    DemuxPacket* packet = static_cast<CDVDMsgDemuxerPacket*>(pMsg.get())->GetPacket();
    if (packet)
    {
      m_iDataSize += packet->iSize;
      if (front)
        UpdateTimeFront();
      else
        UpdateTimeBack();
    }
  }

  // inform waiter for new packet
  m_hEvent.Set();

  return MSGQ_OK;
}

MsgQueueReturnCode CDVDMessageQueue::Get(std::shared_ptr<CDVDMsg>& pMsg,
                                         std::chrono::milliseconds timeout,
                                         int& priority,
                                         int lifecyclePending)
{
  const auto start = std::chrono::steady_clock::now();
  std::unique_lock<CCriticalSection> lock(m_section);

  int ret = 0;

  if (!m_bInitialized)
  {
    CLog::Log(LOGFATAL, "CDVDMessageQueue({})::Get MSGQ_NOT_INITIALIZED", m_owner);
    return MSGQ_NOT_INITIALIZED;
  }

  while (!m_bAbortRequest)
  {
    auto* msgs = (priority > 0 || !m_prioMessages.empty()) ? &m_prioMessages : &m_messages;
    auto selected = msgs->rbegin();
    if (lifecyclePending)
    {
      // Keep packets/replay and destructive requests in their bounded queues.
      // Search both queues so an unrelated priority request cannot strand a
      // normal-priority startup/abort message needed by the pending operation.
      const auto allowed = [lifecyclePending](const auto& item) {
        if (lifecyclePending == PRIORITY_CONTROLS)
          return item.priority > 0 && !item.message->IsType(CDVDMsg::DEMUXER_PACKET);
        if (lifecyclePending == 2)
          return item.message->IsType(CDVDMsg::PLAYER_STARTED) ||
                 item.message->IsType(CDVDMsg::PLAYER_REPORT_STATE) ||
                 item.message->IsType(CDVDMsg::PLAYER_ABORT);
        return item.message->IsType(CDVDMsg::GENERAL_RESYNC) ||
               item.message->IsType(CDVDMsg::VIDEO_RESYNC_NO_PTS) ||
               item.message->IsType(CDVDMsg::GENERAL_PAUSE);
      };
      msgs = &m_prioMessages;
      selected = std::find_if(msgs->rbegin(), msgs->rend(), allowed);
      if (selected == msgs->rend() && lifecyclePending != PRIORITY_CONTROLS)
      {
        msgs = &m_messages;
        selected = std::find_if(msgs->rbegin(), msgs->rend(), allowed);
      }
    }
    if (selected != msgs->rend() &&
        (lifecyclePending || selected->priority >= priority || m_drain))
    {
      DVDMessageListItem& item(*selected);
      priority = item.priority;
      if (item.message->IsType(CDVDMsg::DEMUXER_PACKET) && item.priority == 0)
      {
        DemuxPacket* packet =
            std::static_pointer_cast<CDVDMsgDemuxerPacket>(item.message)->GetPacket();
        if (packet)
          m_iDataSize -= packet->iSize;
      }
      pMsg = std::move(item.message);
      msgs->erase(std::next(selected).base());
      UpdateTimeBack();
      ret = MSGQ_OK;
      break;
    }
    else if (timeout == 0ms)
    {
      ret = MSGQ_TIMEOUT;
      break;
    }
    else
    {
      // Ineligible producer wakeups must not renew the caller's budget. In
      // particular, the video loop must return to recheck lifecycle admission.
      const auto remaining = timeout - std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - start);
      if (remaining <= 0ms)
        return MSGQ_TIMEOUT;

      m_hEvent.Reset();
      lock.unlock();

      // wait for a new message
      if (!m_hEvent.Wait(remaining))
        return MSGQ_TIMEOUT;

      lock.lock();
    }
  }

  if (m_bAbortRequest)
    return MSGQ_ABORT;

  return (MsgQueueReturnCode)ret;
}

void CDVDMessageQueue::UpdateTimeFront()
{
  if (!m_messages.empty())
  {
    auto &item = m_messages.front();
    if (item.message->IsType(CDVDMsg::DEMUXER_PACKET))
    {
      DemuxPacket* packet =
          std::static_pointer_cast<CDVDMsgDemuxerPacket>(item.message)->GetPacket();
      if (packet)
      {
        if (packet->dts != DVD_NOPTS_VALUE)
          m_TimeFront = packet->dts;
        else if (packet->pts != DVD_NOPTS_VALUE)
          m_TimeFront = packet->pts;

        if (m_TimeBack == DVD_NOPTS_VALUE)
          m_TimeBack = m_TimeFront;
      }
    }
  }
}

void CDVDMessageQueue::UpdateTimeBack()
{
  if (!m_messages.empty())
  {
    auto &item = m_messages.back();
    if (item.message->IsType(CDVDMsg::DEMUXER_PACKET))
    {
      DemuxPacket* packet =
          std::static_pointer_cast<CDVDMsgDemuxerPacket>(item.message)->GetPacket();
      if (packet)
      {
        if (packet->dts != DVD_NOPTS_VALUE)
          m_TimeBack = packet->dts;
        else if (packet->pts != DVD_NOPTS_VALUE)
          m_TimeBack = packet->pts;

        if (m_TimeFront == DVD_NOPTS_VALUE)
          m_TimeFront = m_TimeBack;
      }
    }
  }
}

unsigned CDVDMessageQueue::GetPacketCount(CDVDMsg::Message type, const void* excluded)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_bInitialized)
    return 0;

  const auto match = [type, excluded](const auto& item)
  { return item.message->IsType(type) && item.message.get() != excluded; };
  return std::count_if(m_messages.begin(), m_messages.end(), match) +
         std::count_if(m_prioMessages.begin(), m_prioMessages.end(), match);
}

unsigned CDVDMessageQueue::GetPacketCount(CDVDMsg::Message type)
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (!m_bInitialized)
    return 0;

  unsigned count = 0;
  for (const auto &item : m_messages)
  {
    if(item.message->IsType(type))
      count++;
  }
  for (const auto &item : m_prioMessages)
  {
    if(item.message->IsType(type))
      count++;
  }

  return count;
}

void CDVDMessageQueue::WaitUntilEmpty()
{
  {
    std::unique_lock<CCriticalSection> lock(m_section);
    m_drain = true;
  }

  CLog::Log(LOGINFO, "CDVDMessageQueue({})::WaitUntilEmpty", m_owner);
  auto msg = std::make_shared<CDVDMsgGeneralSynchronize>(40s, SYNCSOURCE_ANY);
  Put(msg);
  msg->Wait(m_bAbortRequest, 0);

  {
    std::unique_lock<CCriticalSection> lock(m_section);
    m_drain = false;
  }
}

int CDVDMessageQueue::GetLevel(bool data_level) const
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (m_iDataSize > m_iMaxDataSize)
    return 100;
  if (m_iDataSize == 0)
    return 0;

  if (IsDataBased() || data_level)
  {
    return std::min((uint64_t)100, 100 * m_iDataSize / m_iMaxDataSize);
  }

  int level = std::min(100.0, ceil(100.0 * m_TimeSize * (m_TimeFront - m_TimeBack) / DVD_TIME_BASE ));

  // if we added lots of packets with NOPTS, make sure that the queue is not signalled empty
  if (level == 0 && m_iDataSize != 0)
  {
    CLog::Log(LOGDEBUG, "CDVDMessageQueue::GetLevel() - can't determine level");
    return 1;
  }

  return level;
}

int CDVDMessageQueue::GetTimeSize() const
{
  std::unique_lock<CCriticalSection> lock(m_section);

  if (IsDataBased())
    return 0;
  else
    return (int)((m_TimeFront - m_TimeBack) / DVD_TIME_BASE);
}

double CDVDMessageQueue::GetTimeSizeSeconds() const
{
  std::unique_lock<CCriticalSection> lock(m_section);
  return IsDataBased() ? 0.0 : (m_TimeFront - m_TimeBack) / DVD_TIME_BASE;
}

bool CDVDMessageQueue::IsDataBased() const
{
  return (m_TimeBack == DVD_NOPTS_VALUE  ||
          m_TimeFront == DVD_NOPTS_VALUE ||
          m_TimeFront <= m_TimeBack);
}

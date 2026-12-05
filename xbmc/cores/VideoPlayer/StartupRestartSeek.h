/*
 *  Copyright (C) 2005-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstdint>

// Tracks the one startup restart seek a display reset may queue. The restart is a plain
// time seek on the player queue, so without this bookkeeping it would count as user input:
// it could supersede a user seek queued ahead of it, or rewind behind one that ran first.
// Not thread safe; the caller serializes access, and also serializes Queue with putting
// the message on the queue so the marker and the queued message always agree.
class CStartupRestartSeek
{
public:
  enum class Take
  {
    NotRestart, // not the queued restart seek
    Run, // the restart seek, still wanted
    Drop, // the restart seek, superseded by a flush since it was queued
  };

  void Reset(const void* owner)
  {
    m_owner = owner;
    m_queued = nullptr;
    m_cancelled = false;
    ++m_generation;
  }

  // Taken when a display reset decides to restart; Queue refuses if anything that could
  // have run a seek or flush since then invalidated it.
  uint64_t Generation() const { return m_generation; }

  // The startup state the restart was decided from is gone (flush, speed change, re-arm
  // failure). A restart already queued is not affected.
  void Invalidate(const void* owner)
  {
    if (owner == m_owner)
      ++m_generation;
  }

  // Records msg as the restart seek. Refused while another restart seek is outstanding,
  // because replacing it would turn it into an apparent user seek, and when generation is
  // stale.
  bool Queue(const void* owner, const void* msg, uint64_t generation)
  {
    if (m_queued || generation != m_generation)
      return false;
    m_owner = owner;
    m_queued = msg;
    m_cancelled = false;
    return true;
  }

  // The queue rejected the message.
  void Abandon(const void* msg)
  {
    if (m_queued == msg)
    {
      m_queued = nullptr;
      m_cancelled = false;
    }
  }

  // Any flush other than the restart's own (whose marker is already taken) means another
  // seek or stream change ran after the display reset.
  void OnFlush(const void* owner)
  {
    if (owner != m_owner)
      return;
    ++m_generation;
    if (m_queued)
      m_cancelled = true;
  }

  Take TakeMsg(const void* msg)
  {
    if (!m_queued || m_queued != msg)
      return Take::NotRestart;
    const bool cancelled = m_cancelled;
    m_queued = nullptr;
    m_cancelled = false;
    return cancelled ? Take::Drop : Take::Run;
  }

  // The queued restart message, to exclude by identity when counting user seeks. Once the
  // player has popped it, it is no longer in the queue and nothing is excluded.
  const void* Excluded(const void* owner) const { return owner == m_owner ? m_queued : nullptr; }

  // A restart seek is queued and still wanted; a new display reset keeps it.
  bool HasLiveRestart(const void* owner) const
  {
    return owner == m_owner && m_queued && !m_cancelled;
  }

  bool IsQueued() const { return m_queued != nullptr; }

private:
  const void* m_owner{nullptr};
  const void* m_queued{nullptr};
  bool m_cancelled{false};
  uint64_t m_generation{0};
};
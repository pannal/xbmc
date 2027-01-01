/*
 *  Copyright (C) 2005-2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/DVDMessage.h"
#include "cores/VideoPlayer/DVDMessageQueue.h"
#include "cores/VideoPlayer/StartupRestartSeek.h"

#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{
// Mirrors the order of the VideoPlayer seek path: take the restart marker, drop a
// superseded restart, skip a seek superseded by a queued user seek, then flush.
class RestartSeekModel
{
public:
  RestartSeekModel()
  {
    m_queue.Init();
    // VideoPlayer resets the restart bookkeeping to itself when a file is opened.
    m_restart.Reset(this);
  }
  ~RestartSeekModel() { m_queue.End(); }

  unsigned int QueuedUserSeeks()
  {
    return m_queue.GetPacketCount(CDVDMsg::PLAYER_SEEK, m_restart.Excluded(this)) +
           m_queue.GetPacketCount(CDVDMsg::PLAYER_SEEK_CHAPTER);
  }

  void UserSeek(double time) { m_queue.Put(Seek(time)); }
  void UserChapter(int chapter)
  {
    m_queue.Put(std::make_shared<CDVDMsgPlayerSeekChapter>(chapter));
  }

  enum class Admit
  {
    Queued,
    Kept,
    Superseded,
    Ineligible,
    UserSeekQueued,
    Rejected,
  };

  // OnResetDisplay re-arms the startup hold in place when no restart is (kept) queued,
  // unless the startup state it read has been superseded.
  static bool RearmsHold(Admit admit)
  {
    return admit != Admit::Queued && admit != Admit::Kept && admit != Admit::Superseded;
  }

  // OnResetDisplay reads the startup state first and admits the restart later.
  uint64_t Snapshot() const { return m_restart.Generation(); }

  // Mirrors the admission order of OnResetDisplay, which runs it under the player locks.
  Admit TryAdmit(double time, uint64_t generation, bool eligible = true)
  {
    if (m_restart.HasLiveRestart(this))
      return Admit::Kept;
    if (m_restart.Generation() != generation)
      return Admit::Superseded;
    if (!eligible)
      return Admit::Ineligible;
    if (QueuedUserSeeks() > 0)
      return Admit::UserSeekQueued;
    auto msg = Seek(time);
    if (!m_restart.Queue(this, msg.get(), generation))
      return Admit::Rejected;
    if (m_queue.Put(msg) != MSGQ_OK)
    {
      m_restart.Abandon(msg.get());
      return Admit::Rejected;
    }
    return Admit::Queued;
  }

  bool DisplayReset(double time) { return TryAdmit(time, Snapshot()) == Admit::Queued; }

  // A user flush outside the seek path (stream change, FlushBuffers).
  void UserFlush() { m_restart.OnFlush(this); }
  // ClearStartupReprime: arm failure, speed change.
  void ClearStartup() { m_restart.Invalidate(this); }

  std::shared_ptr<CDVDMsg> Next()
  {
    std::shared_ptr<CDVDMsg> msg;
    if (m_queue.Get(msg, std::chrono::milliseconds(0)) != MSGQ_OK)
      return nullptr;
    return msg;
  }

  void Handle(const std::shared_ptr<CDVDMsg>& msg)
  {
    if (msg->IsType(CDVDMsg::PLAYER_SEEK_CHAPTER))
    {
      m_log.push_back("chapter");
      m_restart.OnFlush(this);
      return;
    }
    auto seek = std::static_pointer_cast<CDVDMsgPlayerSeek>(msg);
    const auto take = m_restart.TakeMsg(msg.get());
    const std::string name =
        (take == CStartupRestartSeek::Take::NotRestart ? "user " : "restart ") +
        std::to_string(static_cast<int>(seek->GetTime()));
    if (take == CStartupRestartSeek::Take::Drop)
    {
      m_log.push_back(name + " dropped");
      return;
    }
    if (QueuedUserSeeks() > 0)
    {
      m_log.push_back(name + " superseded");
      return;
    }
    m_log.push_back(name);
    m_restart.OnFlush(this);
  }

  void Drain()
  {
    while (auto msg = Next())
      Handle(msg);
  }

  const std::vector<std::string>& Log() const { return m_log; }
  bool RestartQueued() const { return m_restart.IsQueued(); }

private:
  static std::shared_ptr<CDVDMsgPlayerSeek> Seek(double time)
  {
    CDVDMsgPlayerSeek::CMode mode;
    mode.time = time;
    return std::make_shared<CDVDMsgPlayerSeek>(mode);
  }

  CDVDMessageQueue m_queue{"restart-seek-test"};
  CStartupRestartSeek m_restart;
  std::vector<std::string> m_log;
};

using Log = std::vector<std::string>;
} // namespace

TEST(TestStartupRestartSeek, RestartAloneRuns)
{
  RestartSeekModel player;
  EXPECT_TRUE(player.DisplayReset(0));
  EXPECT_EQ(0u, player.QueuedUserSeeks());
  player.Drain();
  EXPECT_EQ((Log{"restart 0"}), player.Log());
  EXPECT_FALSE(player.RestartQueued());
}

TEST(TestStartupRestartSeek, QueuedUserSeekBlocksTheRestart)
{
  RestartSeekModel player;
  player.UserSeek(60000);
  EXPECT_FALSE(player.DisplayReset(0));
  player.Drain();
  EXPECT_EQ((Log{"user 60000"}), player.Log());
}

TEST(TestStartupRestartSeek, QueuedChapterSeekBlocksTheRestart)
{
  RestartSeekModel player;
  player.UserChapter(3);
  EXPECT_FALSE(player.DisplayReset(0));
  player.Drain();
  EXPECT_EQ((Log{"chapter"}), player.Log());
}

TEST(TestStartupRestartSeek, LaterUserSeekSupersedesTheRestart)
{
  RestartSeekModel player;
  EXPECT_TRUE(player.DisplayReset(0));
  player.UserSeek(60000);
  EXPECT_EQ(1u, player.QueuedUserSeeks());
  player.Drain();
  EXPECT_EQ((Log{"restart 0 superseded", "user 60000"}), player.Log());
}

TEST(TestStartupRestartSeek, LaterChapterSeekSupersedesTheRestart)
{
  RestartSeekModel player;
  EXPECT_TRUE(player.DisplayReset(0));
  player.UserChapter(3);
  player.Drain();
  EXPECT_EQ((Log{"restart 0 superseded", "chapter"}), player.Log());
}

TEST(TestStartupRestartSeek, UserSeekInFlightIsNotSupersededAndCancelsTheRestart)
{
  RestartSeekModel player;
  player.UserSeek(60000);
  // The player has dequeued the user seek when the display reset queues the restart.
  auto inFlight = player.Next();
  ASSERT_NE(nullptr, inFlight);
  EXPECT_TRUE(player.DisplayReset(0));
  player.Handle(inFlight);
  player.Drain();
  EXPECT_EQ((Log{"user 60000", "restart 0 dropped"}), player.Log());
}

TEST(TestStartupRestartSeek, FlushBeforeTheRestartRunsDropsIt)
{
  CStartupRestartSeek restart;
  int owner = 0;
  int msg = 0;
  restart.Reset(&owner);
  ASSERT_TRUE(restart.Queue(&owner, &msg, restart.Generation()));
  restart.OnFlush(&owner);
  EXPECT_EQ(CStartupRestartSeek::Take::Drop, restart.TakeMsg(&msg));
  EXPECT_EQ(CStartupRestartSeek::Take::NotRestart, restart.TakeMsg(&msg));
}

TEST(TestStartupRestartSeek, OtherOwnersAndMessagesAreUntouched)
{
  CStartupRestartSeek restart;
  int owner = 0;
  int other = 0;
  int msg = 0;
  int userMsg = 0;
  restart.Reset(&owner);
  ASSERT_TRUE(restart.Queue(&owner, &msg, restart.Generation()));
  restart.OnFlush(&other);
  EXPECT_EQ(nullptr, restart.Excluded(&other));
  EXPECT_EQ(&msg, restart.Excluded(&owner));
  EXPECT_FALSE(restart.HasLiveRestart(&other));
  EXPECT_TRUE(restart.HasLiveRestart(&owner));
  EXPECT_EQ(CStartupRestartSeek::Take::NotRestart, restart.TakeMsg(&userMsg));
  EXPECT_EQ(CStartupRestartSeek::Take::Run, restart.TakeMsg(&msg));
}

TEST(TestStartupRestartSeek, RejectedRestartIsForgotten)
{
  CStartupRestartSeek restart;
  int owner = 0;
  int msg = 0;
  restart.Reset(&owner);
  ASSERT_TRUE(restart.Queue(&owner, &msg, restart.Generation()));
  restart.Abandon(&msg);
  EXPECT_FALSE(restart.IsQueued());
  EXPECT_EQ(nullptr, restart.Excluded(&owner));
}

TEST(TestStartupRestartSeek, UserFlushBetweenSnapshotAndEnqueueRefusesTheRestart)
{
  RestartSeekModel player;
  const uint64_t generation = player.Snapshot();
  // A user seek is queued, dequeued and flushed after the display reset read its state.
  player.UserSeek(60000);
  player.Handle(player.Next());
  EXPECT_EQ(RestartSeekModel::Admit::Superseded, player.TryAdmit(0, generation));
  player.Drain();
  EXPECT_EQ((Log{"user 60000"}), player.Log());
  EXPECT_FALSE(player.RestartQueued());
}

TEST(TestStartupRestartSeek, StreamFlushBetweenSnapshotAndEnqueueRefusesTheRestart)
{
  RestartSeekModel player;
  const uint64_t generation = player.Snapshot();
  player.UserFlush();
  EXPECT_EQ(RestartSeekModel::Admit::Superseded, player.TryAdmit(0, generation));
  EXPECT_FALSE(player.RestartQueued());
}

TEST(TestStartupRestartSeek, InvalidatedStartupStateRefusesTheRestart)
{
  CStartupRestartSeek restart;
  int owner = 0;
  int msg = 0;
  restart.Reset(&owner);
  const uint64_t generation = restart.Generation();
  restart.Invalidate(&owner);
  EXPECT_FALSE(restart.Queue(&owner, &msg, generation));
  EXPECT_FALSE(restart.IsQueued());
}

TEST(TestStartupRestartSeek, PoppedRestartIsNotSubtractedFromUserSeeks)
{
  RestartSeekModel player;
  EXPECT_TRUE(player.DisplayReset(0));
  player.UserSeek(60000);
  // The player has popped the restart but not yet taken its marker.
  auto popped = player.Next();
  ASSERT_NE(nullptr, popped);
  EXPECT_EQ(1u, player.QueuedUserSeeks());
  player.Handle(popped);
  player.Drain();
  EXPECT_EQ((Log{"restart 0 superseded", "user 60000"}), player.Log());
}

TEST(TestStartupRestartSeek, SecondDisplayResetKeepsTheQueuedRestart)
{
  RestartSeekModel player;
  EXPECT_TRUE(player.DisplayReset(0));
  EXPECT_EQ(RestartSeekModel::Admit::Kept, player.TryAdmit(5000, player.Snapshot()));
  EXPECT_EQ(0u, player.QueuedUserSeeks());
  player.Drain();
  EXPECT_EQ((Log{"restart 0"}), player.Log());
  EXPECT_FALSE(player.RestartQueued());
}

TEST(TestStartupRestartSeek, KeptRestartStillYieldsToALaterUserSeek)
{
  RestartSeekModel player;
  EXPECT_TRUE(player.DisplayReset(0));
  EXPECT_EQ(RestartSeekModel::Admit::Kept, player.TryAdmit(5000, player.Snapshot()));
  player.UserSeek(60000);
  EXPECT_EQ(1u, player.QueuedUserSeeks());
  player.Drain();
  EXPECT_EQ((Log{"restart 0 superseded", "user 60000"}), player.Log());
}

TEST(TestStartupRestartSeek, OutstandingRestartIsNeverReplaced)
{
  CStartupRestartSeek restart;
  int owner = 0;
  int first = 0;
  int second = 0;
  restart.Reset(&owner);
  ASSERT_TRUE(restart.Queue(&owner, &first, restart.Generation()));
  EXPECT_FALSE(restart.Queue(&owner, &second, restart.Generation()));
  // Cancelled but still on the queue: still not replaced, it must be taken as a restart.
  restart.OnFlush(&owner);
  EXPECT_FALSE(restart.HasLiveRestart(&owner));
  EXPECT_FALSE(restart.Queue(&owner, &second, restart.Generation()));
  EXPECT_EQ(CStartupRestartSeek::Take::NotRestart, restart.TakeMsg(&second));
  EXPECT_EQ(CStartupRestartSeek::Take::Drop, restart.TakeMsg(&first));
  EXPECT_TRUE(restart.Queue(&owner, &second, restart.Generation()));
}

TEST(TestStartupRestartSeek, IneligibleResetReArmsTheHoldInPlace)
{
  RestartSeekModel player;
  const auto admit = player.TryAdmit(0, player.Snapshot(), false);
  EXPECT_EQ(RestartSeekModel::Admit::Ineligible, admit);
  EXPECT_TRUE(RestartSeekModel::RearmsHold(admit));
  EXPECT_FALSE(player.RestartQueued());
}

TEST(TestStartupRestartSeek, ClearedStartupIsNotReArmedWhenIneligible)
{
  RestartSeekModel player;
  uint64_t generation = player.Snapshot();
  player.ClearStartup();
  auto admit = player.TryAdmit(0, generation, false);
  EXPECT_EQ(RestartSeekModel::Admit::Superseded, admit);
  EXPECT_FALSE(RestartSeekModel::RearmsHold(admit));

  generation = player.Snapshot();
  player.UserFlush();
  admit = player.TryAdmit(0, generation, false);
  EXPECT_EQ(RestartSeekModel::Admit::Superseded, admit);
  EXPECT_FALSE(RestartSeekModel::RearmsHold(admit));
  EXPECT_FALSE(player.RestartQueued());
  EXPECT_TRUE(player.Log().empty());
}

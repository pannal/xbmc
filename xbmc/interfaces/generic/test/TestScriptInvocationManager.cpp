/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "interfaces/generic/ILanguageInvocationHandler.h"
#include "interfaces/generic/ILanguageInvoker.h"
#include "interfaces/generic/LanguageInvokerThread.h"
#include "interfaces/generic/ScriptInvocationManager.h"
#include "commons/Exception.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace std::chrono_literals;

namespace
{
// Interpreters whose script has started and that weren't torn down yet
std::atomic<int> g_alive{0};
std::atomic<int> g_created{0}; // interpreters ever started
std::atomic<int> g_errors{0};
std::atomic<bool> g_block{false};
std::atomic<bool> g_blockStarted{false}; // only block scripts run by Start()
std::atomic<bool> g_throw{false};
std::atomic<int> g_entered{0}; // scripts that started running
std::mutex g_doneLock;
std::set<int> g_doneCalls;

// Stands in for CPythonInvoker. Its "interpreter" exists from the first
// execute() until onExecutionDone(), and it records any use outside that.
class CFakeInvoker : public ILanguageInvoker
{
public:
  explicit CFakeInvoker(ILanguageInvocationHandler* handler) : ILanguageInvoker(handler) {}

protected:
  bool execute(const std::string& script, const std::vector<std::string>& arguments) override
  {
    if (m_tornDown || ++m_executing != 1)
      ++g_errors;
    if (!m_started)
    {
      m_started = true;
      ++g_alive;
      ++g_created;
    }
    setState(InvokerStateRunning);
    ++g_entered;
    if (g_throw)
    {
      --m_executing;
      throw XbmcCommons::UncheckedException("script threw");
    }
    while (g_block || (g_blockStarted && arguments.at(1) == "0"))
      std::this_thread::sleep_for(1ms);
    std::this_thread::sleep_for(std::chrono::microseconds(std::rand() % 2000));
    --m_executing;
    setState(InvokerStateScriptDone);

    // like xbmcplugin.endOfDirectory(): the caller stops waiting here
    std::unique_lock<std::mutex> lock(g_doneLock);
    g_doneCalls.insert(std::stoi(arguments.at(1)));
    return true;
  }

  bool stop(bool abort) override { return true; }

  void onExecutionDone() override
  {
    if (m_executing != 0)
      ++g_errors;
    if (m_started && !m_tornDown)
      --g_alive;
    m_tornDown = true;
    ILanguageInvoker::onExecutionDone();
  }

private:
  std::atomic<int> m_executing{0};
  std::atomic<bool> m_tornDown{false};
  bool m_started{false};
};

class CFakeInvocationHandler : public ILanguageInvocationHandler
{
public:
  ILanguageInvoker* CreateInvoker() override { return new CFakeInvoker(this); }
};

// Like Kodi's, both outlive any script thread a test leaves behind
CFakeInvocationHandler g_handler;
std::atomic<int> g_nextHandle{1};

class TestScriptInvocationManager : public ::testing::Test
{
protected:
  void SetUp() override
  {
    m_dir = std::filesystem::temp_directory_path() / "kodi-test-script-invocation";
    std::filesystem::create_directories(m_dir);
    for (const char* name : {"a", "b", "c", "d", "e", "f"})
      std::ofstream(Script(name)) << "";
    g_alive = 0;
    g_created = 0;
    g_entered = 0;
    g_errors = 0;
    g_block = false;
    g_blockStarted = false;
    g_throw = false;
    {
      std::unique_lock<std::mutex> lock(g_doneLock);
      g_doneCalls.clear();
    }
    Manager().RegisterLanguageInvocationHandler(&g_handler, ".fakeinvoker");
  }

  void TearDown() override
  {
    g_block = false;
    g_blockStarted = false;
    Settle();
    Manager().StopRunningScripts();
    Settle();
    Manager().UnregisterLanguageInvocationHandler(&g_handler);
    std::filesystem::remove_all(m_dir);
  }

  static CScriptInvocationManager& Manager() { return CScriptInvocationManager::GetInstance(); }

  std::string Script(const std::string& name) const
  {
    return (m_dir / (name + ".fakeinvoker")).string();
  }

  // What CRunningScriptsHandler::RunScript() and CScriptRunner do for a plugin
  // call. Returns false if the script never ran.
  bool RunPlugin(const std::string& script, bool reuse, int* scriptId = nullptr)
  {
    const int call = m_nextCall++;
    int handle = reuse ? Manager().GetReusablePluginHandle(script) : -1;
    if (handle < 0)
      handle = g_nextHandle++;

    const int id = Manager().ExecuteAsync(script, ADDON::AddonPtr(),
                                          {script, std::to_string(call)}, reuse, handle);
    if (id < 0)
      return false;
    if (scriptId)
      *scriptId = id;

    const auto end = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < end)
    {
      {
        std::unique_lock<std::mutex> lock(g_doneLock);
        if (g_doneCalls.erase(call))
          return true;
      }
      std::this_thread::sleep_for(1ms);
    }
    return false;
  }

  // Reusing call that doesn't wait, by default without a plugin handle.
  // Returns the script id.
  int Start(const std::string& name, int handle = -1)
  {
    return Manager().ExecuteAsync(Script(name), ADDON::AddonPtr(), {Script(name), "0"}, true,
                                  handle);
  }

  // Runs reusing plugin calls in the given order, returns their script ids
  std::map<std::string, int> Keep(const std::vector<std::string>& names)
  {
    std::map<std::string, int> ids;
    for (const auto& name : names)
      EXPECT_TRUE(RunPlugin(Script(name), true, &ids[name]));
    Settle();
    return ids;
  }

  // Names of the scripts whose thread still exists. After Settle() only kept
  // threads do.
  static std::string Kept(const std::map<std::string, int>& ids)
  {
    std::string names;
    for (const auto& [name, id] : ids)
    {
      if (Manager().IsRunning(id))
        names += name;
    }
    return names;
  }

  // Plugin calls picked at random from {script, reuse} by several threads while
  // Process() runs. Returns the number of scripts that never ran.
  int CallConcurrently(const std::vector<std::pair<std::string, bool>>& calls)
  {
    std::atomic<int> lost{0};
    std::atomic<bool> stop{false};
    std::thread processor(
        [&stop]
        {
          while (!stop)
          {
            Manager().Process();
            std::this_thread::sleep_for(2ms);
          }
        });

    std::vector<std::thread> workers;
    for (int w = 0; w < 8; ++w)
      workers.emplace_back(
          [this, w, &calls, &lost]
          {
            std::mt19937 random(w);
            for (int i = 0; i < 200; ++i)
            {
              const auto& [name, reuse] = calls[random() % calls.size()];
              if (!RunPlugin(Script(name), reuse))
                ++lost;
            }
          });
    for (auto& worker : workers)
      worker.join();
    stop = true;
    processor.join();
    Settle();
    return lost;
  }

  template<typename Condition>
  static bool WaitFor(Condition condition)
  {
    const auto end = std::chrono::steady_clock::now() + 10s;
    while (!condition())
    {
      if (std::chrono::steady_clock::now() > end)
        return false;
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }

  static void Settle()
  {
    for (int i = 0; i < 50; ++i)
    {
      Manager().Process();
      std::this_thread::sleep_for(10ms);
    }
  }

  std::filesystem::path m_dir;
  std::atomic<int> m_nextCall{1};
};
} // namespace

TEST_F(TestScriptInvocationManager, SequentialCallsReuseOneInterpreter)
{
  for (int i = 0; i < 5; ++i)
  {
    EXPECT_TRUE(RunPlugin(Script("a"), true));
    Settle(); // the kept thread is idle again
  }

  EXPECT_EQ(1, g_created);
  EXPECT_EQ(1, g_alive);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, InvokerInUseIsNotRunTwice)
{
  LanguageInvokerPtr invoker(g_handler.CreateInvoker());
  ASSERT_GE(Manager().ExecuteAsync(Script("a"), invoker, ADDON::AddonPtr(), {Script("a"), "0"},
                                   true),
            0);
  Settle();

  EXPECT_LT(Manager().ExecuteAsync(Script("a"), invoker, ADDON::AddonPtr(), {Script("a"), "0"},
                                   true),
            0);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, RejectedCallDropsItsClaim)
{
  ASSERT_TRUE(RunPlugin(Script("a"), true));
  Settle();
  const int handle = Manager().GetReusablePluginHandle(Script("a"));
  ASSERT_GE(handle, 0);

  // b's script keeps its invoker busy
  g_block = true;
  LanguageInvokerPtr invoker(g_handler.CreateInvoker());
  ASSERT_GE(Manager().ExecuteAsync(Script("b"), invoker, ADDON::AddonPtr(), {Script("b"), "0"}),
            0);
  while (g_entered == 0)
    std::this_thread::sleep_for(1ms);

  EXPECT_LT(Manager().ExecuteAsync(Script("a"), invoker, ADDON::AddonPtr(), {Script("a"), "0"},
                                   true, handle),
            0);
  g_block = false;
  Settle();

  // the claim was dropped, so the kept thread can be claimed again
  const int again = Manager().GetReusablePluginHandle(Script("a"));
  EXPECT_EQ(handle, again);
  EXPECT_GE(Manager().ExecuteAsync(Script("a"), ADDON::AddonPtr(), {Script("a"), "0"}, true, again),
            0);
}

TEST_F(TestScriptInvocationManager, InvalidScriptDropsItsClaim)
{
  ASSERT_TRUE(RunPlugin(Script("a"), true));
  Settle();

  for (const std::string& script : {std::string(), Script("missing")})
  {
    const int handle = Manager().GetReusablePluginHandle(Script("a"));
    ASSERT_GE(handle, 0);
    EXPECT_LT(Manager().ExecuteAsync(script, ADDON::AddonPtr(), {script, "0"}, true, handle), 0);
  }
  EXPECT_GE(Manager().GetReusablePluginHandle(Script("a")), 0);
}

TEST_F(TestScriptInvocationManager, ThreadEndedByExceptionIsReplaced)
{
  g_throw = true;
  ASSERT_GE(Manager().ExecuteAsync(Script("a"), ADDON::AddonPtr(), {Script("a"), "0"}, true,
                                   g_nextHandle++),
            0);
  Settle();
  g_throw = false;

  // the first call replaces the ended thread, the second reuses it
  EXPECT_TRUE(RunPlugin(Script("a"), true));
  Settle();
  EXPECT_TRUE(RunPlugin(Script("a"), true));
  Settle();
  EXPECT_EQ(2, g_created);
  EXPECT_EQ(1, g_alive);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, StopAndWaitReturns)
{
  int id = -1;
  ASSERT_TRUE(RunPlugin(Script("a"), true, &id));
  Settle();

  // the kept thread's OnExit() needs the manager lock Stop() used to hold
  auto stopped = std::async(std::launch::async, [id] { return Manager().Stop(id, true); });
  EXPECT_EQ(std::future_status::ready, stopped.wait_for(5s));
  Settle();
  EXPECT_EQ(0, g_alive);
}

TEST_F(TestScriptInvocationManager, KeptHandleGoesToOneCaller)
{
  ASSERT_TRUE(RunPlugin(Script("a"), true));
  Settle();

  const int first = Manager().GetReusablePluginHandle(Script("a"));
  const int second = Manager().GetReusablePluginHandle(Script("a"));
  EXPECT_GE(first, 0);
  EXPECT_LT(second, 0);

  // let the claim be used
  EXPECT_GE(Manager().ExecuteAsync(Script("a"), ADDON::AddonPtr(), {Script("a"), "0"}, true, first),
            0);
}

TEST_F(TestScriptInvocationManager, PluginCallsReplaceThreadKeptWithoutHandle)
{
  // own invoker, reusable, no plugin handle
  LanguageInvokerPtr invoker(g_handler.CreateInvoker());
  ASSERT_GE(Manager().ExecuteAsync(Script("a"), invoker, ADDON::AddonPtr(), {Script("a"), "0"},
                                   true),
            0);
  Settle();

  EXPECT_TRUE(RunPlugin(Script("a"), true));
  EXPECT_TRUE(RunPlugin(Script("a"), true));
  Settle();
  EXPECT_EQ(1, g_alive);

  // the plugin's kept thread can be claimed again
  const int handle = Manager().GetReusablePluginHandle(Script("a"));
  EXPECT_GE(handle, 0);
  EXPECT_GE(Manager().ExecuteAsync(Script("a"), ADDON::AddonPtr(), {Script("a"), "0"}, true, handle),
            0);
}

TEST_F(TestScriptInvocationManager, CallsWithoutReuseDontRetireTheKeptInterpreter)
{
  ASSERT_TRUE(RunPlugin(Script("a"), true));
  Settle();
  for (int i = 0; i < 3; ++i)
    EXPECT_TRUE(RunPlugin(Script("c"), false));
  Settle();
  EXPECT_TRUE(RunPlugin(Script("a"), true));
  Settle();

  // a once, c three times
  EXPECT_EQ(4, g_created);
  EXPECT_EQ(1, g_alive);
}

TEST_F(TestScriptInvocationManager, ReleaseDoesNotWaitForRunningScript)
{
  g_block = true;
  std::map<std::string, int> ids;
  for (const char* name : {"a", "b", "c", "d"})
  {
    ids[name] = Start(name);
    ASSERT_GE(ids[name], 0);
  }
  const auto enteredDeadline = std::chrono::steady_clock::now() + 10s;
  while (g_entered < 4 && std::chrono::steady_clock::now() < enteredDeadline)
    std::this_thread::sleep_for(1ms);
  const bool allEntered = g_entered >= 4;

  // a fifth reusing add-on evicts the oldest kept thread while that thread's script runs
  const auto start = std::chrono::steady_clock::now();
  ids["e"] = Start("e");
  const auto elapsed = std::chrono::steady_clock::now() - start;
  const bool aStillRunning = Manager().IsRunning(ids["a"]);

  g_block = false;
  Settle();
  EXPECT_TRUE(allEntered);
  EXPECT_LT(elapsed, 1s); // a's script is still blocked
  EXPECT_TRUE(aStillRunning);
  EXPECT_EQ(4, g_alive); // b to e are kept, a was released
  EXPECT_EQ("bcde", Kept(ids));
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, FifthScriptEvictsAnIdleInterpreterBeforeABusyOne)
{
  g_blockStarted = true;
  std::map<std::string, int> ids{{"a", Start("a", g_nextHandle++)}};
  ASSERT_TRUE(WaitFor([] { return g_entered == 1; }));

  // a is the oldest, but only b to d are idle
  ids.merge(Keep({"b", "c", "d"}));
  ids.merge(Keep({"e"}));
  EXPECT_EQ("acde", Kept(ids));

  g_blockStarted = false;
  Settle();
  EXPECT_EQ("acde", Kept(ids));

  int again = -1;
  EXPECT_TRUE(RunPlugin(Script("a"), true, &again));
  EXPECT_EQ(ids["a"], again);
  EXPECT_EQ(5, g_created);
  EXPECT_EQ(4, g_alive);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, ReleaseReusableInvokersDropsAllWithoutWaiting)
{
  auto ids = Keep({"b", "c"});
  const int claimed = Manager().GetReusablePluginHandle(Script("c"));
  ASSERT_GE(claimed, 0);
  g_blockStarted = true;
  ids["a"] = Start("a", g_nextHandle++);
  EXPECT_TRUE(WaitFor([] { return g_entered == 3; }));

  auto released =
      std::async(std::launch::async, [] { Manager().ReleaseReusableInvokers(); });
  const bool returned = released.wait_for(5s) == std::future_status::ready;
  Settle();
  EXPECT_TRUE(returned); // a's script is still blocked
  EXPECT_EQ("a", Kept(ids));
  EXPECT_EQ(1, g_alive);

  g_blockStarted = false;
  Settle();
  EXPECT_EQ("", Kept(ids));
  EXPECT_EQ(0, g_alive);

  // the claim is void, but the claimed handle still works for the claiming call
  const int fresh = Start("c", claimed);
  EXPECT_GE(fresh, 0);
  EXPECT_NE(ids["c"], fresh);
  Settle();
  EXPECT_EQ(claimed, Manager().GetReusablePluginHandle(Script("c")));
  EXPECT_EQ(4, g_created);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, ReleaseReusableInvokersDuringCallsLosesNone)
{
  std::atomic<bool> stop{false};
  std::thread releaser(
      [&stop]
      {
        while (!stop)
        {
          Manager().ReleaseReusableInvokers();
          std::this_thread::sleep_for(3ms);
        }
      });
  const int lost =
      CallConcurrently({{"a", true}, {"b", true}, {"c", true}, {"d", true}, {"e", true}});
  stop = true;
  releaser.join();
  Settle();

  EXPECT_EQ(0, lost);
  EXPECT_EQ(0, g_alive);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, CallWithoutReuseLeavesTheKeptInterpreterUnclaimed)
{
  auto ids = Keep({"a"});
  const int handle = Manager().GetReusablePluginHandle(Script("a"));
  ASSERT_GE(handle, 0);
  const auto runOnce = [this](const std::string& name, int pluginHandle)
  {
    return Manager().ExecuteAsync(Script(name), ADDON::AddonPtr(), {Script(name), "0"}, false,
                                  pluginHandle);
  };
  const int once = runOnce("a", handle);
  EXPECT_GE(once, 0);
  EXPECT_NE(ids["a"], once);
  Settle();
  EXPECT_FALSE(Manager().IsRunning(once));
  EXPECT_EQ(handle, Manager().GetReusablePluginHandle(Script("a")));
  EXPECT_EQ(ids["a"], Start("a", handle));

  // the same without any plugin handle
  ids["b"] = Start("b");
  Settle();
  EXPECT_NE(ids["b"], runOnce("b", -1));
  Settle();
  EXPECT_EQ("ab", Kept(ids));
  EXPECT_EQ(4, g_created);
  EXPECT_EQ(2, g_alive);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, ThreadReportsIdleAndRetired)
{
  const std::string script = Script("a");
  CLanguageInvokerThread thread(LanguageInvokerPtr(g_handler.CreateInvoker()), &Manager(), true);
  EXPECT_FALSE(thread.IsIdle());
  EXPECT_FALSE(thread.Retired());
  EXPECT_FALSE(thread.Reuseable(script));

  // read the state all along, like Process() and plugin calls do
  std::atomic<bool> stop{false};
  std::atomic<bool> retired{false};
  std::thread reader(
      [&]
      {
        while (!stop)
        {
          if (thread.Retired())
            retired = true;
          else if (retired)
            ++g_errors; // retiring is final
          thread.Reuseable(script);
          thread.IsIdle();
          std::this_thread::yield();
        }
      });

  for (int run = 1; run <= 3; ++run)
  {
    g_block = true;
    if (run > 1)
      thread.GetInvoker()->Reset();
    EXPECT_TRUE(thread.Execute(script, {script, "0"}));
    EXPECT_TRUE(WaitFor([run] { return g_entered == run; }));
    EXPECT_FALSE(thread.IsIdle());
    EXPECT_FALSE(thread.Reuseable(script));
    g_block = false;
    EXPECT_TRUE(WaitFor([&thread] { return thread.IsIdle(); }));
    EXPECT_TRUE(thread.Reuseable(script));
    EXPECT_FALSE(thread.Reuseable(Script("b")));
    EXPECT_FALSE(thread.Retired());
  }

  thread.Release();
  EXPECT_TRUE(thread.Retired());
  EXPECT_FALSE(thread.Reuseable(script));
  EXPECT_TRUE(WaitFor([&thread] { return !thread.IsIdle(); }));
  EXPECT_TRUE(WaitFor([&retired] { return retired.load(); }));
  stop = true;
  reader.join();
  EXPECT_EQ(1, g_created);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, ScriptsUpToTheLimitKeepTheirInterpreters)
{
  for (int round = 0; round < 3; ++round)
  {
    for (const char* name : {"a", "b", "c", "d"})
      EXPECT_TRUE(RunPlugin(Script(name), true));
    Settle();
  }

  EXPECT_EQ(4, g_created);
  EXPECT_EQ(4, g_alive);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, FifthScriptEvictsTheLeastRecentlyUsed)
{
  auto ids = Keep({"a", "b", "c", "d"});

  // a is used again, which leaves b as the oldest
  int again = -1;
  EXPECT_TRUE(RunPlugin(Script("a"), true, &again));
  EXPECT_EQ(ids["a"], again);
  Settle();

  ids.merge(Keep({"e"}));
  EXPECT_EQ("acde", Kept(ids));
  EXPECT_EQ(5, g_created);
  EXPECT_EQ(4, g_alive);

  // the kept ones still serve calls, and b replaces the next oldest one, c
  EXPECT_TRUE(RunPlugin(Script("a"), true, &again));
  EXPECT_EQ(ids["a"], again);
  Settle();
  ids.erase("b");
  ids.merge(Keep({"b"}));
  EXPECT_EQ("abde", Kept(ids));
  EXPECT_EQ(6, g_created);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, StoppedInterpreterIsReplacedBeforeOthersAreEvicted)
{
  auto ids = Keep({"a", "b", "c", "d"});
  EXPECT_TRUE(Manager().Stop(ids["c"], true));

  ids.merge(Keep({"e"}));
  EXPECT_EQ("abde", Kept(ids));
  EXPECT_EQ(4, g_alive);
}

TEST_F(TestScriptInvocationManager, BurstOfOneScriptKeepsOneInterpreter)
{
  const auto ids = Keep({"b", "c", "d"});

  // a isn't kept yet, so all calls compete for the one free place
  g_block = true;
  std::atomic<int> lost{0};
  std::vector<std::thread> callers;
  for (int i = 0; i < 6; ++i)
    callers.emplace_back(
        [this, &lost]
        {
          if (!RunPlugin(Script("a"), true))
            ++lost;
        });
  const auto enteredDeadline = std::chrono::steady_clock::now() + 10s;
  while (g_entered < 3 + 6 && std::chrono::steady_clock::now() < enteredDeadline)
    std::this_thread::sleep_for(1ms);
  const bool allEntered = g_entered >= 3 + 6;
  g_block = false;
  for (auto& caller : callers)
    caller.join();
  Settle();

  EXPECT_TRUE(allEntered);
  EXPECT_EQ(0, lost);
  EXPECT_EQ("bcd", Kept(ids));
  EXPECT_EQ(3 + 6, g_created);
  EXPECT_EQ(4, g_alive); // b, c, d and one for a

  EXPECT_TRUE(RunPlugin(Script("a"), true));
  EXPECT_EQ(3 + 6, g_created);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, ClaimedInterpretersAreNotEvicted)
{
  auto ids = Keep({"a", "b", "c", "d"});
  std::map<std::string, int> handles;
  handles["a"] = Manager().GetReusablePluginHandle(Script("a"));
  ASSERT_GE(handles["a"], 0);

  // a is the oldest again, but claimed
  EXPECT_EQ(ids["b"], Keep({"b", "c", "d"})["b"]);
  ids.merge(Keep({"e"}));
  EXPECT_EQ("acde", Kept(ids));

  for (const char* name : {"c", "d", "e"})
  {
    handles[name] = Manager().GetReusablePluginHandle(Script(name));
    ASSERT_GE(handles[name], 0);
  }

  // nothing may be evicted now, so f runs once
  ids.merge(Keep({"f"}));
  EXPECT_EQ("acde", Kept(ids));
  EXPECT_EQ(4, g_alive);
  EXPECT_EQ(6, g_created);

  // every claim still gets the claimed interpreter
  for (const auto& [name, handle] : handles)
    EXPECT_EQ(ids[name], Start(name, handle));
  Settle();
  EXPECT_EQ(6, g_created);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, RejectedCallDropsOnlyItsOwnClaim)
{
  Keep({"a", "b"});
  const int a = Manager().GetReusablePluginHandle(Script("a"));
  const int b = Manager().GetReusablePluginHandle(Script("b"));
  ASSERT_GE(a, 0);
  ASSERT_GE(b, 0);

  EXPECT_LT(Manager().ExecuteAsync(Script("missing"), ADDON::AddonPtr(), {"", "0"}, true, a), 0);
  EXPECT_EQ(a, Manager().GetReusablePluginHandle(Script("a")));
  EXPECT_LT(Manager().GetReusablePluginHandle(Script("b")), 0);

  EXPECT_GE(Start("a", a), 0);
  EXPECT_GE(Start("b", b), 0);
}

TEST_F(TestScriptInvocationManager, PluginCallOnlyReplacesThreadKeptWithoutHandleOfThatScript)
{
  // a and b are kept by calls without a plugin handle, c by a plugin call
  std::map<std::string, int> ids{{"a", Start("a")}, {"b", Start("b")}};
  ids.merge(Keep({"c"}));
  ASSERT_EQ("abc", Kept(ids));

  int plugin = -1;
  EXPECT_TRUE(RunPlugin(Script("a"), true, &plugin));
  Settle();
  EXPECT_NE(ids["a"], plugin);
  EXPECT_TRUE(Manager().IsRunning(plugin));
  EXPECT_EQ("bc", Kept(ids));
  EXPECT_EQ(3, g_alive);

  // b's thread still serves the next call without a plugin handle
  EXPECT_EQ(ids["b"], Start("b"));
  Settle();
  EXPECT_EQ(4, g_created);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, UninitializeEndsAllKeptInterpreters)
{
  Keep({"a", "b", "c", "d"});
  auto done = std::async(std::launch::async, [] { Manager().Uninitialize(); });
  EXPECT_EQ(std::future_status::ready, done.wait_for(5s));
  EXPECT_EQ(0, g_alive);
  EXPECT_EQ(0, g_errors);
}

TEST_F(TestScriptInvocationManager, ConcurrentCallsNeitherShareNorLeakInterpreters)
{
  const int lost = CallConcurrently({{"a", true}, {"a", true}, {"b", true}, {"c", false}});

  EXPECT_EQ(0, lost);
  EXPECT_EQ(0, g_errors);
  EXPECT_LE(g_alive, 2); // a and b
}

TEST_F(TestScriptInvocationManager, ConcurrentCallsOfManyScriptsStayWithinTheLimit)
{
  const int lost = CallConcurrently({{"a", true},
                                     {"a", true},
                                     {"b", true},
                                     {"c", true},
                                     {"d", true},
                                     {"e", true},
                                     {"f", true},
                                     {"f", false}});

  EXPECT_EQ(0, lost);
  EXPECT_EQ(0, g_errors);
  EXPECT_EQ(4, g_alive);
}

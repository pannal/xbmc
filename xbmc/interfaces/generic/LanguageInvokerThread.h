/*
 *  Copyright (C) 2013-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "interfaces/generic/ILanguageInvoker.h"
#include "threads/Thread.h"

#include <atomic>
#include <string>
#include <vector>

class CScriptInvocationManager;

class CLanguageInvokerThread : public ILanguageInvoker, protected CThread
{
public:
  CLanguageInvokerThread(LanguageInvokerPtr invoker,
                         CScriptInvocationManager* invocationManager,
                         bool reuseable);
  ~CLanguageInvokerThread() override;

  virtual InvokerState GetState() const;

  const std::string& GetScript() const { return m_script; }
  LanguageInvokerPtr GetInvoker() const { return m_invoker; }
  bool Reuseable(const std::string& script) const;
  /*! \brief Whether the thread will run no further scripts. */
  bool Retired() const;
  /*! \brief Whether the thread has finished a script and waits for the next one. */
  bool IsIdle() const { return m_idle.load(std::memory_order_acquire); }
  virtual void Release();

protected:
  bool execute(const std::string &script, const std::vector<std::string> &arguments) override;
  bool stop(bool wait) override;

  void OnStartup() override;
  void Process() override;
  void OnExit() override;
  void OnException() override;

private:
  void OnLaunchFailed();
  LanguageInvokerPtr m_invoker;
  CScriptInvocationManager *m_invocationManager;
  std::string m_script;
  std::vector<std::string> m_args;

  mutable std::mutex m_mutex;
  std::condition_variable m_condition;
  bool m_restart = false;

  // Written under m_mutex, which execute() holds until the worker has started.
  // Atomic so that the invocation manager can read them without that wait.
  std::atomic<bool> m_idle{false};
  std::atomic<bool> m_released{false};
  std::atomic<bool> m_cancelled{false};
  std::atomic<bool> m_reusable{false};
};

/*
 *  Copyright (C) 2013-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "ScriptInvocationManager.h"

#include "interfaces/generic/ILanguageInvocationHandler.h"
#include "interfaces/generic/ILanguageInvoker.h"
#include "interfaces/generic/LanguageInvokerThread.h"
#include "utils/FileUtils.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"

#include <algorithm>
#include <cerrno>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

CScriptInvocationManager::~CScriptInvocationManager()
{
  Uninitialize();
}

CScriptInvocationManager& CScriptInvocationManager::GetInstance()
{
  static CScriptInvocationManager s_instance;
  return s_instance;
}

void CScriptInvocationManager::Process()
{
  DroppedThreads dropped;
  std::unique_lock<CCriticalSection> lock(m_critSection);
  // go through all active threads and find and remove all which are done
  std::vector<LanguageInvokerThread> tempList;
  for (LanguageInvokerThreadMap::iterator it = m_scripts.begin(); it != m_scripts.end(); )
  {
    if (it->second.done)
    {
      tempList.push_back(it->second);
      m_scripts.erase(it++);
    }
    else
      ++it;
  }

  // remove the finished scripts from the script path map as well
  for (const auto& it : tempList)
    RemoveScriptPath(it.script, it.thread->GetId());

  DropRetiredInvokers(dropped);

  // we can leave the lock now
  lock.unlock();

  // finally remove the finished threads outside of any locks in case of any
  // callbacks from the release or destruction of the CLanguageInvokerThread
  tempList.clear();
  dropped.Release();

  // let the invocation handlers do their processing
  for (auto& it : m_invocationHandlers)
    it.second->Process();
}

void CScriptInvocationManager::Uninitialize()
{
  // execute Process() once more to handle the remaining scripts, without the
  // lock because finished threads are destroyed there
  Process();

  DroppedThreads dropped;
  std::unique_lock<CCriticalSection> lock(m_critSection);

  while (!m_keptInvokers.empty())
    DropKeptInvoker(std::prev(m_keptInvokers.end()), dropped);

  // make sure all scripts are done
  std::vector<LanguageInvokerThread> tempList;
  for (const auto& script : m_scripts)
    tempList.push_back(script.second);

  m_scripts.clear();
  m_scriptPaths.clear();

  // we can leave the lock now
  lock.unlock();
  dropped.Release();

  // finally stop and remove the finished threads but we do it outside of any
  // locks in case of any callbacks from the stop or destruction logic of
  // CLanguageInvokerThread or the ILanguageInvoker implementation
  for (auto& it : tempList)
  {
    if (!it.done)
      it.thread->Stop(true);
  }
  tempList.clear();

  lock.lock();

  // uninitialize all invocation handlers and then remove them
  for (auto& it : m_invocationHandlers)
    it.second->Uninitialize();

  m_invocationHandlers.clear();
}

void CScriptInvocationManager::RegisterLanguageInvocationHandler(ILanguageInvocationHandler *invocationHandler, const std::string &extension)
{
  if (invocationHandler == NULL || extension.empty())
    return;

  std::string ext = extension;
  StringUtils::ToLower(ext);
  if (!StringUtils::StartsWithNoCase(ext, "."))
    ext = "." + ext;

  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_invocationHandlers.find(ext) != m_invocationHandlers.end())
    return;

  m_invocationHandlers.insert(std::make_pair(extension, invocationHandler));

  bool known = false;
  for (const auto& it : m_invocationHandlers)
  {
    if (it.second == invocationHandler)
    {
      known = true;
      break;
    }
  }

  // automatically initialize the invocation handler if it's a new one
  if (!known)
    invocationHandler->Initialize();
}

void CScriptInvocationManager::RegisterLanguageInvocationHandler(ILanguageInvocationHandler *invocationHandler, const std::set<std::string> &extensions)
{
  if (invocationHandler == NULL || extensions.empty())
    return;

  for (const auto& extension : extensions)
    RegisterLanguageInvocationHandler(invocationHandler, extension);
}

void CScriptInvocationManager::UnregisterLanguageInvocationHandler(ILanguageInvocationHandler *invocationHandler)
{
  if (invocationHandler == NULL)
    return;

  std::unique_lock<CCriticalSection> lock(m_critSection);
  //  get all extensions of the given language invoker
  for (std::map<std::string, ILanguageInvocationHandler*>::iterator it = m_invocationHandlers.begin(); it != m_invocationHandlers.end(); )
  {
    if (it->second == invocationHandler)
      m_invocationHandlers.erase(it++);
    else
      ++it;
  }

  // automatically uninitialize the invocation handler
  invocationHandler->Uninitialize();
}

bool CScriptInvocationManager::HasLanguageInvoker(const std::string &script) const
{
  std::string extension = URIUtils::GetExtension(script);
  StringUtils::ToLower(extension);

  std::unique_lock<CCriticalSection> lock(m_critSection);
  std::map<std::string, ILanguageInvocationHandler*>::const_iterator it = m_invocationHandlers.find(extension);
  return it != m_invocationHandlers.end() && it->second != NULL;
}

int CScriptInvocationManager::GetReusablePluginHandle(const std::string& script)
{
  DroppedThreads dropped;
  std::unique_lock<CCriticalSection> lock(m_critSection);

  // a stopped thread serves nobody, even if claimed
  DropRetiredInvokers(dropped);

  // A claimed thread is reserved for the request that got the handle; leave
  // that thread alone and let this request use a new handle and interpreter.
  const auto kept = FindKeptInvoker(script);
  if (kept == m_keptInvokers.end() || kept->claimed)
    return -1;

  if (kept->pluginHandle < 0)
  {
    // The thread was kept by a call without a plugin handle, so plugin calls
    // can't claim the thread. Drop the thread, busy or not.
    DropKeptInvoker(kept, dropped);
    return -1;
  }

  if (!kept->thread->Reuseable(script))
    return -1;

  kept->claimed = true;
  const int pluginHandle = kept->pluginHandle;
  std::rotate(kept, kept + 1, m_keptInvokers.end());
  return pluginHandle;
}

void CScriptInvocationManager::ReleaseReusableInvokers()
{
  DroppedThreads dropped;
  std::unique_lock<CCriticalSection> lock(m_critSection);
  while (!m_keptInvokers.empty())
    DropKeptInvoker(std::prev(m_keptInvokers.end()), dropped);
}

CScriptInvocationManager::KeptInvokers::iterator CScriptInvocationManager::FindKeptInvoker(
    const std::string& script)
{
  return std::find_if(m_keptInvokers.begin(), m_keptInvokers.end(),
                      [&script](const KeptInvoker& kept) { return kept.script == script; });
}

void CScriptInvocationManager::DroppedThreads::Release()
{
  for (const auto& thread : threads)
    thread->Release();
  threads.clear();
}

CScriptInvocationManager::KeptInvokers::iterator CScriptInvocationManager::DropKeptInvoker(
    KeptInvokers::iterator kept, DroppedThreads& dropped)
{
  // Release runs after m_critSection unlocks so a starting thread's mutex
  // cannot stall other manager callers.
  dropped.Push(std::move(kept->thread));
  return m_keptInvokers.erase(kept);
}

void CScriptInvocationManager::DropRetiredInvokers(DroppedThreads& dropped)
{
  for (auto kept = m_keptInvokers.begin(); kept != m_keptInvokers.end();)
  {
    if (kept->thread->Retired())
      kept = DropKeptInvoker(kept, dropped);
    else
      ++kept;
  }
}

bool CScriptInvocationManager::MakeRoomForKeptInvoker(DroppedThreads& dropped)
{
  if (m_keptInvokers.size() < MAX_REUSABLE_INVOKERS)
    return true;

  // Evicting a busy thread throws away an interpreter that is in use right now,
  // so prefer the oldest idle one
  auto oldest = std::find_if(m_keptInvokers.begin(), m_keptInvokers.end(),
                             [](const KeptInvoker& kept)
                             { return !kept.claimed && kept.thread->IsIdle(); });
  if (oldest == m_keptInvokers.end())
    oldest = std::find_if(m_keptInvokers.begin(), m_keptInvokers.end(),
                          [](const KeptInvoker& kept) { return !kept.claimed; });
  if (oldest == m_keptInvokers.end())
    return false;

  DropKeptInvoker(oldest, dropped);
  return true;
}

void CScriptInvocationManager::DropClaim(int pluginHandle)
{
  if (pluginHandle < 0)
    return;

  for (auto& kept : m_keptInvokers)
  {
    if (kept.claimed && kept.pluginHandle == pluginHandle)
      kept.claimed = false;
  }
}

CLanguageInvokerThreadPtr CScriptInvocationManager::TakeReusableThread(const std::string& script,
                                                                       int pluginHandle,
                                                                       DroppedThreads& dropped)
{
  DropRetiredInvokers(dropped);

  const auto kept = FindKeptInvoker(script);
  if (kept == m_keptInvokers.end())
    return nullptr;

  const bool ownsClaim =
      kept->claimed && pluginHandle >= 0 && pluginHandle == kept->pluginHandle;
  if (kept->claimed && !ownsClaim)
    return nullptr;

  kept->claimed = false;

  // A plugin may keep the handle it was first called with, so a kept
  // interpreter only serves plugin requests that claimed its handle.
  if ((!ownsClaim && pluginHandle >= 0) || !kept->thread->Reuseable(script))
    return nullptr;

  const CLanguageInvokerThreadPtr thread = kept->thread;
  std::rotate(kept, kept + 1, m_keptInvokers.end());
  return thread;
}

LanguageInvokerPtr CScriptInvocationManager::GetLanguageInvoker(const std::string& script)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  std::string extension = URIUtils::GetExtension(script);
  StringUtils::ToLower(extension);

  std::map<std::string, ILanguageInvocationHandler*>::const_iterator it = m_invocationHandlers.find(extension);
  if (it != m_invocationHandlers.end() && it->second != NULL)
    return LanguageInvokerPtr(it->second->CreateInvoker());

  return LanguageInvokerPtr();
}

int CScriptInvocationManager::ExecuteAsync(
    const std::string& script,
    const ADDON::AddonPtr& addon /* = ADDON::AddonPtr() */,
    const std::vector<std::string>& arguments /* = std::vector<std::string>() */,
    bool reuseable /* = false */,
    int pluginHandle /* = -1 */)
{
  if (script.empty() || !CFileUtils::Exists(script, false))
  {
    if (!script.empty())
      CLog::Log(LOGERROR, "{} - Not executing non-existing script {}", __FUNCTION__, script);
    // drop a claim taken by GetReusablePluginHandle() for this request
    std::unique_lock<CCriticalSection> lock(m_critSection);
    DropClaim(pluginHandle);
    return -1;
  }

  {
    DroppedThreads dropped;
    std::unique_lock<CCriticalSection> lock(m_critSection);

    // Choosing the kept thread and handing it the script happen under one lock,
    // so no other invocation can release the thread or take its interpreter in
    // between. Execute() only takes the thread's own mutex, which is never held
    // while a script runs.
    CLanguageInvokerThreadPtr invokerThread;
    if (reuseable)
      invokerThread = TakeReusableThread(script, pluginHandle, dropped);
    else
      DropClaim(pluginHandle);
    if (invokerThread)
    {
      CLog::Log(LOGDEBUG, "{} - Reusing LanguageInvokerThread {} for script {}", __FUNCTION__,
                invokerThread->GetId(), script);
      invokerThread->GetInvoker()->Reset();
      if (addon != NULL)
        invokerThread->SetAddon(addon);
      if (invokerThread->Execute(script, arguments))
        return invokerThread->GetId();

      // Stopped after selection. The interpreter is being torn down, run the
      // script in a new one.
      CLog::Log(LOGDEBUG, "{} - LanguageInvokerThread {} stopped before it could run script {}",
                __FUNCTION__, invokerThread->GetId(), script);
      const auto kept = FindKeptInvoker(script);
      if (kept != m_keptInvokers.end() && kept->thread == invokerThread)
        DropKeptInvoker(kept, dropped);
      DropRetiredInvokers(dropped);
    }
  }

  LanguageInvokerPtr invoker = GetLanguageInvoker(script);
  return ExecuteAsync(script, invoker, addon, arguments, reuseable, pluginHandle);
}

int CScriptInvocationManager::ExecuteAsync(
    const std::string& script,
    const LanguageInvokerPtr& languageInvoker,
    const ADDON::AddonPtr& addon /* = ADDON::AddonPtr() */,
    const std::vector<std::string>& arguments /* = std::vector<std::string>() */,
    bool reuseable /* = false */,
    int pluginHandle /* = -1 */)
{
  {
    // This request doesn't use the claimed thread, whatever happens below;
    // don't leave it reserved.
    std::unique_lock<CCriticalSection> lock(m_critSection);
    DropClaim(pluginHandle);
  }

  if (script.empty() || languageInvoker == NULL)
    return -1;

  if (!CFileUtils::Exists(script, false))
  {
    CLog::Log(LOGERROR, "{} - Not executing non-existing script {}", __FUNCTION__, script);
    return -1;
  }

  DroppedThreads dropped;
  std::unique_lock<CCriticalSection> lock(m_critSection);

  // An invoker belongs to one thread; a second thread would run or end its
  // interpreter under the first.
  for (const auto& invocation : m_scripts)
  {
    if (!invocation.second.done && invocation.second.thread->GetInvoker() == languageInvoker)
    {
      CLog::Log(LOGERROR, "{} - invoker of script {} is already in use", __FUNCTION__, script);
      return -1;
    }
  }

  DropRetiredInvokers(dropped);

  // One interpreter is kept per script. While that one is busy or claimed, a
  // new thread runs once, so a burst of calls neither churns interpreters nor
  // evicts those of other add-ons. The same goes if all kept ones are claimed.
  const bool keep = reuseable && FindKeptInvoker(script) == m_keptInvokers.end() &&
                    MakeRoomForKeptInvoker(dropped);
  CLanguageInvokerThreadPtr invokerThread =
      std::make_shared<CLanguageInvokerThread>(languageInvoker, this, keep);

  if (addon != NULL)
    invokerThread->SetAddon(addon);

  invokerThread->SetId(m_nextId++);

  if (keep)
    m_keptInvokers.push_back({invokerThread, script, pluginHandle, false});

  LanguageInvokerThread thread = {invokerThread, script, false};
  m_scripts.insert(std::make_pair(invokerThread->GetId(), thread));
  m_scriptPaths.insert(std::make_pair(script, invokerThread->GetId()));
  lock.unlock();
  dropped.Release();
  if (!invokerThread->Execute(script, arguments))
  {
    RemoveFailedInvocation(invokerThread);
    return -1;
  }

  return invokerThread->GetId();
}

void CScriptInvocationManager::RemoveFailedInvocation(const CLanguageInvokerThreadPtr& thread)
{
  DroppedThreads dropped;
  std::unique_lock<CCriticalSection> lock(m_critSection);
  const int id = thread->GetId();
  const auto invocation = m_scripts.find(id);
  if (invocation != m_scripts.end() && invocation->second.thread == thread)
  {
    const auto script = invocation->second.script;
    m_scripts.erase(invocation);
    RemoveScriptPath(script, id);
  }
  const auto kept = std::find_if(m_keptInvokers.begin(), m_keptInvokers.end(),
                                 [&thread](const KeptInvoker& entry)
                                 { return entry.thread == thread; });
  if (kept != m_keptInvokers.end())
    DropKeptInvoker(kept, dropped);
  DropRetiredInvokers(dropped);
  // The caller retains thread until after this lock is released. Destruction
  // must not run interpreter callbacks while holding the invocation lock.
}

void CScriptInvocationManager::RemoveScriptPath(const std::string& script, int id)
{
  const auto path = m_scriptPaths.find(script);
  if (path == m_scriptPaths.end() || path->second != id)
    return;

  m_scriptPaths.erase(path);
  // Another invocation of the same path may have started before this one
  // retired. Keep path-based Stop/IsRunning bound to a surviving invocation.
  for (const auto& invocation : m_scripts)
  {
    if (!invocation.second.done && invocation.second.script == script)
    {
      m_scriptPaths.emplace(script, invocation.first);
      break;
    }
  }
}

int CScriptInvocationManager::ExecuteSync(
    const std::string& script,
    const ADDON::AddonPtr& addon /* = ADDON::AddonPtr() */,
    const std::vector<std::string>& arguments /* = std::vector<std::string>() */,
    uint32_t timeoutMs /* = 0 */,
    bool waitShutdown /* = false */)
{
  if (script.empty())
    return -1;

  if (!CFileUtils::Exists(script, false))
  {
    CLog::Log(LOGERROR, "{} - Not executing non-existing script {}", __FUNCTION__, script);
    return -1;
  }

  LanguageInvokerPtr invoker = GetLanguageInvoker(script);
  return ExecuteSync(script, invoker, addon, arguments, timeoutMs, waitShutdown);
}

int CScriptInvocationManager::ExecuteSync(
    const std::string& script,
    const LanguageInvokerPtr& languageInvoker,
    const ADDON::AddonPtr& addon /* = ADDON::AddonPtr() */,
    const std::vector<std::string>& arguments /* = std::vector<std::string>() */,
    uint32_t timeoutMs /* = 0 */,
    bool waitShutdown /* = false */)
{
  int scriptId = ExecuteAsync(script, languageInvoker, addon, arguments);
  if (scriptId < 0)
    return -1;

  bool timeout = timeoutMs > 0;
  while ((!timeout || timeoutMs > 0) && IsRunning(scriptId))
  {
    unsigned int sleepMs = 100U;
    if (timeout && timeoutMs < sleepMs)
      sleepMs = timeoutMs;

    KODI::TIME::Sleep(std::chrono::milliseconds(sleepMs));

    if (timeout)
      timeoutMs -= sleepMs;
  }

  if (IsRunning(scriptId))
  {
    Stop(scriptId, waitShutdown);
    return ETIMEDOUT;
  }

  return 0;
}

bool CScriptInvocationManager::Stop(int scriptId, bool wait /* = false */)
{
  if (scriptId < 0)
    return false;

  std::unique_lock<CCriticalSection> lock(m_critSection);
  CLanguageInvokerThreadPtr invokerThread = getInvokerThread(scriptId).thread;
  if (invokerThread == NULL)
    return false;

  // Stopping with wait joins the thread, whose OnExit() takes m_critSection
  lock.unlock();
  return invokerThread->Stop(wait);
}

void CScriptInvocationManager::StopRunningScripts(bool wait /* = false */)
{
  std::vector<CLanguageInvokerThreadPtr> running;
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    for (const auto& it : m_scripts)
    {
      if (!it.second.done)
        running.push_back(it.second.thread);
    }
  }

  for (const auto& thread : running)
    thread->Stop(wait);
}

bool CScriptInvocationManager::Stop(const std::string &scriptPath, bool wait /* = false */)
{
  if (scriptPath.empty())
    return false;

  int scriptId;
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    std::map<std::string, int>::const_iterator script = m_scriptPaths.find(scriptPath);
    if (script == m_scriptPaths.end())
      return false;
    scriptId = script->second;
  }

  return Stop(scriptId, wait);
}

bool CScriptInvocationManager::IsRunning(int scriptId) const
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  LanguageInvokerThread invokerThread = getInvokerThread(scriptId);
  if (invokerThread.thread == NULL)
    return false;

  return !invokerThread.done;
}

bool CScriptInvocationManager::IsRunning(const std::string& scriptPath) const
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  auto it = m_scriptPaths.find(scriptPath);
  if (it == m_scriptPaths.end())
    return false;

  return IsRunning(it->second);
}

void CScriptInvocationManager::OnExecutionDone(int scriptId)
{
  if (scriptId < 0)
    return;

  std::unique_lock<CCriticalSection> lock(m_critSection);
  LanguageInvokerThreadMap::iterator script = m_scripts.find(scriptId);
  if (script != m_scripts.end())
    script->second.done = true;
}

CScriptInvocationManager::LanguageInvokerThread CScriptInvocationManager::getInvokerThread(int scriptId) const
{
  if (scriptId < 0)
    return LanguageInvokerThread();

  LanguageInvokerThreadMap::const_iterator script = m_scripts.find(scriptId);
  if (script == m_scripts.end())
    return LanguageInvokerThread();

  return script->second;
}

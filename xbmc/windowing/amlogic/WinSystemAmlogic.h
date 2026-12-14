/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "AMLHDMIRecovery.h"
#include "platform/linux/input/LibInputHandler.h"
#include "rendering/gles/RenderSystemGLES.h"
#include "threads/CriticalSection.h"
#include "windowing/WinSystem.h"
#include "threads/SystemClock.h"
#include "system_egl.h"
#include <EGL/fbdev_window.h>
#include "AMLDisplayReadyProbe.h"
#include "DolbyVisionAML.h"

#include <atomic>
#include <memory>
#include <chrono>
#include <optional>
#include <mutex>

class IDispResource;

class CWinSystemAmlogic : public CWinSystemBase
{
public:
  CWinSystemAmlogic();

  bool InitWindowSystem() override;
  bool DestroyWindowSystem() override;

  bool DestroyWindow() override;
  void UpdateResolutions() override;
  bool IsHDRDisplay() override;
  CHDRCapabilities GetDisplayHDRCapabilities() const override;
  float GetDisplayLatency() override;
  float GetGuiSdrPeakLuminance() const override;
  std::pair<float, float> GetGuiColourAdjustment() const override;

  bool Hide() override;
  bool Show(bool show = true) override;
  virtual void Register(IDispResource *resource);
  virtual void Unregister(IDispResource *resource);
protected:
  std::string m_framebuffer_name;
  EGLDisplay m_nativeDisplay;
  fbdev_window *m_nativeWindow;

  RENDER_STEREO_MODE m_stereo_mode;

  bool m_delayDispReset;
  XbmcThreads::EndTime<> m_dispResetTimer;
  // Black (VENC mute, no HDMI AVMUTE) held for the user's "delay after refresh
  // rate change": the sink, or an external processor fed by this box, then locks
  // onto the new rate on a black picture instead of the frozen first video frame.
  std::shared_ptr<const void> m_delayMuteOwner;
  // Optional early end of that delay: the display chain reports it shows a
  // picture again: an Epson projector over ESC/VP21, or an external
  // Application.DisplayReady JSON-RPC call (videoscreen.displayreadysource).
  std::unique_ptr<CAMLDisplayReadyProbe> m_displayReadyProbe;
  void SetDelayDispReset(bool active);
  bool DelayDispResetDone() const;

  CCriticalSection m_resourceSection;
  std::vector<IDispResource*> m_resources;
  std::unique_ptr<CLibInputHandler> m_libinput;
  CHDRCapabilities m_hdr_caps;
  mutable std::mutex m_hdrCapsMutex;
  std::mutex m_hdrRefreshMutex;
  std::atomic<bool> m_hdrRefreshPending{true};
  bool m_hdrCapsValid{false};
  std::optional<CHDRCapabilities> m_hdrLossCandidate;
  std::string m_hdrLossEDID;
  std::chrono::steady_clock::time_point m_hdrLossSince{};
  void RefreshHDRCapabilities();
  bool m_force_mode_switch;

  void PollDisplayRecovery();
  bool IsHeadlessPlaceholder(const RESOLUTION_INFO& res) const;

protected:
  // Native mode work requires the exact active display parent. The concrete
  // window owner retains pending creation and owns its public entry point.
  bool CreateNativeWindow(const std::string& name, bool fullScreen,
                          RESOLUTION_INFO& res, CAMLSession::DisplayRequest display);
  bool InitWindowSystem(CAMLSession::DisplayRequest display);
  bool RetireNativeTransactions();

private:
  friend RESOLUTION AML::HDMI::TemporaryGuiMode();
  void CheckRuntimeDisplay(bool apply);
  AML::HDMI::Recovery m_recovery;

  void SetHeadlessDesktop();
  void RecoverFromHeadless();

  std::unique_ptr<CDolbyVisionAML> m_dolbyVisionAML;
  // RES_DESKTOP is a placeholder because no sink modes could be probed.
  std::atomic<bool> m_headlessDesktop{false};
  std::atomic<bool> m_headlessRecoveryQueued{false};
  std::chrono::steady_clock::time_point m_headlessPollTime{};
  // Mode IDs from the last poll, to wait for a stable EDID.
  std::vector<std::string> m_headlessModes;
};

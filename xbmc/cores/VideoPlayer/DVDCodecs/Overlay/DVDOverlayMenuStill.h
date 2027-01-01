/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "DVDOverlay.h"

// Pictures of one terminal BD-J still share an interactive plane. The GUI
// samples it once per frame, even when no new video picture is submitted.
// Only immutable, published compositions cross the thread boundary.
class CDVDOverlayMenuStill final : public CDVDOverlay
{
public:
  CDVDOverlayMenuStill() : CDVDOverlay(DVDOVERLAY_TYPE_MENU_STILL)
  {
    SetDiscMenuOverlay(true);
    bForced = true;
  }

  void Update(const std::shared_ptr<const CDVDOverlayGroup>& group)
  {
    std::atomic_store(&m_plane->group, group);
  }

  std::shared_ptr<const CDVDOverlayGroup> Snapshot() const
  {
    return std::atomic_load(&m_plane->group);
  }

protected:
  std::shared_ptr<CDVDOverlay> CreateRenderContent() const override
  {
    return std::make_shared<CDVDOverlayMenuStill>(*this);
  }

private:
  struct Plane
  {
    std::shared_ptr<const CDVDOverlayGroup> group;
  };
  std::shared_ptr<Plane> m_plane = std::make_shared<Plane>();
};

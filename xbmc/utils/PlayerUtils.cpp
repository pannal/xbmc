/*
 *  Copyright (C) 2022 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "PlayerUtils.h"

#include "FileItem.h"
#include "application/ApplicationPlayer.h"
#include "music/MusicUtils.h"
#include "utils/Variant.h"
#include "video/VideoUtils.h"

#include <cmath>

bool CPlayerUtils::IsItemPlayable(const CFileItem& itemIn)
{
  const CFileItem item(itemIn.GetItemToPlay());

  // General
  if (item.IsParentFolder())
    return false;

  // Plugins
  if (item.IsPlugin() && item.GetProperty("isplayable").asBoolean())
    return true;

  // Music
  if (MUSIC_UTILS::IsItemPlayable(item))
    return true;

  // Movies / TV Shows / Music Videos
  if (VIDEO_UTILS::IsItemPlayable(item))
    return true;

  //! @todo add more types on demand.

  return false;
}

void CPlayerUtils::AdvanceTempoStep(std::shared_ptr<CApplicationPlayer> appPlayer,
                                    TempoStepChange change)
{
  // 0.05 steps, snapped to the 0.05 grid so float error cannot accumulate
  // (1.15f + 0.05f is not 1.2f) and a tempo set by other means (JSON-RPC,
  // PlayerControl(tempo(n))) lands on a step instead of beside it.
  const auto step = 0.05f;
  const auto snap = [step](float t) { return std::round(t / step) * step; };
  const auto currentTempo = appPlayer->GetPlayTempo();
  switch (change)
  {
    case TempoStepChange::INCREASE:
      appPlayer->SetTempo(snap(currentTempo + step));
      break;
    case TempoStepChange::DECREASE:
      appPlayer->SetTempo(snap(currentTempo - step));
      break;
  }
}

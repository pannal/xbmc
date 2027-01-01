/*
 *  Copyright (C) 2012-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "TimingConstants.h"
#include "addons/kodi-dev-kit/include/kodi/c-api/addon-instance/inputstream/demux_packet.h"

#define DMX_SPECIALID_STREAMINFO DEMUX_SPECIALID_STREAMINFO
#define DMX_SPECIALID_STREAMCHANGE DEMUX_SPECIALID_STREAMCHANGE

#ifdef __cplusplus
extern "C"
{
#endif /* __cplusplus */

  struct DemuxPacket : DEMUX_PACKET
  {
    DemuxPacket()
    {
      pData = nullptr;
      iSize = 0;
      iStreamId = -1;
      isDualStream = false;
      isELPackage = false;
      demuxerId = -1;
      iGroupId = -1;
      subtitlePlane = 0;

      pSideData = nullptr;
      iSideDataElems = 0;

      pts = DVD_NOPTS_VALUE;
      dts = DVD_NOPTS_VALUE;
      duration = 0;
      dispTime = 0;
      recoveryPoint = false;

      subtitlePlane = 0;

      cryptoInfo = nullptr;
    }

    //! @brief PTS offset correction applied to the PTS and DTS.
    double m_ptsOffsetCorrection{0};
    //! @brief Indicate package is from a Dolby Vision dual stream source.
    bool isDualStream;
    //! @brief Indicate package is from a Dolby Vision enhancement layer.
    bool isELPackage;
    // Layer identity after demux seam correction, before the player may
    // blank or shift only the base layer during continuity checks.
    double dvPairDts{DVD_NOPTS_VALUE};
    double dvPairPts{DVD_NOPTS_VALUE};
    /// @brief The 3D MVC subtitle plane
    int subtitlePlane;
    //! Byte position reported by the demuxer. Laced packets can share one position.
    int64_t filePosition{-1};
    //! Packet index for this stream at that Matroska position, or -1 if unknown.
    int64_t filePositionOrdinal{-1};
  };

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */

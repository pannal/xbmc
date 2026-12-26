/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "Texture.h"

#include "system_gl.h"

/************************************************************************/
/*    CGLTexture                                                       */
/************************************************************************/
class CGLTexture : public CTexture
{
public:
  CGLTexture(unsigned int width = 0, unsigned int height = 0, XB_FMT format = XB_FMT_A8R8G8B8);
  ~CGLTexture() override;

  void CreateTextureObject() override;
  void DestroyTextureObject() override;
  void LoadToGPU() override;
  void SyncGPU() override;
  void BindToUnit(unsigned int unit) override;
  uint64_t GetMemoryUsage() const override
  {
    return m_externalBytes ? m_externalBytes : CTexture::GetMemoryUsage();
  }

protected:
  GLuint m_texture = 0;
  std::shared_ptr<void> m_externalBacking;
  uint64_t m_externalBytes = 0; // the size of m_externalBacking
  bool m_isOglVersion3orNewer = false;
};


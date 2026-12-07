/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDInputStream.h"

#include <atomic>
#include <string>

class CDVDInputStreamFile : public CDVDInputStream
{
public:
  explicit CDVDInputStreamFile(const CFileItem& fileitem, unsigned int flags);
  ~CDVDInputStreamFile() override;
  bool Open() override;
  void Close() override;
  int Read(uint8_t* buf, int buf_size) override;
  int64_t Seek(int64_t offset, int whence) override;
  bool IsEOF() override;
  int64_t GetLength() override;
  BitstreamStats GetBitstreamStats() const override ;
  int GetBlockSize() override;
  void SetReadRate(uint32_t rate) override;
  void SetReadWaitCallback(const std::function<void()>& callback) override;
  bool GetCacheStatus(XFILE::SCacheStatus *status) override;
  void Abort() override;

  /*!
   * Set when Open() skipped the factory's redirect resolve and the real open
   * landed on an HLS playlist; the item then points at the effective URL.
   */
  bool LandedOnHls() const { return !m_hlsDynPath.empty(); }
  CFileItem GetHlsItem() const;

protected:
  XFILE::CFile* m_pFile = nullptr;
  bool m_eof = false;
  unsigned int m_flags = 0;
  std::atomic<bool> m_aborted{false};
  std::string m_hlsDynPath;
};

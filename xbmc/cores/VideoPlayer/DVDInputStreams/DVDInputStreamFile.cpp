/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DVDInputStreamFile.h"

#include "HttpStreamClassify.h"
#include "URL.h"
#include "filesystem/File.h"
#include "filesystem/IFile.h"
#include "utils/URIUtils.h"
#include "utils/log.h"

using namespace XFILE;

CDVDInputStreamFile::CDVDInputStreamFile(const CFileItem& fileitem, unsigned int flags)
  : CDVDInputStream(DVDSTREAM_TYPE_FILE, fileitem), m_flags(flags)
{
  m_pFile = NULL;
  m_eof = true;
}

CDVDInputStreamFile::~CDVDInputStreamFile()
{
  Close();
}

bool CDVDInputStreamFile::IsEOF()
{
  return !m_pFile || m_eof;
}

bool CDVDInputStreamFile::Open()
{
  if (!CDVDInputStream::Open())
    return false;

  m_pFile = new CFile();
  if (!m_pFile)
    return false;

  unsigned int flags = m_flags;

  // If this file is audio and/or video (= not a subtitle) flag to caller
  if (!m_item.IsSubtitle())
    flags |= READ_AUDIO_VIDEO;
  else
    flags |= READ_NO_BUFFER; // disable CFileStreamBuffer for subtitles

  std::string content = m_item.GetMimeType();

  if (content == "video/mp4" ||
      content == "video/x-msvideo" ||
      content == "video/avi" ||
      content == "video/x-matroska" ||
      content == "video/x-matroska-3d")
    flags |= READ_MULTI_STREAM;

  // open file in binary mode
  if (!m_pFile->Open(m_item.GetDynPath(), flags))
  {
    delete m_pFile;
    m_pFile = NULL;
    return false;
  }

  // A read that waits for data ends when the player closes the stream (Abort).
  m_aborted = false;
  std::function<bool()> aborted = [this] { return m_aborted.load(); };
  m_pFile->IoControl(IOCTRL_READ_INTERRUPT, &aborted);

  if (m_pFile->GetImplementation() && (content.empty() || content == "application/octet-stream"))
    m_content = m_pFile->GetImplementation()->GetProperty(XFILE::FILE_PROPERTY_CONTENT_TYPE);

  // The factory skips the redirect-resolve open when the HEAD lookup reported
  // a container type. If this GET was nonetheless redirected to HLS, report
  // it so the caller can reopen through the FFmpeg input, as the resolve
  // would have routed it.
  m_hlsDynPath.clear();
  if (m_item.IsInternetStream() && m_item.ContentLookup() &&
      HTTP_STREAM_CLASSIFY::IsDirectContainerMime(content))
  {
    const std::string effectiveUrl = m_pFile->GetProperty(XFILE::FILE_PROPERTY_EFFECTIVE_URL);
    if (!effectiveUrl.empty() &&
        HTTP_STREAM_CLASSIFY::IsHlsResource(
            effectiveUrl, m_pFile->GetProperty(XFILE::FILE_PROPERTY_MIME_TYPE)))
    {
      const CURL origUrl(m_item.GetDynURL());
      CURL finalUrl(effectiveUrl);
      finalUrl.SetProtocolOptions(origUrl.GetProtocolOptions());
      finalUrl.SetUserName(origUrl.GetUserName());
      finalUrl.SetPassword(origUrl.GetPassWord());
      m_hlsDynPath = finalUrl.Get();
      CLog::Log(LOGINFO, "CDVDInputStreamFile::Open - <{}> was redirected to an HLS playlist",
                CURL::GetRedacted(m_item.GetDynPath()));
    }
  }

  m_eof = false;
  return true;
}

CFileItem CDVDInputStreamFile::GetHlsItem() const
{
  CFileItem item(m_item);
  item.SetDynPath(m_hlsDynPath);
  // The HEAD reported a container type; a stale hint such as video/mp2t would
  // make the demuxer force that format on the playlist.
  item.SetMimeType("application/vnd.apple.mpegurl");
  return item;
}

// close file and reset everything
void CDVDInputStreamFile::Close()
{
  if (m_pFile)
  {
    m_pFile->Close();
    delete m_pFile;
  }

  CDVDInputStream::Close();
  m_pFile = NULL;
  m_eof = true;
}

int CDVDInputStreamFile::Read(uint8_t* buf, int buf_size)
{
  if(!m_pFile) return -1;

  ssize_t ret = m_pFile->Read(buf, buf_size);

  if (ret < 0)
    return -1; // player will retry read in case of error until playback is stopped

  /* we currently don't support non completing reads */
  if (ret == 0)
    m_eof = true;

  return (int)ret;
}

int64_t CDVDInputStreamFile::Seek(int64_t offset, int whence)
{
  if(!m_pFile) return -1;

  if(whence == SEEK_POSSIBLE)
    return m_pFile->IoControl(IOCTRL_SEEK_POSSIBLE, NULL);

  int64_t ret = m_pFile->Seek(offset, whence);

  /* if we succeed, we are not eof anymore */
  if( ret >= 0 ) m_eof = false;

  return ret;
}

int64_t CDVDInputStreamFile::GetLength()
{
  if (m_pFile)
    return m_pFile->GetLength();
  return 0;
}

bool CDVDInputStreamFile::GetCacheStatus(XFILE::SCacheStatus *status)
{
  if(m_pFile && m_pFile->IoControl(IOCTRL_CACHE_STATUS, status) >= 0)
    return true;
  else
    return false;
}

BitstreamStats CDVDInputStreamFile::GetBitstreamStats() const
{
  if (!m_pFile)
    return m_stats; // dummy return. defined in CDVDInputStream

  if(m_pFile->GetBitstreamStats())
    return *m_pFile->GetBitstreamStats();
  else
    return m_stats;
}

// Use value returned by filesystem if is > 1
// otherwise defaults to 64K
int CDVDInputStreamFile::GetBlockSize()
{
  int chunk = 0;
  if (m_pFile)
    chunk = m_pFile->GetChunkSize();

  return ((chunk > 1) ? chunk : 64 * 1024);
}

void CDVDInputStreamFile::SetReadRate(uint32_t rate)
{
  // Increase requested rate by 10%:
  uint32_t maxrate = static_cast<uint32_t>(1.1 * rate);

  if(m_pFile->IoControl(IOCTRL_CACHE_SETRATE, &maxrate) >= 0)
    CLog::Log(LOGDEBUG,
              "CDVDInputStreamFile::SetReadRate - set cache base rate to {} B/s (before read factor)",
              maxrate);
}

void CDVDInputStreamFile::Abort()
{
  m_aborted = true;
}

void CDVDInputStreamFile::SetReadWaitCallback(const std::function<void()>& callback)
{
  if (m_pFile)
  {
    auto waitCallback = callback;
    m_pFile->IoControl(IOCTRL_CACHE_SET_WAIT_CALLBACK, &waitCallback);
  }
}

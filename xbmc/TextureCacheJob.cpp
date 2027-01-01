/*
 *  Copyright (C) 2012-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "TextureCacheJob.h"

#include "FileItem.h"
#include "ServiceBroker.h"
#include "TextureCache.h"
#include "TextureDatabase.h"
#include "URL.h"
#include "addons/kodi-dev-kit/include/kodi/c-api/addon-instance/audiodecoder.h"
#include "commons/ilog.h"
#include "filesystem/File.h"
#include "filesystem/FileFactory.h"
#include "guilib/Texture.h"
#include "imagefiles/SpecialImageLoaderFactory.h"
#include "pictures/ImageBlur.h"
#include "pictures/Picture.h"
#include "settings/AdvancedSettings.h"
#include "settings/SettingsComponent.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/log.h"

#include <cstdlib>
#include <cstring>
#include <exception>
#include <utility>

#include "PlatformDefs.h"

CTextureCacheJob::CTextureCacheJob(const std::string &url, const std::string &oldHash):
  m_url(url),
  m_oldHash(oldHash),
  m_cachePath(CTextureCache::GetCacheFile(m_url))
{
}

CTextureCacheJob::~CTextureCacheJob() = default;

bool CTextureCacheJob::operator==(const CJob* job) const
{
  if (strcmp(job->GetType(),GetType()) == 0)
  {
    const CTextureCacheJob* cacheJob = dynamic_cast<const CTextureCacheJob*>(job);
    if (cacheJob && cacheJob->m_cachePath == m_cachePath)
      return true;
  }
  return false;
}

bool CTextureCacheJob::DoWork()
{
  if (ShouldCancel(0, 0))
    return false;

  // check whether we need cache the job anyway
  bool needsRecaching = false;
  std::string path(CServiceBroker::GetTextureCache()->CheckCachedImage(m_url, needsRecaching));
  if (!path.empty() && !needsRecaching)
    return false;
  const auto cache = CServiceBroker::GetTextureCache();
  if (cache->StartCacheImage(m_url, &m_fill))
  {
    // Ended here, not in the completion callback: cancelling a running job, as a skin
    // unload does, removes the callback, and the fill would stay open for good.
    try
    {
      const bool success = CacheTexture();
      cache->OnCachingComplete(success, this);
      return success;
    }
    catch (...)
    {
      cache->OnCachingComplete(false, this);
      throw;
    }
  }

  return false;
}

namespace
{
// Most PVR images use "additional_info" to signify 'ownership' of basic images for easy
// cache cleaning, rather than special generated images
bool IsPVROwnedImage(const std::string& additional_info)
{
  return additional_info == "pvrchannel_radio" || additional_info == "pvrchannel_tv" ||
         additional_info == "pvrprovider" || additional_info == "pvrrecording" ||
         StringUtils::StartsWith(additional_info, "epgtag_");
}

// DecodeImageURL can also set "additional_info" to 'flipped' for mirror images selected in
// the GUI, so is not a special generated image
bool IsControl(const std::string& additional_info)
{
  return additional_info == "flipped";
}

// An image:// owner that DecodeImageURL keeps and that CacheTexture treats as a special
// generated image
bool IsGeneratorOwner(const std::string& owner)
{
  const bool kept = owner == "music" || owner == "video" || owner == "picturefolder" ||
                    StringUtils::StartsWith(owner, "video_") ||
                    StringUtils::StartsWith(owner, "pvr") || StringUtils::StartsWith(owner, "epg");
  return kept && !IsPVROwnedImage(owner);
}

// special generated images and images served via HTTP should not be regularly checked for changes
bool ShouldCheckForChanges(const std::string& additional_info, const std::string& url)
{
  const bool isSpecialImage =
      !additional_info.empty() && !IsControl(additional_info) && !IsPVROwnedImage(additional_info);
  if (isSpecialImage)
    return false;

  const bool isHTTP =
      StringUtils::StartsWith(url, "http://") || StringUtils::StartsWith(url, "https://");
  return !isHTTP;
}
} // namespace

bool CTextureCacheJob::CacheTexture(std::unique_ptr<CTexture>* out_texture)
{
  // unwrap the URL as required
  std::string additional_info;
  unsigned int width, height, blur;
  CPictureScalingAlgorithm::Algorithm scalingAlgorithm;
  std::string image =
      DecodeImageURL(m_url, width, height, scalingAlgorithm, additional_info, blur);

  if (image.empty())
    return false;

  m_details.updateable = ShouldCheckForChanges(additional_info, image);

  if (m_details.updateable)
  {
    // generate the hash
    m_details.hash = GetImageHash(image, m_readInterrupt);
    if (m_details.hash.empty())
      return false;

    if (m_details.hash == m_oldHash)
    {
      m_details.hashRevalidated = true;
      return true;
    }
  }

  std::unique_ptr<CTexture> texture =
      LoadImage(image, width, height, additional_info, true, m_readInterrupt, blur);
  if (blur > 0 && m_readInterrupt && m_readInterrupt())
    return false;
  if (texture)
  {
    if (texture->HasAlpha())
      m_details.file = m_cachePath + ".png";
    else
      m_details.file = m_cachePath + ".jpg";

    CLog::Log(LOGDEBUG, "{} image '{}' to '{}':", m_oldHash.empty() ? "Caching" : "Recaching",
              CURL::GetRedacted(image), m_details.file);

    if (CPicture::CacheTexture(texture.get(), width, height,
                               CTextureCache::GetCachedPath(m_details.file), scalingAlgorithm))
    {
      m_details.width = width;
      m_details.height = height;
      if (out_texture) // caller wants the texture
        *out_texture = std::move(texture);
      return true;
    }
  }
  return false;
}

bool CTextureCacheJob::IsInterruptibleDownload(const std::string& image)
{
  std::string source = image;
  if (StringUtils::StartsWith(image, "image://"))
  {
    // As DecodeImageURL: flipped overrides the owner
    const CURL url(image);
    if (!url.HasOption("flipped") && IsGeneratorOwner(url.GetUserName()))
      return false;
    source = url.GetHostName();
  }
  // As CFile opens it: after path substitution, through curl, which polls the read
  // interrupt, unless a VFS add-on serves the protocol.
  const CURL url(URIUtils::SubstitutePath(source));
  const bool curl = url.IsProtocol("http") || url.IsProtocol("https") || url.IsProtocol("ftp") ||
                    url.IsProtocol("ftps") || url.IsProtocol("dav") || url.IsProtocol("davs");
  return curl && !XFILE::CFileFactory::IsVFSAddonProtocol(url);
}

bool CTextureCacheJob::ResizeTexture(const std::string &url, uint8_t* &result, size_t &result_size)
{
  result = NULL;
  result_size = 0;

  if (url.empty())
    return false;

  // unwrap the URL as required
  std::string additional_info;
  unsigned int width, height, blur;
  CPictureScalingAlgorithm::Algorithm scalingAlgorithm;
  std::string image =
      DecodeImageURL(url, width, height, scalingAlgorithm, additional_info, blur);
  if (image.empty())
    return false;

  std::unique_ptr<CTexture> texture =
      LoadImage(image, width, height, additional_info, true, {}, blur);
  if (texture == NULL)
    return false;

  bool success = CPicture::ResizeTexture(image, texture.get(), width, height, result, result_size,
                                         scalingAlgorithm);

  return success;
}

std::string CTextureCacheJob::DecodeImageURL(const std::string& url,
                                             unsigned int& width,
                                             unsigned int& height,
                                             CPictureScalingAlgorithm::Algorithm& scalingAlgorithm,
                                             std::string& additional_info,
                                             unsigned int& blur)
{
  // unwrap the URL as required
  std::string image(url);
  additional_info.clear();
  width = height = blur = 0;
  scalingAlgorithm = CPictureScalingAlgorithm::NoAlgorithm;
  if (StringUtils::StartsWith(url, "image://"))
  {
    // format is image://[type@]<url_encoded_path>?options
    CURL thumbURL(url);

    if (!CTextureCache::CanCacheImageURL(thumbURL))
      return "";
    if (thumbURL.GetUserName() == "music" || thumbURL.GetUserName() == "video" ||
        thumbURL.GetUserName() == "picturefolder")
      additional_info = thumbURL.GetUserName();
    if (StringUtils::StartsWith(thumbURL.GetUserName(), "video_") ||
        StringUtils::StartsWith(thumbURL.GetUserName(), "pvr") ||
        StringUtils::StartsWith(thumbURL.GetUserName(), "epg"))
      additional_info = thumbURL.GetUserName();

    image = thumbURL.GetHostName();

    if (thumbURL.HasOption("flipped"))
      additional_info = "flipped";

    if (thumbURL.GetOption("size") == "thumb")
      width = height = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_imageRes;
    else
    {
      if (thumbURL.HasOption("width") && StringUtils::IsInteger(thumbURL.GetOption("width")))
        width = strtol(thumbURL.GetOption("width").c_str(), NULL, 0);
      if (thumbURL.HasOption("height") && StringUtils::IsInteger(thumbURL.GetOption("height")))
        height = strtol(thumbURL.GetOption("height").c_str(), NULL, 0);
    }

    if (thumbURL.HasOption("scaling_algorithm"))
      scalingAlgorithm = CPictureScalingAlgorithm::FromString(thumbURL.GetOption("scaling_algorithm"));

    if (thumbURL.HasOption("blur"))
      blur = KODI::PICTURES::ParseBlurRadius(thumbURL.GetOption("blur"));
  }

  if (StringUtils::StartsWith(url, "chapter://"))
  {
    // workaround for chapter thumbnail paths, which don't yet conform to the image:// path.
    additional_info = "videochapter";
  }

  // Handle special case about audiodecoder addon music files, e.g. SACD
  if (StringUtils::EndsWith(URIUtils::GetExtension(image), KODI_ADDON_AUDIODECODER_TRACK_EXT))
  {
    std::string addonImageURL = URIUtils::GetDirectory(image);
    URIUtils::RemoveSlashAtEnd(addonImageURL);
    if (XFILE::CFile::Exists(addonImageURL))
      image = addonImageURL;
  }

  return image;
}

std::unique_ptr<CTexture> CTextureCacheJob::LoadImage(const std::string& image,
                                                      unsigned int width,
                                                      unsigned int height,
                                                      const std::string& additional_info,
                                                      bool requirePixels,
                                                      const std::function<bool()>& interrupt,
                                                      unsigned int blur)
{
  std::unique_ptr<CTexture> texture;
  if (!additional_info.empty())
  {
    IMAGE_FILES::CSpecialImageLoaderFactory specialImageLoader{};
    texture = specialImageLoader.Load(additional_info, image, width, height);
  }

  if (!texture)
  {
    // Probe the path CFile will open. Pass the original path to the read below so it maps once.
    CFileItem file(URIUtils::SubstitutePath(CURL(image)), false);
    file.FillInMimeType(true, interrupt);
    // A stopped lookup leaves an unknown type; never go on to the download.
    if (interrupt && interrupt())
      return NULL;
    if (!(file.IsPicture() && !(file.IsZIP() || file.IsRAR() || file.IsCBR() || file.IsCBZ())) &&
        !StringUtils::StartsWithNoCase(file.GetMimeType(), "image/") &&
        !StringUtils::EqualsNoCase(file.GetMimeType(),
                                   "application/octet-stream")) // ignore non-pictures
      return NULL;

    texture =
        CTexture::LoadFromFile(image, width, height, requirePixels, file.GetMimeType(), interrupt);
    if (!texture)
      return NULL;

    // EXIF bits are interpreted as: <flipXY><flipY*flipX><flipX>
    // where to undo the operation we apply them in reverse order <flipX>*<flipY*flipX>*<flipXY>
    // When flipped we have an additional <flipX> on the left, which is equivalent to toggling the last bit
    if (additional_info == "flipped")
      texture->SetOrientation(texture->GetOrientation() ^ 1);
  }

  if (blur > 0)
  {
    // A padded pitch alone doesn't establish the pixel format. Never publish
    // the sharp source or a partially filtered image under a blur URL.
    if ((interrupt && interrupt()) || !texture->EnsureBGRA())
      return nullptr;

    const unsigned int effective = KODI::PICTURES::EffectiveBlurRadius(
        blur, texture->GetWidth(), texture->GetHeight(), width, height);
    if (!KODI::PICTURES::BlurBGRA(texture->GetPixels(), texture->GetWidth(), texture->GetHeight(),
                                  texture->GetPitch(), effective, interrupt))
      return nullptr;
    texture->ClampToEdge();
  }

  return texture;
}

std::string CTextureCacheJob::GetImageHash(const std::string& url,
                                           const std::function<bool()>& interrupt)
{
  // silently ignore - we cannot stat these
  // in the case of upnp thumbs are/should be provided when filling the directory list, there's no reason to stat all object ids
  if (URIUtils::IsProtocol(url, "addons") || URIUtils::IsProtocol(url, "plugin") ||
      URIUtils::IsProtocol(url, "upnp"))
    return "";

  struct __stat64 st;
  if (XFILE::CFile::Stat(CURL(url), &st, interrupt) == 0)
  {
    int64_t time = st.st_mtime;
    if (!time)
      time = st.st_ctime;
    if (time || st.st_size)
      return StringUtils::Format("d{}s{}", time, st.st_size);

    // the image exists but we couldn't determine the mtime/ctime and/or size
    // so set an obviously bad hash
    return "BADHASH";
  }

  CLog::Log(LOGDEBUG, "{} - unable to stat url {}", __FUNCTION__, CURL::GetRedacted(url));
  return "";
}

CTextureUseCountJob::CTextureUseCountJob(const std::vector<CTextureDetails> &textures) : m_textures(textures)
{
}

bool CTextureUseCountJob::operator==(const CJob* job) const
{
  if (strcmp(job->GetType(),GetType()) == 0)
  {
    const CTextureUseCountJob* useJob = dynamic_cast<const CTextureUseCountJob*>(job);
    if (useJob && useJob->m_textures == m_textures)
      return true;
  }
  return false;
}

bool CTextureUseCountJob::DoWork()
{
  CTextureDatabase db;
  if (db.Open())
  {
    db.BeginTransaction();
    for (std::vector<CTextureDetails>::const_iterator i = m_textures.begin(); i != m_textures.end(); ++i)
      db.IncrementUseCount(*i);
    db.CommitTransaction();
  }
  return true;
}

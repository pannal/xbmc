/*
 *  Copyright (C) 2012-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "pictures/PictureScalingAlgorithm.h"
#include "utils/Job.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <stdint.h>
#include <string>
#include <vector>

class CTexture;

/*!
 \ingroup textures
 \brief Simple class for passing texture detail around
 */
class CTextureDetails
{
public:
  bool operator==(const CTextureDetails &right) const
  {
    return (id    == right.id    &&
            file  == right.file  &&
            width == right.width );
  };

  int id{-1};
  std::string file;
  std::string hash;
  unsigned int width{0};
  unsigned int height{0};
  bool updateable{false};
  bool hashRevalidated{false};
};

/*!
 \ingroup textures
 \brief Job class for caching textures

 Handles loading and caching of textures.
 */
class CTextureCacheJob : public CJob
{
public:
  CTextureCacheJob(const std::string &url, const std::string &oldHash = "");
  ~CTextureCacheJob() override;

  const char* GetType() const override { return kJobTypeCacheImage; }
  bool operator==(const CJob *job) const override;
  bool DoWork() override;

  /*! \brief retrieve a hash for the given image
   Combines the size, ctime and mtime of the image file into a "unique" hash
   \param url location of the image
   \return a hash string for this image
   */
  bool CacheTexture(std::unique_ptr<CTexture>* texture = nullptr);

  static bool ResizeTexture(const std::string &url, uint8_t* &result, size_t &result_size);

  /*! \brief Whether loading the image is a download that a read interrupt can stop: a
   plain read over HTTP(S), FTP(S) or WebDAV after path substitution, also inside image://
   (with a transform, flipped, or a PVR owner). Not an image generated from a file, such as a
   video thumbnail, or one read through a backend that ignores the interrupt, such as a VFS
   add-on.
   */
  static bool IsInterruptibleDownload(const std::string& image);

  std::string m_url;
  std::string m_oldHash;
  CTextureDetails m_details;
  // Set by a caller that may give up: CacheTexture then stops reading the image
  // when it returns true, and caches nothing.
  std::function<bool()> m_readInterrupt;
  // The texture cache's fill this job runs, 0 if another request was filling the image.
  uint64_t m_fill{0};
private:
  /*! \brief retrieve a hash for the given image
   Combines the size, ctime and mtime of the image file into a "unique" hash
   \param url location of the image
   \return a hash string for this image
   */
  // interrupt: if set and it returns true, the lookup stops and gives no hash
  static std::string GetImageHash(const std::string& url,
                                  const std::function<bool()>& interrupt = {});

  /*! \brief Decode an image URL to the underlying image, width, height, orientation and blur
   \param url wrapped URL of the image
   \param width width derived from URL
   \param height height derived from URL
   \param scalingAlgorithm scaling algorithm derived from URL
   \param additional_info additional information, such as "flipped" to flip horizontally
   \param blur optional Gaussian-approximating blur radius derived from URL (0 for none)
   \return URL of the underlying image file.
   */
  static std::string DecodeImageURL(const std::string& url,
                                    unsigned int& width,
                                    unsigned int& height,
                                    CPictureScalingAlgorithm::Algorithm& scalingAlgorithm,
                                    std::string& additional_info,
                                    unsigned int& blur);

  /*! \brief Load an image at a given target size and orientation.

   Doesn't necessarily load the image at the desired size - the loader *may* decide to load it slightly larger
   or smaller than the desired size for speed reasons.

   \param image the URL of the image file.
   \param width the desired maximum width.
   \param height the desired maximum height.
   \param additional_info extra info for loading, such as whether to flip horizontally.
   \param requirePixels whether the caller needs CPU pixel access.
   \param interrupt if set and it returns true, reading the image file stops and the load fails.
   \param blur optional blur radius in pixels (0 for no blur).
   \return a pointer to a CTexture object, NULL if failed.
   */
  static std::unique_ptr<CTexture> LoadImage(const std::string& image,
                                             unsigned int width,
                                             unsigned int height,
                                             const std::string& additional_info,
                                             bool requirePixels = false,
                                             const std::function<bool()>& interrupt = {},
                                             unsigned int blur = 0);

  std::string    m_cachePath;
};

/* \brief Job class for storing the use count of textures
 */
class CTextureUseCountJob : public CJob
{
public:
  explicit CTextureUseCountJob(const std::vector<CTextureDetails> &textures);

  const char* GetType() const override { return "usecount"; }
  bool operator==(const CJob *job) const override;
  bool DoWork() override;

private:
  std::vector<CTextureDetails> m_textures;
};

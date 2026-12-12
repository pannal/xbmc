/*
 *  Copyright (C) 2012-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "FileItem.h"
#include "ThumbLoader.h"

#include <functional>
#include <map>
#include <vector>

class CJobQueue;
class CStreamDetails;
class CVideoDatabase;
class EmbeddedArt;

using ArtMap = std::map<std::string, std::string>;
using ArtCache = std::map<std::pair<MediaType, int>, ArtMap>;

class CVideoThumbLoader : public CThumbLoader
{
public:
  CVideoThumbLoader();
  ~CVideoThumbLoader() override;

  void OnLoaderStart() override;
  void OnLoaderFinish() override;

  bool LoadItem(CFileItem* pItem) override;
  //! Load art and cached flags now, deferring file probes until playback has stopped.
  void LoadItemForPlayback(CFileItem& item, CJobQueue& jobs);
  bool LoadItemCached(CFileItem* pItem) override;
  bool LoadItemLookup(CFileItem* pItem) override;

  /*! \brief Fill the thumb of a video item
   First uses a cached thumb from a previous run, then checks for a local thumb
   and caches it for the next run
   \param item the CFileItem object to fill
   \return true if we fill the thumb, false otherwise
   */
  virtual bool FillThumb(CFileItem &item);

  /*! \brief Find a particular art type for a given item, optionally checking at the folder level
   \param item the CFileItem to search.
   \param type the type of art to look for.
   \param checkFolder whether to also check the folder level for files. Defaults to false.
   \return the art file (if found), else empty.
   */
  static std::string GetLocalArt(const CFileItem &item, const std::string &type, bool checkFolder = false);

  /*! \brief return the available art types for a given media type
   \param type the type of media.
   \return a vector of art types.
   \sa GetLocalArt
   */
  static std::vector<std::string> GetArtTypes(const std::string &type);

  static bool IsValidArtType(const std::string& potentialArtType);

  static bool IsArtTypeInWhitelist(const std::string& artType, const std::vector<std::string>& whitelist, bool exact);

  /*! \brief helper function to retrieve a thumb URL for embedded video thumbs
   \param item a video CFileItem.
   \return a URL for the embedded thumb.
   */
  static std::string GetEmbeddedThumbURL(const CFileItem &item);

  /*! \brief helper function to fill the art for a video library item
   \param item a video CFileItem
   \return true if we fill art, false otherwise
   */
 bool FillLibraryArt(CFileItem &item) override;

protected:
  bool NeedsLoaderBatch(const CFileItem& item) const override;
  void OnLoaderBatch(std::vector<CFileItemPtr>::const_iterator begin,
                     std::vector<CFileItemPtr>::const_iterator end) override;

  /*! \brief Fill the library art of many items with one query.
   Gives movies, movie sets, TV shows, seasons, episodes and music videos the same art as
   FillLibraryArt(CFileItem&): their own and that of their show, season or set. Leaves other
   items, and all items if the query fails, to FillLibraryArt(CFileItem&). Marks filled items
   "libraryartfilled".
   \param items the items to fill, a batch at most so that the query stays short
   \param db an open video database
   */
  static void FillLibraryArt(const std::vector<std::shared_ptr<CFileItem>>& items,
                             CVideoDatabase& db);

  CVideoDatabase *m_videoDatabase;
  ArtCache m_artCache;

  /*! \brief Tries to detect missing data/info from a file and adds those
   \param item The CFileItem to process
   \return void
   */
  void DetectAndAddMissingItemData(CFileItem &item);

  const ArtMap& GetArtFromCache(const std::string &mediaType, const int id);

  /*! \brief Append the art FillLibraryArt() takes from an item's TV show, season or movie set.
   \param item the item, with its own library art appended
   \param getArt the art of a (media type, id), empty if it has none
   */
  static void AppendParentArt(
      CFileItem& item, const std::function<const ArtMap&(const MediaType&, int)>& getArt);

private:
  bool LoadItemLookup(CFileItem* pItem, CJobQueue* jobs);
};

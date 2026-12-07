/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <string_view>

namespace HTTP_STREAM_CLASSIFY
{

inline bool EqualsNoCase(std::string_view a, std::string_view b)
{
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
           return std::tolower(static_cast<unsigned char>(x)) ==
                  std::tolower(static_cast<unsigned char>(y));
         });
}

// Media type without parameters ("video/mp4; codecs=..." -> "video/mp4").
inline std::string_view BareMime(std::string_view mime)
{
  mime = mime.substr(0, mime.find(';'));
  while (!mime.empty() && std::isspace(static_cast<unsigned char>(mime.front())))
    mime.remove_prefix(1);
  while (!mime.empty() && std::isspace(static_cast<unsigned char>(mime.back())))
    mime.remove_suffix(1);
  return mime;
}

/*!
 * A single-resource container type, as opposed to a playlist, manifest or
 * unknown type. The player's mime lookup is a HEAD that follows redirects, so
 * such a type describes the resource the real open will read.
 */
inline bool IsDirectContainerMime(std::string_view mime)
{
  static constexpr std::array<std::string_view, 11> types = {
      "video/x-matroska", "video/x-matroska-3d", "video/webm",      "video/mp4",
      "video/quicktime",  "video/x-msvideo",     "video/avi",       "video/mp2t",
      "video/mpeg",       "video/x-m4v",         "video/vnd.dlna.mpeg-tts"};
  const std::string_view bare = BareMime(mime);
  return std::any_of(types.begin(), types.end(),
                     [bare](std::string_view type) { return EqualsNoCase(bare, type); });
}

inline bool IsHlsMime(std::string_view mime)
{
  const std::string_view bare = BareMime(mime);
  return EqualsNoCase(bare, "application/vnd.apple.mpegurl") ||
         EqualsNoCase(bare, "application/x-mpegurl");
}

// URL path ends in .m3u8, ignoring query, fragment and Kodi protocol options.
inline bool HasHlsExtension(std::string_view url)
{
  url = url.substr(0, url.find_first_of("?#|"));
  constexpr std::string_view ext = ".m3u8";
  return url.size() >= ext.size() && EqualsNoCase(url.substr(url.size() - ext.size()), ext);
}

/*!
 * Whether an open that skipped the redirect resolve actually landed on an HLS
 * playlist (the GET was redirected differently from the HEAD, or the server
 * answered HEAD with a container type), given the effective URL and the
 * content type of the GET response.
 */
inline bool IsHlsResource(std::string_view effectiveUrl, std::string_view mime)
{
  return HasHlsExtension(effectiveUrl) || IsHlsMime(mime);
}

} // namespace HTTP_STREAM_CLASSIFY

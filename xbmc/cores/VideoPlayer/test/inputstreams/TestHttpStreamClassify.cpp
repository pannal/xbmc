/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/DVDInputStreams/HttpStreamClassify.h"

#include <gtest/gtest.h>

using namespace HTTP_STREAM_CLASSIFY;

TEST(TestHttpStreamClassify, DirectContainerMimeIgnoresCaseAndParameters)
{
  EXPECT_TRUE(IsDirectContainerMime("video/x-matroska"));
  EXPECT_TRUE(IsDirectContainerMime("Video/MP4"));
  EXPECT_TRUE(IsDirectContainerMime(" video/mp2t ; charset=binary"));
  EXPECT_TRUE(IsDirectContainerMime("video/vnd.dlna.mpeg-tts"));
}

TEST(TestHttpStreamClassify, NonContainerMimeKeepsTheResolve)
{
  EXPECT_FALSE(IsDirectContainerMime(""));
  EXPECT_FALSE(IsDirectContainerMime("application/octet-stream"));
  EXPECT_FALSE(IsDirectContainerMime("application/vnd.apple.mpegurl"));
  EXPECT_FALSE(IsDirectContainerMime("audio/x-mpegurl"));
  EXPECT_FALSE(IsDirectContainerMime("video/x-ms-asf"));
  EXPECT_FALSE(IsDirectContainerMime("video/mp4x"));
}

TEST(TestHttpStreamClassify, HlsExtensionIgnoresQueryFragmentAndOptions)
{
  EXPECT_TRUE(HasHlsExtension("https://cdn.example/live/index.m3u8"));
  EXPECT_TRUE(HasHlsExtension("https://cdn.example/live/INDEX.M3U8?token=a.mkv"));
  EXPECT_TRUE(HasHlsExtension("https://cdn.example/a.m3u8#t=10"));
  EXPECT_TRUE(HasHlsExtension("https://cdn.example/a.m3u8|User-Agent=x"));
  EXPECT_FALSE(HasHlsExtension("https://cdn.example/movie.mkv?list=a.m3u8"));
  EXPECT_FALSE(HasHlsExtension("https://cdn.example/m3u8"));
  EXPECT_FALSE(HasHlsExtension(""));
}

TEST(TestHttpStreamClassify, GetRedirectedToHlsAfterContainerHead)
{
  // HEAD said video/mp4, but the GET landed on a playlist.
  EXPECT_TRUE(IsHlsResource("https://cdn.example/hls/master.m3u8", "video/mp4"));
  EXPECT_TRUE(IsHlsResource("https://cdn.example/play?id=1", "application/x-mpegURL"));
  EXPECT_TRUE(IsHlsResource("https://cdn.example/play?id=1",
                            "Application/Vnd.Apple.MpegURL; charset=utf-8"));
  EXPECT_FALSE(IsHlsResource("https://cdn.example/movie.mkv", "video/x-matroska"));
  EXPECT_FALSE(IsHlsResource("https://cdn.example/play?id=1", ""));
}

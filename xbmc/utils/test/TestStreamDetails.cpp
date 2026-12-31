/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "utils/StreamDetails.h"

#include <gtest/gtest.h>

TEST(TestStreamDetails, General)
{
  CStreamDetails a;
  CStreamDetailVideo *video = new CStreamDetailVideo();
  CStreamDetailAudio *audio = new CStreamDetailAudio();
  CStreamDetailSubtitle *subtitle = new CStreamDetailSubtitle();

  video->m_iWidth = 1920;
  video->m_iHeight = 1080;
  video->m_fAspect = 2.39f;
  video->m_iDuration = 30;
  video->m_strCodec = "h264";
  video->m_strStereoMode = "left_right";
  video->m_strLanguage = "eng";

  audio->m_iChannels = 2;
  audio->m_strCodec = "aac";
  audio->m_strLanguage = "eng";

  subtitle->m_strLanguage = "eng";

  a.AddStream(video);
  a.AddStream(audio);

  EXPECT_TRUE(a.HasItems());

  EXPECT_EQ(1, a.GetStreamCount(CStreamDetail::VIDEO));
  EXPECT_EQ(1, a.GetVideoStreamCount());
  EXPECT_STREQ("", a.GetVideoCodec().c_str());
  EXPECT_EQ(0.0f, a.GetVideoAspect());
  EXPECT_EQ(0, a.GetVideoWidth());
  EXPECT_EQ(0, a.GetVideoHeight());
  EXPECT_EQ(0, a.GetVideoDuration());
  EXPECT_STREQ("", a.GetStereoMode().c_str());

  EXPECT_EQ(1, a.GetStreamCount(CStreamDetail::AUDIO));
  EXPECT_EQ(1, a.GetAudioStreamCount());

  EXPECT_EQ(0, a.GetStreamCount(CStreamDetail::SUBTITLE));
  EXPECT_EQ(0, a.GetSubtitleStreamCount());

  a.AddStream(subtitle);
  EXPECT_EQ(1, a.GetStreamCount(CStreamDetail::SUBTITLE));
  EXPECT_EQ(1, a.GetSubtitleStreamCount());

  a.DetermineBestStreams();
  EXPECT_STREQ("h264", a.GetVideoCodec().c_str());
  EXPECT_EQ(2.39f, a.GetVideoAspect());
  EXPECT_EQ(1920, a.GetVideoWidth());
  EXPECT_EQ(1080, a.GetVideoHeight());
  EXPECT_EQ(30, a.GetVideoDuration());
  EXPECT_STREQ("left_right", a.GetStereoMode().c_str());
}

TEST(TestStreamDetails, AudioLayout)
{
  AudioStreamInfo info;
  info.channels = 6;
  info.codecName = "dtshd_ma";
  info.channelLayout = "6.0";
  CStreamDetails details;
  auto* stereo = new CStreamDetailAudio();
  stereo->m_iChannels = 2;
  stereo->m_strLayout = "2.0";
  details.AddStream(stereo);
  details.AddStream(new CStreamDetailAudio(info));
  details.DetermineBestStreams();
  EXPECT_EQ("6.0", details.GetAudioLayout());
  EXPECT_EQ("2.0", details.GetAudioLayout(1));
  EXPECT_EQ("6.0", details.GetAudioLayout(2));
  EXPECT_EQ("", details.GetAudioLayout(3));

  // Details stored before the layout was known differ, so that they are written again.
  CStreamDetails stored = details;
  EXPECT_TRUE(stored == details);
  stereo->m_strLayout.clear();
  EXPECT_FALSE(stored == details);
}

namespace
{
class TestDiscHdrType : public testing::Test
{
protected:
  void SetUp() override
  {
    base->m_strCodec = layer->m_strCodec = "hevc";
    base->m_iWidth = 3840;
    base->m_iHeight = 2160;
    base->m_strHdrType = "hdr10";
    layer->m_iWidth = 1920;
    layer->m_iHeight = 1080;
    layer->m_strHdrType = "dolbyvision";
    details.AddStream(base);
    details.AddStream(new CStreamDetailAudio());
    details.AddStream(layer);
    details.DetermineBestStreams();
  }

  CStreamDetails details;
  CStreamDetailVideo* base = new CStreamDetailVideo();
  CStreamDetailVideo* layer = new CStreamDetailVideo();
};
} // namespace

TEST_F(TestDiscHdrType, DiscBadgePreservesStreamMetadata)
{
  // pannal/CoreELEC#172. Emby supplies both video rows but no DV profile.
  EXPECT_EQ("dolbyvision", details.GetVideoHdrTypeForFile("smb://server/movies/Movie.ISO"));
  EXPECT_EQ("dolbyvision", details.GetVideoHdrTypeForFile("/movie/BDMV/index.bdmv"));
  EXPECT_EQ("hdr10", details.GetVideoHdrType());
  EXPECT_EQ("hdr10", details.GetVideoHdrType(1));
  EXPECT_EQ("dolbyvision", details.GetVideoHdrType(2));
  EXPECT_TRUE(details.GetVideoDvProfile().empty());
  EXPECT_TRUE(details.GetVideoHdrTypeAlt().empty());
  EXPECT_EQ(3840, details.GetVideoWidth());
  EXPECT_EQ(2160, details.GetVideoHeight());

  CStreamDetails reversed;
  reversed.AddStream(new CStreamDetailVideo(*layer));
  reversed.AddStream(new CStreamDetailVideo(*base));
  reversed.DetermineBestStreams();
  EXPECT_EQ("dolbyvision", reversed.GetVideoHdrTypeForFile("Movie.iso"));
  EXPECT_EQ("hdr10", reversed.GetVideoHdrType(2));
  EXPECT_EQ(3840, reversed.GetVideoWidth());
}

TEST_F(TestDiscHdrType, IndependentVideoTracks)
{
  for (const auto* path : {"Movie.mkv", "Movie.mp4", "Movie.m2ts", "Movie.strm", "",
                           "Movie.iso.mkv", "plugin://video/movie.iso", "videodb://movies/a.iso",
                           "stack://Movie.mkv , Other.iso", "multipath://Movie.iso"})
  {
    EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile(path)) << path;
  }
  layer->m_strDvProfile = "7.6 FEL";
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.mkv"));
  EXPECT_EQ("dolbyvision", details.GetVideoHdrTypeForFile("Movie.iso"));
  details.AddStream(new CStreamDetailVideo(*layer));
  details.DetermineBestStreams();
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso"));
}

TEST_F(TestDiscHdrType, ConflictingDiscMetadata)
{
  base->m_strHdrTypeAlt = "hlg";
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso"));
  base->m_strHdrTypeAlt.clear();
  layer->m_strHdrTypeAlt = "hdr10plus";
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso"));
  layer->m_strHdrTypeAlt.clear();
  base->m_fAspect = 2.39f;
  layer->m_fAspect = 1.78f;
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso"));
  base->m_fAspect = 1.78f;
  layer->m_strStereoMode = "left_right";
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso"));
  layer->m_strStereoMode.clear();
  for (const auto* profile : {"5.0", "8.1", "7.60", "7.6 unknown"})
  {
    layer->m_strDvProfile = profile;
    EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso")) << profile;
  }
  layer->m_strDvProfile.clear();
  layer->m_strCodec = "av1";
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso"));
  layer->m_strCodec = "hevc";
  layer->m_iHeight = 800;
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso"));
  layer->m_iHeight = 1080;
  base->m_iDuration = 6500;
  layer->m_iDuration = 300;
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso"));
  layer->m_iDuration = 6500;
  base->m_strLanguage = "eng";
  layer->m_strLanguage = "fra";
  EXPECT_EQ("hdr10", details.GetVideoHdrTypeForFile("Movie.iso"));
  layer->m_strLanguage = "eng";
  EXPECT_EQ("dolbyvision", details.GetVideoHdrTypeForFile("Movie.iso"));
  base->m_strHdrType = "hdr10plus";
  EXPECT_EQ("hdr10plus", details.GetVideoHdrTypeForFile("Movie.iso"));
}

TEST(TestStreamDetails, VideoDimsToResolutionDescription)
{
  EXPECT_STREQ("1080",
               CStreamDetails::VideoDimsToResolutionDescription(1920, 1080).c_str());
}

TEST(TestStreamDetails, VideoAspectToAspectDescription)
{
  EXPECT_STREQ("2.40", CStreamDetails::VideoAspectToAspectDescription(2.39f).c_str());
}

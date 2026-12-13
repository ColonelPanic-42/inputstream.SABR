/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "mp4/Mp4Samples.h"
#include "player/Downloader.h"
#include "sabr/SabrFakes.h"

#include <gtest/gtest.h>

using namespace sabr;
using namespace sabr::demux;
using namespace sabr::player;
using namespace sabrtest;
using namespace std::chrono_literals;

namespace
{

constexpr int32_t AUDIO_ITAG = 140;
constexpr int32_t VIDEO_ITAG = 137;
const DownloaderTiming FAST{1ms, 1ms};

/*! A reply with both formats' metadata (two segments each), init segments and first segments. */
Bytes FirstReply()
{
  Bytes reply;
  AddMetadata(reply, AUDIO_ITAG, 2000, 2);
  AddMetadata(reply, VIDEO_ITAG, 2000, 2);
  AddSegment(reply, 0, AUDIO_ITAG, 0, mp4test::InitSegmentFor("soun", 48000));
  AddSegment(reply, 1, VIDEO_ITAG, 0, mp4test::InitSegmentFor("vide", 90000));
  AddSegment(reply, 2, AUDIO_ITAG, 1, mp4test::MediaSegmentFor(0, 48000, 1, 0));
  AddSegment(reply, 3, VIDEO_ITAG, 1, mp4test::MediaSegmentFor(0, 90000, 1, 0));
  AddPolicy(reply, 0, {});
  return reply;
}

Bytes SecondReply()
{
  Bytes reply;
  AddSegment(reply, 0, AUDIO_ITAG, 2, mp4test::MediaSegmentFor(48000, 48000, 1, 1));
  AddSegment(reply, 1, VIDEO_ITAG, 2, mp4test::MediaSegmentFor(90000, 90000, 1, 1));
  return reply;
}

SessionConfig Config()
{
  SessionConfig config;
  config.url = "https://example.googlevideo.com/videoplayback?id=1";
  config.audioFormat = {AUDIO_ITAG, 1, ""};
  config.videoFormat = {VIDEO_ITAG, 2, ""};
  return config;
}

/*! Takes packets until the demuxer ends; how many it took, or -1 when it never ended. */
int Drain(Demuxer& demuxer)
{
  int count = 0;
  Packet packet;
  for (;;)
  {
    switch (demuxer.WaitForPacket(packet, 5000ms))
    {
      case ReadResult::PACKET:
        ++count;
        break;
      case ReadResult::ENDED:
        return count;
      case ReadResult::WAITING:
        return -1;
    }
  }
}

/*! A session, demuxer and downloader over a scripted transport. */
struct Rig
{
  FakeTransport transport;
  Session session{Config(), transport};
  Demuxer demuxer;
  Downloader downloader{session, demuxer, FAST};
};

} // namespace

TEST(PlayerDownloader, DownloadsToTheEnd)
{
  Rig rig;
  rig.transport.replies = {FirstReply(), SecondReply()};
  rig.downloader.Start();
  ASSERT_TRUE(rig.downloader.WaitForTracks(5000ms));
  EXPECT_EQ(Drain(rig.demuxer), 4);
  EXPECT_FALSE(rig.downloader.Failed());
  EXPECT_EQ(rig.downloader.DurationMs(), 2000);
  EXPECT_EQ(rig.transport.urls.size(), 2u);
}

TEST(PlayerDownloader, StopsOnAFatalError)
{
  Bytes refusal;
  Writer error;
  error.String(1, "sabr.malformed_config");
  AddPart(refusal, ump::PART_SABR_ERROR, error.Data());
  Rig rig;
  rig.transport.replies = {refusal};
  rig.downloader.Start();
  EXPECT_FALSE(rig.downloader.WaitForTracks(5000ms));
  EXPECT_EQ(Drain(rig.demuxer), 0);
  EXPECT_EQ(rig.downloader.Error().kind, ErrorKind::SERVER_REFUSED);
  EXPECT_EQ(rig.downloader.Error().detail, "sabr.malformed_config (0)");
}

TEST(PlayerDownloader, RetriesThenGivesUp)
{
  Rig rig;
  rig.downloader.Start();
  EXPECT_EQ(Drain(rig.demuxer), 0);
  EXPECT_EQ(rig.downloader.Error().kind, ErrorKind::REQUEST_FAILED);
  EXPECT_EQ(rig.transport.urls.size(), 4u);
}

TEST(PlayerDownloader, RecoversAfterAFailedRequest)
{
  Rig rig;
  rig.transport.replies = {Bytes{}, FirstReply(), SecondReply()};
  rig.downloader.Start();
  EXPECT_EQ(Drain(rig.demuxer), 4);
  EXPECT_FALSE(rig.downloader.Failed());
}

TEST(PlayerDownloader, StartsOverOnSeek)
{
  Rig rig;
  rig.transport.replies = {FirstReply(), SecondReply()};
  rig.downloader.Start();
  ASSERT_EQ(Drain(rig.demuxer), 4);
  rig.transport.replies = {SecondReply()};
  rig.downloader.Seek(1000);
  EXPECT_EQ(Drain(rig.demuxer), 2);
  EXPECT_EQ(rig.transport.urls.size(), 3u);
}

TEST(PlayerDownloader, EndsOnASeekPastTheEnd)
{
  Rig rig;
  rig.transport.replies = {FirstReply(), SecondReply()};
  rig.downloader.Start();
  ASSERT_EQ(Drain(rig.demuxer), 4);
  rig.downloader.Seek(2500);
  EXPECT_EQ(Drain(rig.demuxer), 0);
  EXPECT_FALSE(rig.downloader.Failed());
  EXPECT_EQ(rig.transport.urls.size(), 2u);
}

TEST(PlayerDownloader, SwitchesToAFormatTheDisplayCanShow)
{
  // Starting at 1080p on a 720p display: the second request asks for the 720p format.
  Bytes first;
  AddMetadata(first, AUDIO_ITAG, 2000, 2);
  AddMetadata(first, VIDEO_ITAG, 2000, 2);
  AddSegment(first, 0, AUDIO_ITAG, 0, mp4test::InitSegmentFor("soun", 48000));
  AddSegment(first, 1, VIDEO_ITAG, 0, mp4test::InitSegmentFor("vide", 90000));
  AddSegment(first, 2, AUDIO_ITAG, 1, mp4test::MediaSegmentFor(0, 48000, 1, 0));
  AddSegment(first, 3, VIDEO_ITAG, 1, mp4test::MediaSegmentFor(0, 90000, 1, 0));
  Rig rig;
  rig.transport.replies = {first, Bytes{}, Bytes{}, Bytes{}, Bytes{}};
  std::vector<int32_t> switches;
  rig.downloader.SetVideoCandidates(
      {{{136, 3, ""}, 2500000, 1280, 720}, {Config().videoFormat, 5000000, 1920, 1080}},
      [&switches](const VideoCandidate& format, uint64_t)
      { switches.push_back(format.format.itag); });
  rig.downloader.SetDisplaySize(1280, 720);
  rig.downloader.Start();
  Drain(rig.demuxer);
  rig.downloader.Stop();
  EXPECT_EQ(switches, (std::vector<int32_t>{136}));
  ASSERT_GE(rig.transport.bodies.size(), 2u);
  const auto fields = Fields(rig.transport.bodies[1]);
  const Bytes selected = fields.find(17)->second.Bytes();
  EXPECT_EQ(Fields(selected).find(1)->second.value, 136u);
  const Bytes state = fields.find(1)->second.Bytes();
  EXPECT_EQ(Fields(state).find(19)->second.value, 720u);
  EXPECT_EQ(Fields(state).find(21)->second.value, 720u);
}

TEST(PlayerDownloader, WaitsWhileEnoughIsHeld)
{

  Rig rig;
  rig.transport.replies = {FirstReply(), SecondReply()};
  // Nothing past the first reply is needed while playback hasn't moved and the target is tiny.
  Bytes policy;
  Writer tiny;
  tiny.Varint(1, 1);
  tiny.Varint(2, 1);
  AddPart(policy, ump::PART_NEXT_REQUEST_POLICY, tiny.Data());
  rig.transport.replies.front().insert(rig.transport.replies.front().end(), policy.begin(),
                                       policy.end());
  rig.downloader.Start();
  ASSERT_TRUE(rig.downloader.WaitForTracks(5000ms));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(rig.transport.urls.size(), 1u);
  rig.downloader.SetPlayerTime(5000);
  EXPECT_EQ(Drain(rig.demuxer), 4);
  EXPECT_EQ(rig.transport.urls.size(), 2u);
}

TEST(PlayerDownloader, PlaysAnotherAudioTrackAfterTheSeek)
{
  Rig rig;
  rig.transport.replies = {FirstReply(), SecondReply()};
  rig.downloader.Start();
  ASSERT_EQ(Drain(rig.demuxer), 4);
  AudioTrack german;
  german.format = {AUDIO_ITAG, 77, ""};
  german.id = "de.3";
  rig.downloader.SelectAudioTrack(german);
  rig.transport.replies = {SecondReply()};
  rig.downloader.Seek(1000);
  Drain(rig.demuxer);
  rig.downloader.Stop();
  ASSERT_GE(rig.transport.bodies.size(), 3u);
  const auto fields = Fields(rig.transport.bodies[2]);
  const Bytes audio = fields.find(16)->second.Bytes();
  EXPECT_EQ(Fields(audio).find(2)->second.value, 77u);
  const Bytes state = fields.find(1)->second.Bytes();
  EXPECT_EQ(Fields(state).find(69)->second.String(), "de.3");
}

TEST(PlayerDownloader, SwitchesDownUnderABandwidthCap)
{
  // A reply of over 64 KB gives an estimate; the 1 Mbit/s cap keeps the choice to the 480p format.
  Bytes first;
  AddMetadata(first, AUDIO_ITAG, 2000, 2);
  AddMetadata(first, VIDEO_ITAG, 2000, 2);
  AddSegment(first, 0, AUDIO_ITAG, 0, mp4test::InitSegmentFor("soun", 48000));
  AddSegment(first, 1, VIDEO_ITAG, 0, mp4test::InitSegmentFor("vide", 90000));
  AddSegment(first, 2, AUDIO_ITAG, 1, mp4test::MediaSegmentFor(0, 48000, 1, 0));
  AddSegment(first, 3, VIDEO_ITAG, 1, mp4test::MediaSegmentFor(0, 90000, 1, 0));
  AddPart(first, 67, Bytes(70 * 1024, 0));
  Rig rig;
  rig.transport.replies = {first, Bytes{}, Bytes{}, Bytes{}, Bytes{}};
  std::vector<int32_t> switches;
  rig.downloader.SetVideoCandidates(
      {{{135, 3, ""}, 600000, 854, 480}, {Config().videoFormat, 5000000, 1920, 1080}},
      [&switches](const VideoCandidate& format, uint64_t)
      { switches.push_back(format.format.itag); });
  rig.downloader.SetMaxBandwidth(1000000);
  rig.downloader.Start();
  Drain(rig.demuxer);
  rig.downloader.Stop();
  EXPECT_EQ(switches, (std::vector<int32_t>{135}));
  const Bytes state = Fields(rig.transport.bodies[1]).find(1)->second.Bytes();
  EXPECT_LE(Fields(state).find(23)->second.value, 125000u);
}

namespace
{
/*! Records each reload asked for and answers with a fresh address, or fails. */
struct ReloadRecorder
{
  std::vector<ReloadReason> reasons;
  std::vector<std::string> tokens;
  bool succeed = true;

  Reloader Get()
  {
    return [this](ReloadReason reason, const std::string& token, ReloadInfo& info)
    {
      reasons.push_back(reason);
      tokens.push_back(token);
      info.url = "https://fresh.googlevideo.com/videoplayback?id=2";
      info.ustreamerConfig = {9};
      return succeed;
    };
  }
};

Bytes WithReloadRequest(Bytes reply)
{
  Writer params;
  params.String(1, "tok");
  Writer context;
  context.Message(1, params);
  AddPart(reply, ump::PART_RELOAD_PLAYER_RESPONSE, context.Data());
  return reply;
}

bool FromFreshAddress(const std::string& url)
{
  return url.rfind("https://fresh.googlevideo.com/", 0) == 0;
}
} // namespace

TEST(PlayerDownloader, ReloadsWhenTheServerAsks)
{
  Rig rig;
  ReloadRecorder reloads;
  rig.downloader.SetReloader(reloads.Get());
  rig.transport.replies = {WithReloadRequest(FirstReply()), SecondReply()};
  rig.downloader.Start();
  EXPECT_EQ(Drain(rig.demuxer), 4);
  EXPECT_FALSE(rig.downloader.Failed());
  EXPECT_EQ(reloads.reasons, std::vector<ReloadReason>{ReloadReason::REQUESTED});
  EXPECT_EQ(reloads.tokens, std::vector<std::string>{"tok"});
  ASSERT_EQ(rig.transport.urls.size(), 2u);
  EXPECT_TRUE(FromFreshAddress(rig.transport.urls[1]));
}

TEST(PlayerDownloader, StopsWhenAReloadIsAskedForWithoutAReloader)
{
  Rig rig;
  rig.transport.replies = {WithReloadRequest(FirstReply()), SecondReply()};
  rig.downloader.Start();
  Drain(rig.demuxer);
  EXPECT_EQ(rig.downloader.Error().kind, ErrorKind::RELOAD_REQUIRED);
}

TEST(PlayerDownloader, StopsWhenTheReloadFails)
{
  Rig rig;
  ReloadRecorder reloads;
  reloads.succeed = false;
  rig.downloader.SetReloader(reloads.Get());
  rig.transport.replies = {WithReloadRequest(FirstReply()), SecondReply()};
  rig.downloader.Start();
  Drain(rig.demuxer);
  EXPECT_EQ(rig.downloader.Error().kind, ErrorKind::RELOAD_REQUIRED);
  EXPECT_EQ(rig.transport.urls.size(), 1u);
}

TEST(PlayerDownloader, ReloadsBeforeTheAddressExpires)
{
  FakeTransport transport;
  SessionConfig config = Config();
  config.url = "https://example.googlevideo.com/videoplayback?expire=1000&id=1";
  Session session(config, transport);
  Demuxer demuxer;
  Downloader downloader(session, demuxer, FAST);
  ReloadRecorder reloads;
  downloader.SetReloader(reloads.Get());
  transport.replies = {FirstReply(), SecondReply()};
  downloader.Start();
  EXPECT_EQ(Drain(demuxer), 4);
  EXPECT_EQ(reloads.reasons, std::vector<ReloadReason>{ReloadReason::EXPIRED});
  ASSERT_FALSE(transport.urls.empty());
  EXPECT_TRUE(FromFreshAddress(transport.urls[0]));
}

TEST(PlayerDownloader, ReloadsWhenRequestsKeepFailing)
{
  Rig rig;
  ReloadRecorder reloads;
  rig.downloader.SetReloader(reloads.Get());
  rig.transport.replies = {Bytes{}, Bytes{}, Bytes{}, Bytes{}, FirstReply(), SecondReply()};
  rig.downloader.Start();
  EXPECT_EQ(Drain(rig.demuxer), 4);
  EXPECT_FALSE(rig.downloader.Failed());
  EXPECT_EQ(reloads.reasons, std::vector<ReloadReason>{ReloadReason::EXPIRED});
  EXPECT_TRUE(FromFreshAddress(rig.transport.urls[4]));
}

TEST(PlayerDownloader, GivesUpWhenReloadingDoesntHelp)
{
  Rig rig;
  ReloadRecorder reloads;
  rig.downloader.SetReloader(reloads.Get());
  rig.downloader.Start();
  EXPECT_EQ(Drain(rig.demuxer), 0);
  EXPECT_EQ(rig.downloader.Error().kind, ErrorKind::REQUEST_FAILED);
  EXPECT_EQ(reloads.reasons.size(), 2u);
  EXPECT_EQ(rig.transport.urls.size(), 12u);
}

namespace
{
AudioTrack AudioFormat(int32_t itag, uint64_t lastModified, const std::string& id, uint32_t bitrate)
{
  AudioTrack format;
  format.format = {itag, lastModified, ""};
  format.id = id;
  format.bitrate = bitrate;
  return format;
}

uint64_t SelectedAudio(const Bytes& body, uint32_t field)
{
  const Bytes audio = Fields(body).find(16)->second.Bytes();
  return Fields(audio).find(field)->second.value;
}
} // namespace

TEST(PlayerDownloader, SwitchesAudioDownUnderABandwidthCap)
{
  // A reply of over 64 KB gives an estimate; a 300 kbit/s cap leaves audio 60.
  Bytes first = FirstReply();
  AddPart(first, 67, Bytes(70 * 1024, 0));
  Rig rig;
  rig.transport.replies = {first, Bytes{}, Bytes{}, Bytes{}, Bytes{}};
  const std::vector<AudioTrack> formats{AudioFormat(AUDIO_ITAG, 1, "", 128000),
                                        AudioFormat(139, 3, "", 48000)};
  std::vector<int32_t> switches;
  rig.downloader.SetAudioFormats(formats, [&switches](const AudioTrack& format, uint64_t)
                                 { switches.push_back(format.format.itag); });
  rig.downloader.SelectAudioTrack(formats[0]);
  rig.downloader.SetMaxBandwidth(300000);
  rig.downloader.Start();
  Drain(rig.demuxer);
  rig.downloader.Stop();
  EXPECT_EQ(switches, (std::vector<int32_t>{139}));
  EXPECT_EQ(SelectedAudio(rig.transport.bodies[1], 1), 139u);
}

TEST(PlayerDownloader, KeepsTheAudioQualityWhenTheTrackChanges)
{
  // English plays in its 48 kbit/s format; German's closest is its 48 kbit/s one, not the first listed.
  Rig rig;
  rig.transport.replies = {FirstReply(), SecondReply()};
  rig.downloader.SetAudioFormats(
      {AudioFormat(251, 2, "en.4", 160000), AudioFormat(AUDIO_ITAG, 1, "en.4", 48000),
       AudioFormat(251, 79, "de.3", 160000), AudioFormat(AUDIO_ITAG, 77, "de.3", 48000)},
      nullptr);
  rig.downloader.SelectAudioTrack(AudioFormat(AUDIO_ITAG, 1, "en.4", 48000));
  rig.downloader.Start();
  ASSERT_EQ(Drain(rig.demuxer), 4);
  rig.downloader.ChangeAudioTrack("de.3");
  rig.transport.replies = {SecondReply()};
  rig.downloader.Seek(1000);
  Drain(rig.demuxer);
  rig.downloader.Stop();
  ASSERT_GE(rig.transport.bodies.size(), 3u);
  EXPECT_EQ(SelectedAudio(rig.transport.bodies[2], 2), 77u);
}

TEST(PlayerDownloader, ChangesTrackWithoutASeek)
{
  // Kodi restores the language picked last time as playback starts, without seeking.
  Rig rig;
  rig.transport.replies = {FirstReply(), SecondReply(), FirstReply(), SecondReply()};
  rig.downloader.SetAudioFormats(
      {AudioFormat(AUDIO_ITAG, 1, "en.4", 128000), AudioFormat(AUDIO_ITAG, 77, "de.3", 128000)},
      nullptr);
  rig.downloader.SelectAudioTrack(AudioFormat(AUDIO_ITAG, 1, "en.4", 128000));
  rig.downloader.Start();
  rig.downloader.ChangeAudioTrack("de.3");
  Drain(rig.demuxer);
  rig.downloader.Stop();
  ASSERT_FALSE(rig.transport.bodies.empty());
  EXPECT_EQ(SelectedAudio(rig.transport.bodies.back(), 2), 77u);
}

TEST(PlayerDownloader, ChangesTrackToTheNearestBitrate)
{
  // English plays at 51.0 kbit/s; German's like format is 51.4, a little higher, and its next 33.
  Rig rig;
  rig.transport.replies = {FirstReply(), SecondReply()};
  rig.downloader.SetAudioFormats(
      {AudioFormat(AUDIO_ITAG, 1, "en.4", 51000), AudioFormat(599, 2, "en.4", 33000),
       AudioFormat(599, 78, "de.3", 33100), AudioFormat(AUDIO_ITAG, 77, "de.3", 51400)},
      nullptr);
  rig.downloader.SelectAudioTrack(AudioFormat(AUDIO_ITAG, 1, "en.4", 51000));
  rig.downloader.Start();
  ASSERT_EQ(Drain(rig.demuxer), 4);
  rig.downloader.ChangeAudioTrack("de.3");
  rig.transport.replies = {SecondReply()};
  rig.downloader.Seek(1000);
  Drain(rig.demuxer);
  rig.downloader.Stop();
  EXPECT_EQ(SelectedAudio(rig.transport.bodies.back(), 2), 77u);
}

namespace
{
Bytes Refusal(const std::string& type)
{
  Bytes reply;
  Writer error;
  error.String(1, type);
  AddPart(reply, ump::PART_SABR_ERROR, error.Data());
  return reply;
}

uint64_t SelectedVideo(const Bytes& body)
{
  const Bytes video = Fields(body).find(17)->second.Bytes();
  return Fields(video).find(1)->second.value;
}
} // namespace

TEST(PlayerDownloader, GoesOnWithoutARefusedVideoFormat)
{
  // Playback starts with itag 598, which the server refuses; 137 plays instead.
  FakeTransport transport;
  SessionConfig config = Config();
  config.videoFormat = {598, 9, ""};
  Session session(config, transport);
  Demuxer demuxer;
  Downloader downloader(session, demuxer, FAST);
  std::vector<int32_t> switches;
  downloader.SetVideoCandidates(
      {{{598, 9, ""}, 80000, 256, 144}, {Config().videoFormat, 5000000, 1920, 1080}},
      [&switches](const VideoCandidate& format, uint64_t)
      { switches.push_back(format.format.itag); });
  transport.replies = {Refusal("sabr.no_video_selected"), FirstReply(), SecondReply()};
  downloader.Start();
  EXPECT_EQ(Drain(demuxer), 4);
  EXPECT_FALSE(downloader.Failed());
  EXPECT_EQ(switches, (std::vector<int32_t>{VIDEO_ITAG}));
  EXPECT_EQ(SelectedVideo(transport.bodies[1]), static_cast<uint64_t>(VIDEO_ITAG));
}

TEST(PlayerDownloader, GoesOnWithoutARefusedAudioFormat)
{
  Rig rig;
  const std::vector<AudioTrack> formats{AudioFormat(599, 5, "en.4", 33000),
                                        AudioFormat(AUDIO_ITAG, 1, "en.4", 128000)};
  rig.downloader.SetAudioFormats(formats, nullptr);
  rig.downloader.SelectAudioTrack(formats[0]);
  rig.transport.replies = {Refusal("sabr.no_audio_selected"), FirstReply(), SecondReply()};
  rig.downloader.Start();
  EXPECT_EQ(Drain(rig.demuxer), 4);
  EXPECT_FALSE(rig.downloader.Failed());
  EXPECT_EQ(SelectedAudio(rig.transport.bodies[1], 1), static_cast<uint64_t>(AUDIO_ITAG));
}

TEST(PlayerDownloader, StopsWhenNoOtherFormatIsLeft)
{
  Rig rig;
  rig.transport.replies = {Refusal("sabr.no_video_selected")};
  rig.downloader.Start();
  EXPECT_EQ(Drain(rig.demuxer), 0);
  EXPECT_EQ(rig.downloader.Error().kind, ErrorKind::SERVER_REFUSED);
  EXPECT_EQ(rig.downloader.Error().detail, "sabr.no_video_selected (0)");
}

TEST(PlayerDownloader, WaitsAtALiveEdge)
{
  // Replies with nothing new, as at a live edge: a 300 ms pause after each leaves time for two or so.
  FakeTransport transport;
  SessionConfig config = Config();
  config.url = "https://example.googlevideo.com/videoplayback?id=1&source=yt_live_broadcast";
  Session session(config, transport);
  Demuxer demuxer;
  Downloader downloader(session, demuxer, DownloaderTiming{1ms, 1ms, 300ms});
  Bytes nothingNew;
  AddPolicy(nothingNew, 0, {});
  for (int i = 0; i < 50; ++i)
    transport.replies.push_back(nothingNew);
  downloader.Start();
  std::this_thread::sleep_for(450ms);
  downloader.Stop();
  EXPECT_GE(transport.urls.size(), 1u);
  EXPECT_LE(transport.urls.size(), 3u);
}

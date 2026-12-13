/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "demux/Demuxer.h"
#include "mp4/Mp4Samples.h"

#include <thread>

#include <gtest/gtest.h>

using namespace sabr;
using namespace sabr::demux;
using namespace mp4test;
using namespace std::chrono_literals;

namespace
{
const FormatId AUDIO{140, 1, ""};
const FormatId VIDEO{137, 2, ""};

/*! A demuxer with both tracks: audio at 48 kHz, video at 90 kHz. */
std::unique_ptr<Demuxer> WithTracks()
{
  auto demuxer = std::make_unique<Demuxer>();
  demuxer->OnInitSegment(SegmentKind::AUDIO, AUDIO, InitSegmentFor("soun", 48000));
  demuxer->OnInitSegment(SegmentKind::VIDEO, VIDEO, InitSegmentFor("vide", 90000));
  return demuxer;
}

std::vector<StreamId> TakeAll(Demuxer& demuxer)
{
  std::vector<StreamId> streams;
  Packet packet;
  while (demuxer.WaitForPacket(packet, 0ms) == ReadResult::PACKET)
    streams.push_back(packet.stream);
  return streams;
}
} // namespace

TEST(DemuxDemuxer, ReadsBothTracks)
{
  auto demuxer = WithTracks();
  EXPECT_TRUE(demuxer->HasTracks());
  media::TrackInfo track;
  ASSERT_TRUE(demuxer->Track(STREAM_VIDEO, track));
  EXPECT_EQ(track.codec, "h264");
  ASSERT_TRUE(demuxer->Track(STREAM_AUDIO, track));
  EXPECT_EQ(track.codec, "eac3");
}

TEST(DemuxDemuxer, InterleavesByDecodeTime)
{
  auto demuxer = WithTracks();
  // Audio samples every 0.5 s from 0, video samples every 1 s from 0.25 s.
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(0, 24000, 4, 0));
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(22500, 90000, 2, 0));
  demuxer->SetEnded();
  EXPECT_EQ(TakeAll(*demuxer), (std::vector<StreamId>{STREAM_AUDIO, STREAM_VIDEO, STREAM_AUDIO,
                                                      STREAM_AUDIO, STREAM_VIDEO, STREAM_AUDIO}));
  Packet packet;
  EXPECT_EQ(demuxer->WaitForPacket(packet, 0ms), ReadResult::ENDED);
}

TEST(DemuxDemuxer, AnnouncesAFormatChangeBeforeItsFirstPacket)
{
  auto demuxer = WithTracks();
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(0, 48000, 4, 0));
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(0, 90000, 1, 0));
  // The video format changes for the second second.
  demuxer->OnInitSegment(SegmentKind::VIDEO, {136, 1, ""}, InitSegmentFor("vide", 15360));
  demuxer->OnMediaSegment(SegmentKind::VIDEO, {136, 1, ""}, {},
                          MediaSegmentFor(15360, 15360, 1, 7));
  demuxer->SetEnded();

  std::vector<std::string> events;
  Packet packet;
  for (ReadResult result; (result = demuxer->WaitForPacket(packet, 0ms)) != ReadResult::ENDED;)
  {
    if (result == ReadResult::STREAM_CHANGE)
    {
      media::TrackInfo track;
      ASSERT_TRUE(demuxer->Track(STREAM_VIDEO, track));
      events.push_back("change to " + std::to_string(track.timescale));
    }
    else
      events.push_back(packet.stream == STREAM_VIDEO ? "video" : "audio");
  }
  EXPECT_EQ(events, (std::vector<std::string>{"audio", "video", "audio", "change to 15360", "video",
                                              "audio", "audio"}));
}

TEST(DemuxDemuxer, WaitsForTheOtherStream)
{
  auto demuxer = WithTracks();
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(0, 24000, 2, 0));
  Packet packet;
  EXPECT_EQ(demuxer->WaitForPacket(packet, 0ms), ReadResult::WAITING);
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(0, 90000, 1, 0));
  EXPECT_EQ(demuxer->WaitForPacket(packet, 0ms), ReadResult::PACKET);
}

TEST(DemuxDemuxer, WakesWhenASegmentArrives)
{
  auto demuxer = WithTracks();
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(0, 24000, 1, 0));
  std::thread delivery(
      [&]
      { demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(0, 90000, 1, 0)); });
  Packet packet;
  EXPECT_EQ(demuxer->WaitForPacket(packet, 5000ms), ReadResult::PACKET);
  delivery.join();
}

TEST(DemuxDemuxer, ClearsPacketsAfterASeek)
{
  auto demuxer = WithTracks();
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(0, 24000, 2, 0));
  demuxer->SetEnded();
  demuxer->Clear();
  Packet packet;
  EXPECT_EQ(demuxer->WaitForPacket(packet, 0ms), ReadResult::WAITING);
  EXPECT_TRUE(demuxer->HasTracks());
}

TEST(DemuxDemuxer, StartsBothStreamsAtTheKeyframeBeforeASeekTarget)
{
  auto demuxer = WithTracks();
  demuxer->Clear(2500000);
  // Video keyframes at 0 s and 2 s, audio samples every 0.5 s from 1 s.
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(48000, 24000, 6, 0));
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(0, 90000, 2, 0));
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(180000, 90000, 2, 10));
  demuxer->SetEnded();

  std::vector<std::pair<StreamId, int64_t>> packets;
  Packet packet;
  while (demuxer->WaitForPacket(packet, 0ms) == ReadResult::PACKET)
    packets.emplace_back(packet.stream, packet.ptsUs);
  EXPECT_EQ(packets, (std::vector<std::pair<StreamId, int64_t>>{{STREAM_AUDIO, 2000000},
                                                                {STREAM_VIDEO, 2000000},
                                                                {STREAM_AUDIO, 2500000},
                                                                {STREAM_AUDIO, 3000000},
                                                                {STREAM_VIDEO, 3000000},
                                                                {STREAM_AUDIO, 3500000}}));
}

TEST(DemuxDemuxer, WaitsForVideoPastASeekTargetBeforeStarting)
{
  auto demuxer = WithTracks();
  demuxer->Clear(2500000);
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(0, 24000, 8, 0));
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(0, 90000, 2, 0));
  Packet packet;
  EXPECT_EQ(demuxer->WaitForPacket(packet, 0ms), ReadResult::WAITING);
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(180000, 90000, 2, 10));
  ASSERT_EQ(demuxer->WaitForPacket(packet, 0ms), ReadResult::PACKET);
  EXPECT_EQ(packet.stream, STREAM_AUDIO);
  EXPECT_EQ(packet.ptsUs, 2000000);
}

TEST(DemuxDemuxer, WaitsForAudioReachingTheStartAfterASeek)
{
  auto demuxer = WithTracks();
  demuxer->Clear(2500000);
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(180000, 90000, 2, 10));
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(0, 24000, 4, 0));
  Packet packet;
  EXPECT_EQ(demuxer->WaitForPacket(packet, 0ms), ReadResult::WAITING);
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(96000, 24000, 4, 4));
  ASSERT_EQ(demuxer->WaitForPacket(packet, 0ms), ReadResult::PACKET);
  EXPECT_EQ(packet.stream, STREAM_AUDIO);
  EXPECT_EQ(packet.ptsUs, 2000000);
}

TEST(DemuxDemuxer, StartsAtTheFirstKeyframeWhenNoneIsBeforeASeekTarget)
{
  auto demuxer = WithTracks();
  demuxer->Clear(1000000);
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(0, 24000, 8, 0));
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(180000, 90000, 2, 10));
  Packet packet;
  ASSERT_EQ(demuxer->WaitForPacket(packet, 0ms), ReadResult::PACKET);
  EXPECT_EQ(packet.stream, STREAM_AUDIO);
  EXPECT_EQ(packet.ptsUs, 2000000);
}

TEST(DemuxDemuxer, StartsAtAKeyframeTheAudioReachesAfterASeek)
{
  auto demuxer = WithTracks();
  demuxer->Clear(3500000);
  // Video keyframes at 0 s, 2 s and 4 s; audio only from 2.5 s.
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(0, 90000, 2, 0));
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(180000, 90000, 2, 10));
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, MediaSegmentFor(360000, 90000, 2, 20));
  demuxer->OnMediaSegment(SegmentKind::AUDIO, AUDIO, {}, MediaSegmentFor(120000, 24000, 6, 0));
  demuxer->SetEnded();

  std::vector<std::pair<StreamId, int64_t>> packets;
  Packet packet;
  while (demuxer->WaitForPacket(packet, 0ms) == ReadResult::PACKET)
    packets.emplace_back(packet.stream, packet.ptsUs);
  ASSERT_GE(packets.size(), 2u);
  EXPECT_EQ(packets[0], (std::pair<StreamId, int64_t>{STREAM_AUDIO, 4000000}));
  EXPECT_EQ(packets[1], (std::pair<StreamId, int64_t>{STREAM_VIDEO, 4000000}));
}

TEST(DemuxDemuxer, ReportsUnreadableSegments)
{
  auto demuxer = WithTracks();
  demuxer->OnMediaSegment(SegmentKind::VIDEO, VIDEO, {}, {1, 2, 3, 4, 5, 6, 7, 8, 9});
  EXPECT_TRUE(demuxer->Failed());
  EXPECT_EQ(demuxer->Error().kind, ErrorKind::UNREADABLE_SEGMENT);
  EXPECT_EQ(demuxer->Error().detail, "segment 0 of itag 137");
}

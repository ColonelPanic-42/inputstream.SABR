/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "SabrFakes.h"
#include "protobuf/Reader.h"
#include "protobuf/Writer.h"
#include "sabr/Session.h"
#include "ump/PartType.h"

#include <gtest/gtest.h>
#include <zlib.h>

using namespace sabr;
using namespace sabrtest;
using Bytes = std::vector<uint8_t>;

namespace
{

constexpr int32_t AUDIO_ITAG = 140;
constexpr int32_t VIDEO_ITAG = 137;

struct Segment
{
  SegmentKind kind;
  FormatId format;
  bool init;
  int32_t sequenceNumber;
  Bytes data;
};

class RecordingSink : public SegmentSink
{
public:
  void OnInitSegment(SegmentKind kind, const FormatId& format, const Bytes& data) override
  {
    segments.push_back({kind, format, true, 0, data});
  }

  void OnMediaSegment(SegmentKind kind,
                      const FormatId& format,
                      const MediaHeader& header,
                      const Bytes& data) override
  {
    segments.push_back({kind, format, false, header.sequenceNumber, data});
  }

  void OnMediaProgress(SegmentKind,
                       const FormatId&,
                       const MediaHeader& header,
                       const Bytes& data) override
  {
    progress.push_back({header.sequenceNumber, data.size()});
  }

  std::vector<Segment> segments;
  /*! Each OnMediaProgress: the segment's number and how much of it had arrived. */
  std::vector<std::pair<int32_t, size_t>> progress;
};

/*! The first reply of a two-segment video: metadata, init segments and both formats' first segment. */
Bytes FirstReply()
{
  Bytes reply;
  AddMetadata(reply, AUDIO_ITAG, 10000, 2);
  AddMetadata(reply, VIDEO_ITAG, 10000, 2);
  AddSegment(reply, 0, AUDIO_ITAG, 0, {'a', 'i'});
  AddSegment(reply, 1, VIDEO_ITAG, 0, {'v', 'i'});
  AddSegment(reply, 2, AUDIO_ITAG, 1, {'a', '1', 'x'});
  AddSegment(reply, 3, VIDEO_ITAG, 1, {'v', '1', 'y', 'z'});
  AddPolicy(reply, 100, {0xC0, 0x0C});
  return reply;
}

Bytes SecondReply()
{
  Bytes reply;
  AddSegment(reply, 0, AUDIO_ITAG, 2, {'a', '2'});
  AddSegment(reply, 1, VIDEO_ITAG, 2, {'v', '2'});
  return reply;
}

SessionConfig Config()
{
  SessionConfig config;
  config.url = "https://example.googlevideo.com/videoplayback?id=1";
  config.ustreamerConfig = {1, 2, 3};
  config.audioFormat = {AUDIO_ITAG, 11, ""};
  config.videoFormat = {VIDEO_ITAG, 22, ""};
  config.client = {3, "20.10.38"};
  return config;
}

uint64_t PlayerTime(const Bytes& body)
{
  return Fields(body).find(4)->second.value;
}

} // namespace

TEST(SabrSession, DeliversInitAndMediaSegments)
{
  FakeTransport transport;
  transport.replies = {FirstReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  ASSERT_EQ(sink.segments.size(), 4u);
  EXPECT_TRUE(sink.segments[0].init);
  EXPECT_EQ(sink.segments[0].format.itag, AUDIO_ITAG);
  EXPECT_EQ(sink.segments[0].data, (Bytes{'a', 'i'}));
  EXPECT_FALSE(sink.segments[3].init);
  EXPECT_EQ(sink.segments[3].format.itag, VIDEO_ITAG);
  EXPECT_EQ(sink.segments[3].sequenceNumber, 1);
  EXPECT_EQ(sink.segments[3].data, (Bytes{'v', '1', 'y', 'z'}));
  EXPECT_EQ(session.DurationMs(), 10000);
  EXPECT_EQ(session.BufferedEndMs(), 5000);
  EXPECT_EQ(session.BackoffMs(), 100);
  EXPECT_EQ(session.TargetReadaheadMs(), 20000);
  EXPECT_FALSE(session.Finished());
}

TEST(SabrSession, SaysWhichStreamEachSegmentBelongsTo)
{
  FakeTransport transport;
  transport.replies = {FirstReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  ASSERT_EQ(sink.segments.size(), 4u);
  EXPECT_EQ(sink.segments[0].kind, SegmentKind::AUDIO);
  EXPECT_EQ(sink.segments[1].kind, SegmentKind::VIDEO);
  EXPECT_EQ(sink.segments[2].kind, SegmentKind::AUDIO);
  EXPECT_EQ(sink.segments[3].kind, SegmentKind::VIDEO);
}

TEST(SabrSession, ReportsTheClientState)
{
  FakeTransport transport;
  transport.replies = {FirstReply()};
  Session session(Config(), transport);
  session.SetClientState(1250000, 3840, 2160, 1080);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  const Bytes stateBytes = Fields(transport.bodies[0]).find(1)->second.Bytes();
  const auto state = Fields(stateBytes);
  EXPECT_EQ(state.find(18)->second.value, 3840u);
  EXPECT_EQ(state.find(19)->second.value, 2160u);
  EXPECT_EQ(state.find(21)->second.value, 1080u);
  EXPECT_EQ(state.find(23)->second.value, 1250000u);
}

TEST(SabrSession, MeasuresEachReply)
{
  FakeTransport transport;
  transport.replies = {FirstReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(session.LastReply().bytes, FirstReply().size());
  EXPECT_GE(session.LastReply().elapsed.count(), 0);
  EXPECT_GE(session.LastReply().waited.count(), 0);
  EXPECT_LE(session.LastReply().waited, session.LastReply().elapsed);
}

TEST(SabrSession, ReportsWhatItHoldsInTheNextRequest)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), SecondReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.SetPlayerTime(1200);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);

  EXPECT_NE(transport.urls[0].find("&rn=1&"), std::string::npos);
  EXPECT_NE(transport.urls[1].find("&rn=2&"), std::string::npos);
  const auto first = Fields(transport.bodies[0]);
  EXPECT_EQ(first.count(2), 0u);
  EXPECT_EQ(first.count(3), 0u);
  const auto second = Fields(transport.bodies[1]);
  EXPECT_EQ(second.count(2), 2u);
  EXPECT_EQ(second.count(3), 2u);
  EXPECT_EQ(PlayerTime(transport.bodies[1]), 1200u);
  const Bytes contextBytes = second.find(19)->second.Bytes();
  const auto context = Fields(contextBytes);
  EXPECT_EQ(context.find(3)->second.Bytes(), (Bytes{0xC0, 0x0C}));
  EXPECT_TRUE(session.Finished());
  EXPECT_EQ(session.BufferedEndMs(), 10000);
}

TEST(SabrSession, DropsSegmentsAlreadyDelivered)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), FirstReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(sink.segments.size(), 4u);
}

TEST(SabrSession, FollowsRedirects)
{
  Bytes redirect;
  Writer message;
  message.String(1, "https://other.googlevideo.com/videoplayback?id=2");
  AddPart(redirect, ump::PART_SABR_REDIRECT, message.Data());
  FakeTransport transport;
  transport.replies = {redirect, FirstReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(transport.urls[1].rfind("https://other.googlevideo.com/videoplayback?id=2&rn=2", 0),
            0u);
}

TEST(SabrSession, StopsOnSabrError)
{
  Bytes reply;
  Writer error;
  error.String(1, "sabr.malformed_config");
  error.Varint(2, 1);
  AddPart(reply, ump::PART_SABR_ERROR, error.Data());
  FakeTransport transport;
  transport.replies = {reply};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::FATAL);
  EXPECT_EQ(session.Error().kind, ErrorKind::SERVER_REFUSED);
  EXPECT_EQ(session.Error().detail, "sabr.malformed_config (1)");
}

TEST(SabrSession, StopsWhenAttestationIsRequired)
{
  Bytes reply;
  Writer status;
  status.Varint(1, 3);
  AddPart(reply, ump::PART_STREAM_PROTECTION_STATUS, status.Data());
  FakeTransport transport;
  transport.replies = {reply};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::FATAL);
  EXPECT_EQ(session.Error().kind, ErrorKind::PO_TOKEN_REQUIRED);
}

TEST(SabrSession, CarriesOnWhileAttestationIsPending)
{
  Bytes reply;
  Writer status;
  status.Varint(1, 2);
  AddPart(reply, ump::PART_STREAM_PROTECTION_STATUS, status.Data());
  FakeTransport transport;
  transport.replies = {reply};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::OK);
}

TEST(SabrSession, ReportsEachProtectionStatusChange)
{
  // Replies with status 2, 2 again, then 3: the listener hears 2 once, then 3, each with the player time.
  auto replyWithStatus = [](int32_t value)
  {
    Bytes reply;
    Writer status;
    status.Varint(1, value);
    AddPart(reply, ump::PART_STREAM_PROTECTION_STATUS, status.Data());
    return reply;
  };
  FakeTransport transport;
  transport.replies = {replyWithStatus(2), replyWithStatus(2), replyWithStatus(3)};
  Session session(Config(), transport);
  std::vector<std::pair<int32_t, int64_t>> heard;
  session.SetProtectionListener([&heard](int32_t status, int64_t playerTimeMs)
                                { heard.emplace_back(status, playerTimeMs); });
  RecordingSink sink;
  session.SetPlayerTime(4000);
  EXPECT_EQ(session.Fetch(sink), FetchResult::OK);
  session.SetPlayerTime(5000);
  EXPECT_EQ(session.Fetch(sink), FetchResult::OK);
  session.Seek(120000);
  EXPECT_EQ(session.Fetch(sink), FetchResult::FATAL);
  EXPECT_EQ(heard, (std::vector<std::pair<int32_t, int64_t>>{{2, 4000}, {3, 120000}}));
}

TEST(SabrSession, RetriesWhenTheRequestFails)
{
  FakeTransport transport;
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::RETRY);
  EXPECT_EQ(session.Error().kind, ErrorKind::REQUEST_FAILED);
}

TEST(SabrSession, RetriesWhenTheReplyIsCutShort)
{
  Bytes reply = FirstReply();
  reply.resize(reply.size() - 3);
  FakeTransport transport;
  transport.replies = {reply};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::RETRY);
}

TEST(SabrSession, RetriesOnANetworkError)
{
  FakeTransport transport;
  transport.replies = {FirstReply()};
  transport.failAtEnd = true;
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::RETRY);
}

TEST(SabrSession, SeekingForgetsWhatIsHeld)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), SecondReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.Seek(7000);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  const auto second = Fields(transport.bodies[1]);
  EXPECT_EQ(second.count(3), 0u);
  EXPECT_EQ(second.count(2), 2u);
  EXPECT_EQ(PlayerTime(transport.bodies[1]), 7000u);
}

TEST(SabrSession, RefusesBrotliSegments)
{
  Bytes reply;
  Writer header;
  header.Varint(1, 0);
  header.Varint(3, AUDIO_ITAG);
  header.Varint(7, 2);
  AddPart(reply, ump::PART_MEDIA_HEADER, header.Data());
  FakeTransport transport;
  transport.replies = {reply};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::FATAL);
}

TEST(SabrSession, IgnoresOtherFormatsAndUnknownParts)
{
  Bytes reply;
  AddPart(reply, 67, {1, 2, 3});
  AddSegment(reply, 0, 251, 1, {'o'});
  FakeTransport transport;
  transport.replies = {reply};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_TRUE(sink.segments.empty());
}

namespace
{
const FormatId LOWER_VIDEO{136, 33, ""};

/*! The request body's video format selection and buffered ranges, by itag. */
std::vector<uint64_t> SelectedVideoItags(const Bytes& body)
{
  std::vector<uint64_t> itags;
  const auto fields = Fields(body);
  for (auto it = fields.lower_bound(17); it != fields.upper_bound(17); ++it)
    itags.push_back(Fields(it->second.Bytes()).find(1)->second.value);
  return itags;
}

std::map<uint64_t, uint64_t> BufferedDurationsByItag(const Bytes& body)
{
  std::map<uint64_t, uint64_t> durations;
  const auto fields = Fields(body);
  for (auto it = fields.lower_bound(3); it != fields.upper_bound(3); ++it)
  {
    // Fields point into the bytes they were read from, so those must outlive them.
    const Bytes rangeBytes = it->second.Bytes();
    const auto range = Fields(rangeBytes);
    const Bytes formatBytes = range.find(1)->second.Bytes();
    durations[Fields(formatBytes).find(1)->second.value] = range.find(3)->second.value;
  }
  return durations;
}

/*! A reply with the lower format's init segment and its segment 2. */
Bytes LowerFormatReply()
{
  Bytes reply;
  AddSegment(reply, 0, LOWER_VIDEO.itag, 0, {'l', 'i'});
  AddSegment(reply, 1, LOWER_VIDEO.itag, 2, {'l', '2'});
  return reply;
}
} // namespace

TEST(SabrSession, SwitchesVideoFormatFromWhereTheOldOneIsHeld)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), LowerFormatReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.SelectVideoFormat(LOWER_VIDEO);
  EXPECT_EQ(session.VideoFormat(), LOWER_VIDEO);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);

  const Bytes& request = transport.bodies[1];
  EXPECT_EQ(SelectedVideoItags(request), (std::vector<uint64_t>{136}));
  const auto durations = BufferedDurationsByItag(request);
  // The old format is reported as held as far as it is, not to its end.
  EXPECT_EQ(durations.at(137), 5000u);
  EXPECT_EQ(durations.count(136), 0u);
  // The old format is held to 5000 ms; the request asks from there.
  EXPECT_EQ(PlayerTime(request), 5000u);
  // Initialized: the audio and the old video format, which is listed so the server knows it's done with.
  std::vector<uint64_t> initialized;
  const auto fields = Fields(request);
  for (auto it = fields.lower_bound(2); it != fields.upper_bound(2); ++it)
  {
    const Bytes format = it->second.Bytes();
    initialized.push_back(Fields(format).find(1)->second.value);
  }
  EXPECT_EQ(initialized, (std::vector<uint64_t>{140, 137}));
}

TEST(SabrSession, DeliversTheNewFormatsSegments)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), LowerFormatReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.SelectVideoFormat(LOWER_VIDEO);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  ASSERT_EQ(sink.segments.size(), 6u);
  EXPECT_TRUE(sink.segments[4].init);
  EXPECT_EQ(sink.segments[4].format.itag, 136);
  EXPECT_EQ(sink.segments[5].sequenceNumber, 2);
}

TEST(SabrSession, ForgetsTheOldFormatOnceTheNewOneArrives)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), LowerFormatReply(), Bytes{}};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.SelectVideoFormat(LOWER_VIDEO);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.Fetch(sink);
  const auto durations = BufferedDurationsByItag(transport.bodies[2]);
  EXPECT_EQ(durations.count(137), 0u);
  EXPECT_EQ(durations.count(136), 1u);
}

TEST(SabrSession, IgnoresTheOldFormatsLateSegments)
{
  Bytes late;
  AddSegment(late, 0, VIDEO_ITAG, 2, {'v', '2'});
  FakeTransport transport;
  transport.replies = {FirstReply(), late};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.SelectVideoFormat(LOWER_VIDEO);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(sink.segments.size(), 4u);
}

TEST(SabrSession, SelectingTheSameFormatChangesNothing)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), SecondReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.SelectVideoFormat(Config().videoFormat);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(BufferedDurationsByItag(transport.bodies[1]).at(137), 5000u);
}

TEST(SabrSession, SwitchesAudioTrack)
{
  const FormatId german{140, 77, "ZGU"};
  FakeTransport transport;
  transport.replies = {FirstReply(), Bytes{}};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.SelectAudioFormat(german, "de.3");
  session.Seek(5000);
  session.Fetch(sink);
  const auto fields = Fields(transport.bodies[1]);
  const Bytes audio = fields.find(16)->second.Bytes();
  EXPECT_EQ(Fields(audio).find(2)->second.value, 77u);
  const Bytes state = fields.find(1)->second.Bytes();
  EXPECT_EQ(Fields(state).find(69)->second.String(), "de.3");
  // Nothing of the old audio is reported as held.
  for (auto it = fields.lower_bound(3); it != fields.upper_bound(3); ++it)
  {
    const Bytes range = it->second.Bytes();
    const Bytes format = Fields(range).find(1)->second.Bytes();
    EXPECT_NE(Fields(format).find(2)->second.value, 11u);
  }
}

namespace
{
/*! A reply that aborts its session after handing over its first bytes, as a seek would mid-reply. */
class AbortingReply : public net::ResponseStream
{
public:
  AbortingReply(Session& session, Bytes body) : m_session(session), m_body(std::move(body)) {}

  int Read(uint8_t* buffer, size_t size) override
  {
    m_session.Abort();
    const size_t count = std::min({size, m_body.size(), size_t{7}});
    std::copy(m_body.begin(), m_body.begin() + count, buffer);
    m_body.erase(m_body.begin(), m_body.begin() + count);
    return static_cast<int>(count);
  }

private:
  Session& m_session;
  Bytes m_body;
};

class AbortingTransport : public net::Transport
{
public:
  std::unique_ptr<net::ResponseStream> Post(const std::string&, const Bytes&) override
  {
    ++posts;
    return std::make_unique<AbortingReply>(*session, FirstReply());
  }
  std::unique_ptr<net::ResponseStream> Get(const std::string&) override { return nullptr; }

  Session* session = nullptr;
  int posts = 0;
};
} // namespace

TEST(SabrSession, StopsReadingWhenAborted)
{
  AbortingTransport transport;
  Session session(Config(), transport);
  transport.session = &session;
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::ABORTED);
  EXPECT_LT(session.LastReply().bytes, FirstReply().size());
}

TEST(SabrSession, SendsNothingOnceAbortedUntilASeek)
{
  AbortingTransport transport;
  Session session(Config(), transport);
  transport.session = &session;
  session.Abort();
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::ABORTED);
  EXPECT_EQ(transport.posts, 0);
  session.Seek(0);
  session.Fetch(sink);
  EXPECT_EQ(transport.posts, 1);
}

namespace
{
/*! A reply cut off part-way through video segment 1: metadata, init segments, and 3 of its 6 bytes. */
Bytes CutReply()
{
  Bytes reply;
  AddMetadata(reply, AUDIO_ITAG, 10000, 2);
  AddMetadata(reply, VIDEO_ITAG, 10000, 2);
  AddSegment(reply, 0, AUDIO_ITAG, 0, {'a', 'i'});
  AddSegment(reply, 1, VIDEO_ITAG, 0, {'v', 'i'});
  Writer header;
  header.Varint(1, 2);
  header.Varint(3, VIDEO_ITAG);
  header.Varint(9, 1);
  header.Varint(12, 5000);
  AddPart(reply, ump::PART_MEDIA_HEADER, header.Data());
  AddPart(reply, ump::PART_MEDIA, {2, 'v', '1', '-'});
  // The next part's header promises more than arrives.
  reply.insert(reply.end(), {ump::PART_MEDIA, 9, 2});
  return reply;
}

/*! A reply resuming video segment 1 at `offset` with `rest`. */
Bytes ResumingReply(uint64_t offset, const Bytes& rest)
{
  Bytes reply;
  Writer header;
  header.Varint(1, 0);
  header.Varint(3, VIDEO_ITAG);
  header.Varint(9, 1);
  header.Varint(12, 5000);
  header.Varint(17, offset);
  AddPart(reply, ump::PART_MEDIA_HEADER, header.Data());
  Bytes media{0};
  media.insert(media.end(), rest.begin(), rest.end());
  AddPart(reply, ump::PART_MEDIA, media);
  AddPart(reply, ump::PART_MEDIA_END, {0});
  return reply;
}
} // namespace

TEST(SabrSession, OffersTheSegmentAReplyWasCutOffIn)
{
  FakeTransport transport;
  transport.replies = {CutReply(), Bytes{}};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::RETRY);
  session.Fetch(sink);
  const auto fields = Fields(transport.bodies[1]);
  ASSERT_EQ(fields.count(6), 1u);
  const Bytes partial = fields.find(6)->second.Bytes();
  EXPECT_EQ(Fields(partial).find(3)->second.value, 1u);
  EXPECT_EQ(Fields(partial).find(5)->second.value, 3u);
}

TEST(SabrSession, ResumesACutOffSegment)
{
  FakeTransport transport;
  transport.replies = {CutReply(), ResumingReply(3, {'x', 'y', 'z'})};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::RETRY);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  ASSERT_EQ(sink.segments.size(), 3u);
  EXPECT_EQ(sink.segments[2].sequenceNumber, 1);
  EXPECT_EQ(sink.segments[2].data, (Bytes{'v', '1', '-', 'x', 'y', 'z'}));
}

TEST(SabrSession, StartsOverWhenTheServerResendsTheWholeSegment)
{
  FakeTransport transport;
  transport.replies = {CutReply(), ResumingReply(0, {'V', '1', '-', 'x', 'y', 'z'})};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::RETRY);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  ASSERT_EQ(sink.segments.size(), 3u);
  EXPECT_EQ(sink.segments[2].data, (Bytes{'V', '1', '-', 'x', 'y', 'z'}));
}

TEST(SabrSession, OffersACutOffSegmentOnlyOnce)
{
  FakeTransport transport;
  transport.replies = {CutReply(), SecondReply(), Bytes{}};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::RETRY);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.Fetch(sink);
  EXPECT_EQ(Fields(transport.bodies[1]).count(6), 1u);
  EXPECT_EQ(Fields(transport.bodies[2]).count(6), 0u);
}

namespace
{
Bytes GzipBytes(const Bytes& data)
{
  z_stream stream{};
  deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
  Bytes out(deflateBound(&stream, static_cast<uLong>(data.size())) + 32);
  stream.next_in = const_cast<Bytef*>(data.data());
  stream.avail_in = static_cast<uInt>(data.size());
  stream.next_out = out.data();
  stream.avail_out = static_cast<uInt>(out.size());
  deflate(&stream, Z_FINISH);
  out.resize(stream.total_out);
  deflateEnd(&stream);
  return out;
}

/*! A reply carrying audio segment 1, gzip-compressed, in one MEDIA part. */
Bytes GzipReply(const Bytes& compressed)
{
  Bytes reply;
  Writer header;
  header.Varint(1, 0);
  header.Varint(3, AUDIO_ITAG);
  header.Varint(7, 1);
  header.Varint(9, 1);
  header.Varint(12, 5000);
  AddPart(reply, ump::PART_MEDIA_HEADER, header.Data());
  Bytes media{0};
  media.insert(media.end(), compressed.begin(), compressed.end());
  AddPart(reply, ump::PART_MEDIA, media);
  AddPart(reply, ump::PART_MEDIA_END, {0});
  return reply;
}
} // namespace

TEST(SabrSession, InflatesGzipSegments)
{
  const Bytes segment(5000, 'a');
  FakeTransport transport;
  transport.replies = {GzipReply(GzipBytes(segment))};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  ASSERT_EQ(sink.segments.size(), 1u);
  EXPECT_EQ(sink.segments[0].data, segment);
}

TEST(SabrSession, StopsOnACorruptGzipSegment)
{
  FakeTransport transport;
  transport.replies = {GzipReply({'n', 'o', 't', ' ', 'g', 'z'})};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::FATAL);
  EXPECT_EQ(session.Error().kind, ErrorKind::MALFORMED_REPLY);
  EXPECT_EQ(session.Error().detail, "compressed segment");
}

namespace
{
Bytes ReloadReply(const std::string& token)
{
  Bytes reply = SecondReply();
  Writer params;
  params.String(1, token);
  Writer context;
  context.Message(1, params);
  AddPart(reply, ump::PART_RELOAD_PLAYER_RESPONSE, context.Data());
  return reply;
}
} // namespace

TEST(SabrSession, AsksForAReloadWhenTheServerDoes)
{
  FakeTransport transport;
  transport.replies = {ReloadReply("tok")};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::RELOAD);
  EXPECT_EQ(session.ReloadToken(), "tok");
  EXPECT_EQ(session.Error().kind, ErrorKind::RELOAD_REQUIRED);
  EXPECT_EQ(sink.segments.size(), 2u);
}

TEST(SabrSession, GoesOnFromAReloadWithTheNewAddressAndConfig)
{
  FakeTransport transport;
  transport.replies = {ReloadReply("tok"), SecondReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::RELOAD);
  ReloadInfo info;
  info.url = "https://new.googlevideo.com/videoplayback?expire=1800000000";
  info.ustreamerConfig = {7, 8};
  session.ApplyReload(info);
  EXPECT_TRUE(session.ReloadToken().empty());
  EXPECT_FALSE(session.Error().IsSet());
  EXPECT_EQ(session.ExpiresAt(), 1800000000);
  EXPECT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(transport.urls[1].rfind(info.url, 0), 0u);
  EXPECT_EQ(Fields(transport.bodies[1]).find(5)->second.String(), std::string("\x07\x08"));
}

TEST(SabrSession, ReadsWhenItsAddressExpires)
{
  FakeTransport transport;
  SessionConfig config = Config();
  config.url = "https://example.googlevideo.com/videoplayback?expire=1796929765&id=1";
  Session session(config, transport);
  EXPECT_EQ(session.ExpiresAt(), 1796929765);
  EXPECT_EQ(Session(Config(), transport).ExpiresAt(), 0);
}

namespace
{
const FormatId LOWER_AUDIO{139, 33, ""};

/*! A reply with the lower audio format's init segment and its segment 2. */
Bytes LowerAudioReply()
{
  Bytes reply;
  AddSegment(reply, 0, LOWER_AUDIO.itag, 0, {'a', 'i'});
  AddSegment(reply, 1, LOWER_AUDIO.itag, 2, {'a', '2'});
  return reply;
}

std::vector<uint64_t> InitializedItags(const Bytes& body)
{
  std::vector<uint64_t> itags;
  const auto fields = Fields(body);
  for (auto it = fields.lower_bound(2); it != fields.upper_bound(2); ++it)
  {
    const Bytes format = it->second.Bytes();
    itags.push_back(Fields(format).find(1)->second.value);
  }
  return itags;
}
} // namespace

TEST(SabrSession, SwitchesAudioFormatFromWhereTheOldOneIsHeld)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), LowerAudioReply(), Bytes{}};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  session.SwitchAudioFormat(LOWER_AUDIO);
  EXPECT_EQ(session.AudioFormat(), LOWER_AUDIO);
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);

  const Bytes& request = transport.bodies[1];
  const auto fields = Fields(request);
  const Bytes audio = fields.find(16)->second.Bytes();
  EXPECT_EQ(Fields(audio).find(1)->second.value, 139u);
  const auto durations = BufferedDurationsByItag(request);
  EXPECT_EQ(durations.at(140), 5000u);
  EXPECT_EQ(PlayerTime(request), 5000u);
  EXPECT_EQ(InitializedItags(request), (std::vector<uint64_t>{140, 137}));

  ASSERT_EQ(sink.segments.size(), 6u);
  EXPECT_TRUE(sink.segments[4].init);
  EXPECT_EQ(sink.segments[4].format.itag, 139);
  EXPECT_EQ(sink.segments[4].kind, SegmentKind::AUDIO);

  // The new format's first segment arrived: the old one is forgotten.
  session.Fetch(sink);
  EXPECT_EQ(BufferedDurationsByItag(transport.bodies[2]).count(140), 0u);
}

namespace
{
Bytes RefusalReply(const std::string& type)
{
  Bytes reply;
  Writer error;
  error.String(1, type);
  AddPart(reply, ump::PART_SABR_ERROR, error.Data());
  return reply;
}
} // namespace

TEST(SabrSession, NamesTheStreamWhoseFormatWasRefused)
{
  FakeTransport transport;
  transport.replies = {RefusalReply("sabr.no_audio_selected"),
                       RefusalReply("sabr.no_video_selected")};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::FORMAT_REFUSED);
  EXPECT_EQ(session.RefusedStream(), SegmentKind::AUDIO);
  EXPECT_EQ(session.Error().detail, "sabr.no_audio_selected (0)");
  EXPECT_EQ(session.Fetch(sink), FetchResult::FORMAT_REFUSED);
  EXPECT_EQ(session.RefusedStream(), SegmentKind::VIDEO);
}

TEST(SabrSession, StopsOnOtherRefusals)
{
  FakeTransport transport;
  transport.replies = {RefusalReply("sabr.malformed_config")};
  Session session(Config(), transport);
  RecordingSink sink;
  EXPECT_EQ(session.Fetch(sink), FetchResult::FATAL);
}

namespace
{
/*! A reply with audio segment `sequence` in two MEDIA parts of 2 and 3 bytes. */
Bytes TwoPartReply(int32_t sequence)
{
  Bytes reply;
  Writer header;
  header.Varint(1, 0);
  header.Varint(3, AUDIO_ITAG);
  header.Varint(9, static_cast<uint64_t>(sequence));
  header.Varint(12, 5000);
  AddPart(reply, ump::PART_MEDIA_HEADER, header.Data());
  AddPart(reply, ump::PART_MEDIA, {0, 'a', 'b'});
  AddPart(reply, ump::PART_MEDIA, {0, 'c', 'd', 'e'});
  AddPart(reply, ump::PART_MEDIA_END, {0});
  return reply;
}
} // namespace

TEST(SabrSession, GivesASegmentAsItArrives)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), TwoPartReply(2)};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  sink.progress.clear();
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(sink.progress, (std::vector<std::pair<int32_t, size_t>>{{2, 2}, {2, 5}}));
  EXPECT_EQ(sink.segments.back().data, (Bytes{'a', 'b', 'c', 'd', 'e'}));
}

TEST(SabrSession, GivesNoProgressOfASegmentAlreadyHeld)
{
  FakeTransport transport;
  transport.replies = {FirstReply(), TwoPartReply(1)};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  sink.progress.clear();
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_TRUE(sink.progress.empty());
}

namespace
{
SessionConfig LiveConfig()
{
  SessionConfig config = Config();
  config.url = "https://example.googlevideo.com/videoplayback?id=1&source=yt_live_broadcast";
  return config;
}

Bytes LiveReply()
{
  Bytes reply;
  Writer live;
  live.Varint(3, 3059239);
  live.Varint(4, 15296201333);
  live.Varint(12, 15253001333333);
  live.Varint(13, 1000000);
  live.Varint(14, 15296191333333);
  live.Varint(15, 1000000);
  AddPart(reply, ump::PART_LIVE_METADATA, live.Data());
  Writer seek;
  seek.Varint(1, 15296191333);
  seek.Varint(2, 1000);
  AddPart(reply, ump::PART_SABR_SEEK, seek.Data());
  return reply;
}
} // namespace

TEST(SabrSession, TellsALiveAddress)
{
  EXPECT_TRUE(IsLiveAddress("https://h/videoplayback?source=yt_live_broadcast&id=1"));
  EXPECT_TRUE(IsLiveAddress("https://h/videoplayback?source=yt_premiere_broadcast"));
  EXPECT_FALSE(IsLiveAddress("https://h/videoplayback?source=youtube&id=1"));
  EXPECT_FALSE(IsLiveAddress("https://h/videoplayback?id=1"));
}

TEST(SabrSession, StartsALiveStreamAtTheLiveEdge)
{
  FakeTransport transport;
  transport.replies = {LiveReply(), Bytes{}};
  Session session(LiveConfig(), transport);
  EXPECT_TRUE(session.IsLive());
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(PlayerTime(transport.bodies[0]), static_cast<uint64_t>(LIVE_EDGE_MS));
  // The server moved playback to the edge; the next request asks from there.
  EXPECT_EQ(session.PlayerTimeMs(), 15296191333);
  session.Fetch(sink);
  EXPECT_EQ(PlayerTime(transport.bodies[1]), 15296191333u);
}

TEST(SabrSession, KeepsTheLiveMetadata)
{
  FakeTransport transport;
  transport.replies = {LiveReply()};
  Session session(LiveConfig(), transport);
  RecordingSink sink;
  EXPECT_FALSE(session.Live().has_value());
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  ASSERT_TRUE(session.Live().has_value());
  EXPECT_EQ(session.Live()->headTimeMs, 15296201333);
  EXPECT_EQ(session.Live()->minSeekableMs, 15253001333);
}

TEST(SabrSession, StartsAVideoAtItsBeginning)
{
  FakeTransport transport;
  Session session(Config(), transport);
  EXPECT_FALSE(session.IsLive());
  EXPECT_EQ(session.PlayerTimeMs(), 0);
}

namespace
{
Bytes WithSeek(Bytes reply, int64_t timeMs, int32_t source)
{
  Writer seek;
  seek.Varint(1, static_cast<uint64_t>(timeMs));
  seek.Varint(2, 1000);
  seek.Varint(3, static_cast<uint64_t>(source));
  AddPart(reply, ump::PART_SABR_SEEK, seek.Data());
  return reply;
}
} // namespace

TEST(SabrSession, KeepsWhatIsHeldOnASeekWithinIt)
{
  // Both streams are held from 0 to 5 s; the server moves playback to 2 s.
  FakeTransport transport;
  transport.replies = {WithSeek(FirstReply(), 2000, 11), Bytes{}};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(session.PlayerTimeMs(), 2000);
  EXPECT_EQ(session.BufferedEndMs(), 5000);
  session.Fetch(sink);
  EXPECT_EQ(BufferedDurationsByItag(transport.bodies[1]).at(AUDIO_ITAG), 5000u);
}

TEST(SabrSession, StartsOverOnASeekPastWhatIsHeld)
{
  FakeTransport transport;
  transport.replies = {WithSeek(FirstReply(), 60000, 10)};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(session.PlayerTimeMs(), 60000);
  EXPECT_EQ(session.BufferedEndMs(), 0);
}

TEST(SabrSession, KeepsALivePlayerTimeFromGoingBack)
{
  FakeTransport transport;
  Session live(LiveConfig(), transport);
  live.Seek(10000);
  live.SetPlayerTime(8000);
  EXPECT_EQ(live.PlayerTimeMs(), 10000);
  live.SetPlayerTime(12000);
  EXPECT_EQ(live.PlayerTimeMs(), 12000);
  live.Seek(3000);
  EXPECT_EQ(live.PlayerTimeMs(), 3000);
  Session video(Config(), transport);
  video.SetPlayerTime(8000);
  video.SetPlayerTime(4000);
  EXPECT_EQ(video.PlayerTimeMs(), 4000);
}

TEST(SabrSession, CountsTheMediaTimeAReplyDelivered)
{
  // FirstReply: audio and video init segments, then media segment 1 of each, 5 s long.
  FakeTransport transport;
  transport.replies = {FirstReply()};
  Session session(Config(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_EQ(session.LastReply().mediaSegments, 2);
  EXPECT_EQ(session.LastReply().mediaMs, 5000);
}

namespace
{
/*! A live reply naming head segment `head`, the broadcast ended or not, with segment `sequence` of both
 *  streams when it isn't 0. */
Bytes LiveSegmentReply(int64_t head, bool ended, int32_t sequence)
{
  Bytes reply;
  Writer live;
  live.Varint(3, static_cast<uint64_t>(head));
  live.Varint(4, static_cast<uint64_t>(head) * 5000);
  if (ended)
    live.Varint(8, 1);
  AddPart(reply, ump::PART_LIVE_METADATA, live.Data());
  if (sequence)
  {
    AddSegment(reply, 0, AUDIO_ITAG, sequence, {'a'});
    AddSegment(reply, 1, VIDEO_ITAG, sequence, {'v'});
  }
  return reply;
}
} // namespace

TEST(SabrSession, FinishesALiveStreamWhenTheBroadcastHasEndedAndAllIsHeld)
{
  FakeTransport transport;
  transport.replies = {LiveSegmentReply(3, false, 2), LiveSegmentReply(3, true, 0),
                       LiveSegmentReply(3, true, 3)};
  Session session(LiveConfig(), transport);
  RecordingSink sink;
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_FALSE(session.Finished());
  // Ended, but segment 3, the head, isn't held yet.
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_FALSE(session.Finished());
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_TRUE(session.Finished());
}

TEST(SabrSession, FinishesALiveStreamWhoseHeadStopsAdvancing)
{
  FakeTransport transport;
  transport.replies.push_back(LiveSegmentReply(2, false, 2));
  for (int i = 0; i < 30; ++i)
    transport.replies.push_back(LiveSegmentReply(2, false, 0));
  Session session(LiveConfig(), transport);
  RecordingSink sink;
  for (int i = 0; i < 30; ++i)
  {
    ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
    EXPECT_FALSE(session.Finished());
  }
  ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
  EXPECT_TRUE(session.Finished());
}

TEST(SabrSession, KeepsALiveStreamGoingWhileItsHeadAdvances)
{
  FakeTransport transport;
  for (int i = 2; i < 40; ++i)
    transport.replies.push_back(LiveSegmentReply(i, false, i));
  Session session(LiveConfig(), transport);
  RecordingSink sink;
  for (int i = 2; i < 40; ++i)
  {
    ASSERT_EQ(session.Fetch(sink), FetchResult::OK);
    EXPECT_FALSE(session.Finished());
  }
}

TEST(SabrSession, TimesTheTransferFromTheReplysFirstByte)
{
  sabr::ReplyStats reply;
  reply.elapsed = std::chrono::milliseconds(150);
  reply.waited = std::chrono::milliseconds(110);
  EXPECT_EQ(reply.TransferTime(), std::chrono::milliseconds(40));
}

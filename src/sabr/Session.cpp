/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "Session.h"

#include "ump/PartType.h"
#include "util/Gzip.h"
#include "util/Query.h"

#include <algorithm>
#include <cstdint>

namespace sabr
{

namespace
{
constexpr size_t READ_CHUNK = 64 * 1024;
constexpr int32_t DEFAULT_READAHEAD_MS = 30000;
constexpr int32_t ATTESTATION_REQUIRED = 3;
// MediaHeader compression_type values
constexpr int32_t UNCOMPRESSED = 0;
constexpr int32_t GZIP = 1;
// What YouTube's own players add to a SABR address, besides the request number.
constexpr const char* URL_FLAGS = "&ump=1&srfvp=1&alr=yes";
} // namespace

bool IsLiveAddress(const std::string& url)
{
  std::map<std::string, std::string> query;
  if (!util::ParseQuery(util::QueryOf(url), query))
    return false;
  const auto source = query.find("source");
  return source != query.end() &&
         (source->second == "yt_live_broadcast" || source->second == "yt_premiere_broadcast");
}

Session::Session(SessionConfig config, net::Transport& transport)
  : m_config(std::move(config)),
    m_transport(transport),
    m_url(m_config.url),
    m_expiresAt(AddressExpiry(m_config.url)),
    m_isLive(IsLiveAddress(m_config.url)),
    m_audio(m_config.audioFormat),
    m_video(m_config.videoFormat)
{
  if (m_isLive)
    m_playerTimeMs = LIVE_EDGE_MS;
}

FetchResult Session::Fetch(SegmentSink& sink)
{
  if (m_aborted)
    return FetchResult::ABORTED;
  m_backoffMs = 0;
  m_reloadRequested = false;
  m_formatRefused = false;
  m_pending.clear();
  m_lastReply = ReplyStats();
  m_audioDeliveredMs = 0;
  m_videoDeliveredMs = 0;
  const auto start = std::chrono::steady_clock::now();
  const std::vector<uint8_t> body = EncodeAbrRequest(BuildRequest());
  std::unique_ptr<net::ResponseStream> reply = m_transport.Post(RequestUrl(), body);
  m_lastReply.waited = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - start);
  if (!reply)
  {
    Fail(ErrorKind::REQUEST_FAILED);
    return FetchResult::RETRY;
  }
  const FetchResult result = ReadReply(*reply, sink);
  m_lastReply.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - start);
  return result;
}

void Session::SetPlayerTime(int64_t timeMs)
{
  if (m_isLive && timeMs < m_playerTimeMs)
    return;
  m_playerTimeMs = timeMs;
}

void Session::SetClientState(uint64_t bandwidthEstimate,
                             int32_t width,
                             int32_t height,
                             int32_t stickyHeight)
{
  m_bandwidthEstimate = bandwidthEstimate;
  m_viewportWidth = width;
  m_viewportHeight = height;
  m_stickyResolution = stickyHeight;
}

void Session::SelectVideoFormat(const FormatId& format)
{
  m_video.SwitchTo(format, m_playerTimeMs);
  m_config.videoFormat = format;
}

void Session::SwitchAudioFormat(const FormatId& format)
{
  m_audio.SwitchTo(format, m_playerTimeMs);
  m_config.audioFormat = format;
}

void Session::SelectAudioFormat(const FormatId& format, const std::string& trackId)
{
  m_audioTrackId = trackId;
  m_audio.Replace(format);
  m_config.audioFormat = format;
}

void Session::Seek(int64_t timeMs)
{
  m_audio.ClearBuffered();
  m_video.ClearBuffered();
  m_partials.clear();
  m_playerTimeMs = timeMs;
  m_aborted = false;
}

bool Session::Finished() const
{
  return (m_audio.Current().Finished() && m_video.Current().Finished()) || LiveEnded();
}

/*!
 * Whether a live broadcast is over: the server says it has ended (post_live_dvr), or its newest segment
 * has stayed the same for STALE_HEAD_UPDATES updates (it went offline); and everything up to that segment
 * is held, so nothing more will come.
 */
bool Session::LiveEnded() const
{
  constexpr int STALE_HEAD_UPDATES = 30;
  if (!m_live || !HeldToLiveHead())
    return false;
  return m_live->postLiveDvr || m_staleHeadUpdates >= STALE_HEAD_UPDATES;
}

/*! Whether both streams are held up to the live stream's newest segment. */
bool Session::HeldToLiveHead() const
{
  const auto heldTo = [this](const StreamFormats& stream)
  {
    const FormatState& format = stream.Current();
    return format.HasBuffered() && format.LastSequence() >= m_live->headSequenceNumber;
  };
  return heldTo(m_audio) && heldTo(m_video);
}

int64_t Session::BufferedEndMs() const
{
  if (Finished())
    return DurationMs();
  if (!m_audio.Held() || !m_video.Held())
    return 0;
  return std::min(m_audio.Current().Finished() ? INT64_MAX : m_audio.HeldEndMs(),
                  m_video.Current().Finished() ? INT64_MAX : m_video.HeldEndMs());
}

/*! The player time to send: during a switch, no earlier than where the old format is held to. */
int64_t Session::RequestTimeMs() const
{
  int64_t timeMs = m_playerTimeMs;
  for (const StreamFormats* stream : {&m_audio, &m_video})
  {
    if (stream->Switching())
      timeMs = std::max(timeMs, stream->SwitchStartMs());
  }
  return timeMs;
}

int64_t Session::DurationMs() const
{
  const FormatState& audio = m_audio.Current();
  const FormatState& video = m_video.Current();
  return std::max(audio.HasMetadata() ? audio.EndTimeMs() : 0,
                  video.HasMetadata() ? video.EndTimeMs() : 0);
}

int32_t Session::TargetReadaheadMs() const
{
  const int32_t target = std::max(m_policy.targetAudioReadaheadMs, m_policy.targetVideoReadaheadMs);
  return target > 0 ? target : DEFAULT_READAHEAD_MS;
}

AbrRequest Session::BuildRequest() const
{
  AbrRequest request;
  request.playerTimeMs = RequestTimeMs();
  if (m_viewportWidth && m_viewportHeight)
  {
    request.viewportWidth = m_viewportWidth;
    request.viewportHeight = m_viewportHeight;
  }
  request.bandwidthEstimate = m_bandwidthEstimate;
  request.stickyResolution = m_stickyResolution;
  request.audioTrackId = m_audioTrackId;
  request.ustreamerConfig = m_config.ustreamerConfig;
  request.initializedFormats = InitializedFormats();
  request.bufferedRanges = BufferedRanges();
  request.partialSegments = PartialSegments();
  request.audioFormats = {m_config.audioFormat};
  request.videoFormats = {m_config.videoFormat};
  request.client = m_config.client;
  request.poToken = m_config.poToken;
  request.playbackCookie = m_playbackCookie;
  request.contexts = m_contexts.ToSend();
  request.unsentContextTypes = m_contexts.Unsent();
  return request;
}

std::vector<BufferedRange> Session::BufferedRanges() const
{
  std::vector<BufferedRange> ranges;
  m_audio.AddBufferedRanges(ranges);
  m_video.AddBufferedRanges(ranges);
  return ranges;
}

std::vector<PartialSegment> Session::PartialSegments() const
{
  std::vector<PartialSegment> segments;
  for (const PendingSegment& partial : m_partials)
  {
    PartialSegment segment;
    segment.formatId =
        partial.header.formatId.itag
            ? partial.header.formatId
            : FormatId{partial.header.itag, partial.header.lastModified, partial.header.xtags};
    segment.sequenceNumber = partial.header.sequenceNumber;
    segment.timeRange = partial.header.timeRange;
    segment.offset = static_cast<int64_t>(partial.data.size());
    segments.push_back(segment);
  }
  return segments;
}

/*! Keeps the media segments a cut-off reply left part-way, for the next request to resume. */
void Session::KeepPartialSegments()
{
  m_partials.clear();
  for (auto& [headerId, pending] : m_pending)
  {
    if (!pending.header.isInitSegment && !pending.data.empty())
      m_partials.push_back(std::move(pending));
  }
}

/*!
 * A media header's segment: the kept part of it when the server resumes it from exactly where that part
 * ends, a fresh one otherwise (and a kept part it starts over is dropped).
 */
Session::PendingSegment Session::ResumeOrStart(const MediaHeader& header)
{
  for (auto partial = m_partials.begin(); partial != m_partials.end(); ++partial)
  {
    if (partial->header.itag != header.itag ||
        partial->header.sequenceNumber != header.sequenceNumber)
      continue;
    PendingSegment resumed = std::move(*partial);
    m_partials.erase(partial);
    if (header.offsetFromStartOfSegment == static_cast<int64_t>(resumed.data.size()))
    {
      resumed.header.headerId = header.headerId;
      return resumed;
    }
    break;
  }
  return PendingSegment{header, {}};
}

std::vector<FormatId> Session::InitializedFormats() const
{
  std::vector<FormatId> formats;
  m_audio.AddInitializedFormats(formats);
  m_video.AddInitializedFormats(formats);
  return formats;
}

std::string Session::RequestUrl()
{
  return m_url + "&rn=" + std::to_string(++m_requestNumber) + URL_FLAGS;
}

FetchResult Session::ReadReply(net::ResponseStream& reply, SegmentSink& sink)
{
  ump::PartParser parser;
  std::vector<uint8_t> chunk(READ_CHUNK);
  ump::Part part;
  int read;
  while (!m_aborted && (read = reply.Read(chunk.data(), chunk.size())) > 0)
  {
    m_lastReply.bytes += static_cast<uint64_t>(read);
    parser.Feed(chunk.data(), static_cast<size_t>(read));
    while (parser.Next(part))
    {
      if (!HandlePart(part, sink))
        return m_formatRefused ? FetchResult::FORMAT_REFUSED : FetchResult::FATAL;
    }
  }
  if (m_aborted)
    return FetchResult::ABORTED;
  const bool cutShort = read < 0 || parser.Pending() > 0;
  if (m_reloadRequested)
  {
    if (cutShort)
      KeepPartialSegments();
    Fail(ErrorKind::RELOAD_REQUIRED);
    return FetchResult::RELOAD;
  }
  if (cutShort)
  {
    KeepPartialSegments();
    Fail(ErrorKind::REPLY_CUT_SHORT);
    return FetchResult::RETRY;
  }
  // A kept part this reply didn't resume or start over is fetched whole from now on.
  m_partials.clear();
  return FetchResult::OK;
}

bool Session::HandlePart(const ump::Part& part, SegmentSink& sink)
{
  switch (part.type)
  {
    case ump::PART_MEDIA_HEADER:
      return OnMediaHeader(part.payload);
    case ump::PART_MEDIA:
      return OnMedia(part.payload, sink);
    case ump::PART_MEDIA_END:
      return OnMediaEnd(part.payload, sink);
    case ump::PART_FORMAT_INITIALIZATION_METADATA:
      return OnFormatInitializationMetadata(part.payload);
    case ump::PART_NEXT_REQUEST_POLICY:
      return OnNextRequestPolicy(part.payload);
    case ump::PART_SABR_REDIRECT:
      return OnSabrRedirect(part.payload);
    case ump::PART_SABR_ERROR:
      return OnSabrError(part.payload);
    case ump::PART_SABR_SEEK:
      return OnSabrSeek(part.payload);
    case ump::PART_LIVE_METADATA:
      return OnLiveMetadata(part.payload);
    case ump::PART_RELOAD_PLAYER_RESPONSE:
      return OnReloadPlayerResponse(part.payload);
    case ump::PART_STREAM_PROTECTION_STATUS:
      return OnStreamProtectionStatus(part.payload);
    case ump::PART_SABR_CONTEXT_UPDATE:
      return OnSabrContextUpdate(part.payload);
    case ump::PART_SABR_CONTEXT_SENDING_POLICY:
      return OnSabrContextSendingPolicy(part.payload);
    default:
      return true;
  }
}

bool Session::OnMediaHeader(const std::vector<uint8_t>& payload)
{
  MediaHeader header;
  if (!DecodeMediaHeader(payload, header))
    return Fail(ErrorKind::MALFORMED_REPLY, "media header");
  if (header.compression != UNCOMPRESSED && header.compression != GZIP)
    return Fail(ErrorKind::COMPRESSED_SEGMENTS);
  m_pending[header.headerId] = ResumeOrStart(header);
  return true;
}

bool Session::OnMedia(const std::vector<uint8_t>& payload, SegmentSink& sink)
{
  MediaChunk chunk;
  if (!DecodeMediaChunk(payload, chunk))
    return Fail(ErrorKind::MALFORMED_REPLY, "media part");
  const auto pending = m_pending.find(chunk.headerId);
  if (pending == m_pending.end())
    return true;
  pending->second.data.insert(pending->second.data.end(), payload.begin() + chunk.dataOffset,
                              payload.end());
  ReportProgress(pending->second, sink);
  return true;
}

/*!
 * Gives the sink a media segment so far, so its first frames can play before the rest arrives: not an
 * init segment, a compressed one (only readable whole), or one of a format not playing or already held.
 */
void Session::ReportProgress(const PendingSegment& segment, SegmentSink& sink)
{
  const MediaHeader& header = segment.header;
  if (header.isInitSegment || header.compression != UNCOMPRESSED)
    return;
  const FormatState* format = FindFormat(header.formatId.itag ? header.formatId.itag : header.itag);
  if (!format || format->Holds(header.sequenceNumber))
    return;
  sink.OnMediaProgress(KindOf(format), format->Id(), header, segment.data);
}

bool Session::OnMediaEnd(const std::vector<uint8_t>& payload, SegmentSink& sink)
{
  MediaChunk chunk;
  if (!DecodeMediaChunk(payload, chunk))
    return Fail(ErrorKind::MALFORMED_REPLY, "media end");
  const auto pending = m_pending.find(chunk.headerId);
  if (pending == m_pending.end())
    return true;
  if (!Uncompress(pending->second))
    return Fail(ErrorKind::MALFORMED_REPLY, "compressed segment");
  Deliver(pending->second, sink);
  m_pending.erase(pending);
  return true;
}

/*! Inflates a gzip-compressed segment in place; false when it can't be inflated. */
bool Session::Uncompress(PendingSegment& segment)
{
  if (segment.header.compression != GZIP)
    return true;
  std::vector<uint8_t> inflated;
  if (!util::Gunzip(segment.data, inflated))
    return false;
  segment.data = std::move(inflated);
  segment.header.compression = UNCOMPRESSED;
  return true;
}

/*! Adds a delivered media segment to the last reply's count and the media time it covers. */
void Session::CountDelivered(int64_t durationMs, SegmentKind kind)
{
  ++m_lastReply.mediaSegments;
  int64_t& delivered = kind == SegmentKind::AUDIO ? m_audioDeliveredMs : m_videoDeliveredMs;
  delivered += durationMs;
  m_lastReply.mediaMs = std::max(m_audioDeliveredMs, m_videoDeliveredMs);
}

void Session::Deliver(const PendingSegment& segment, SegmentSink& sink)
{
  const MediaHeader& header = segment.header;
  FormatState* format = FindFormat(header.formatId.itag ? header.formatId.itag : header.itag);
  if (!format)
    return;
  if (header.isInitSegment)
  {
    if (!format->Initialized())
    {
      format->MarkInitialized();
      sink.OnInitSegment(KindOf(format), format->Id(), segment.data);
    }
    return;
  }
  if (!format->AddSegment(header))
    return;
  StreamFor(format).EndSwitch();
  CountDelivered(format->DurationOf(header), KindOf(format));
  sink.OnMediaSegment(KindOf(format), format->Id(), header, segment.data);
}

bool Session::OnFormatInitializationMetadata(const std::vector<uint8_t>& payload)
{
  FormatInitializationMetadata metadata;
  if (!DecodeFormatInitializationMetadata(payload, metadata))
    return Fail(ErrorKind::MALFORMED_REPLY, "format metadata");
  if (FormatState* format = FindFormat(metadata.formatId.itag))
    format->SetMetadata(metadata);
  return true;
}

bool Session::OnNextRequestPolicy(const std::vector<uint8_t>& payload)
{
  NextRequestPolicy policy;
  if (!DecodeNextRequestPolicy(payload, policy))
    return Fail(ErrorKind::MALFORMED_REPLY, "request policy");
  m_policy = policy;
  m_backoffMs = policy.backoffTimeMs;
  if (!policy.playbackCookie.empty())
    m_playbackCookie = policy.playbackCookie;
  return true;
}

bool Session::OnSabrRedirect(const std::vector<uint8_t>& payload)
{
  SabrRedirect redirect;
  if (!DecodeSabrRedirect(payload, redirect) || redirect.url.empty())
    return Fail(ErrorKind::MALFORMED_REPLY, "redirect");
  SetUrl(redirect.url);
  return true;
}

bool Session::OnReloadPlayerResponse(const std::vector<uint8_t>& payload)
{
  ReloadPlayerResponse reload;
  if (!DecodeReloadPlayerResponse(payload, reload))
    return Fail(ErrorKind::MALFORMED_REPLY, "reload request");
  m_reloadRequested = true;
  m_reloadToken = reload.token;
  return true;
}

void Session::ApplyReload(const ReloadInfo& info)
{
  SetUrl(info.url);
  m_config.ustreamerConfig = info.ustreamerConfig;
  if (!info.poToken.empty())
    m_config.poToken = info.poToken;
  m_contexts = ContextStore();
  m_reloadToken.clear();
  m_error = sabr::Error();
}

void Session::SetUrl(const std::string& url)
{
  m_url = url;
  m_expiresAt = AddressExpiry(url);
}

bool Session::OnSabrError(const std::vector<uint8_t>& payload)
{
  SabrError error;
  DecodeSabrError(payload, error);
  if (error.type == "sabr.no_audio_selected" || error.type == "sabr.no_video_selected")
  {
    m_formatRefused = true;
    m_refusedStream =
        error.type == "sabr.no_audio_selected" ? SegmentKind::AUDIO : SegmentKind::VIDEO;
  }
  return Fail(ErrorKind::SERVER_REFUSED, error.type + " (" + std::to_string(error.code) + ")");
}

bool Session::OnLiveMetadata(const std::vector<uint8_t>& payload)
{
  LiveMetadata live;
  if (!DecodeLiveMetadata(payload, live))
    return Fail(ErrorKind::MALFORMED_REPLY, "live metadata");
  const bool sameHead = m_live && m_live->headSequenceNumber == live.headSequenceNumber;
  m_staleHeadUpdates = sameHead ? m_staleHeadUpdates + 1 : 0;
  m_live = live;
  return true;
}

bool Session::OnSabrSeek(const std::vector<uint8_t>& payload)
{
  SabrSeek seek;
  if (!DecodeSabrSeek(payload, seek))
    return Fail(ErrorKind::MALFORMED_REPLY, "seek");
  // A seek within what is held (a live stream's answer to a format switch moves playback to the new
  // format's segment boundary) keeps it: dropping it makes the server send it again, and seek again.
  const int64_t target = seek.TimeMs();
  if (m_audio.Holds(target) && m_video.Holds(target))
  {
    m_playerTimeMs = target;
    return true;
  }
  Seek(target);
  return true;
}

bool Session::OnStreamProtectionStatus(const std::vector<uint8_t>& payload)
{
  StreamProtectionStatus status;
  if (!DecodeStreamProtectionStatus(payload, status))
    return Fail(ErrorKind::MALFORMED_REPLY, "protection status");
  ReportProtectionStatus(status.status);
  if (status.status == ATTESTATION_REQUIRED)
    return Fail(ErrorKind::PO_TOKEN_REQUIRED);
  return true;
}

/*! Tells the listener a status that differs from the last one. */
void Session::ReportProtectionStatus(int32_t status)
{
  if (status == m_protectionStatus)
    return;
  m_protectionStatus = status;
  if (m_protectionListener)
    m_protectionListener(status, m_playerTimeMs);
}

bool Session::OnSabrContextUpdate(const std::vector<uint8_t>& payload)
{
  SabrContextUpdate update;
  if (!DecodeSabrContextUpdate(payload, update))
    return Fail(ErrorKind::MALFORMED_REPLY, "context update");
  m_contexts.Update(update);
  return true;
}

bool Session::OnSabrContextSendingPolicy(const std::vector<uint8_t>& payload)
{
  SabrContextSendingPolicy policy;
  if (!DecodeSabrContextSendingPolicy(payload, policy))
    return Fail(ErrorKind::MALFORMED_REPLY, "context policy");
  m_contexts.ApplyPolicy(policy);
  return true;
}

SegmentKind Session::KindOf(const FormatState* format) const
{
  return format == &m_audio.Current() ? SegmentKind::AUDIO : SegmentKind::VIDEO;
}

FormatState* Session::FindFormat(int32_t itag)
{
  if (m_audio.Current().Matches(itag))
    return &m_audio.Current();
  if (m_video.Current().Matches(itag))
    return &m_video.Current();
  return nullptr;
}

StreamFormats& Session::StreamFor(const FormatState* format)
{
  return format == &m_audio.Current() ? m_audio : m_video;
}

bool Session::Fail(ErrorKind kind, const std::string& detail)
{
  m_error = sabr::Error{kind, detail};
  return false;
}

} // namespace sabr

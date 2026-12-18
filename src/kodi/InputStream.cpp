/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "InputStream.h"

#include "ErrorMessage.h"
#include "StreamInfo.h"
#include "sabr/Properties.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>

#include <kodi/Filesystem.h>
#include <kodi/General.h>
#include <kodi/gui/General.h>

namespace sabr
{

namespace
{

constexpr std::chrono::milliseconds TRACK_TIMEOUT{20000};
constexpr std::chrono::milliseconds PACKET_WAIT{100};
constexpr const char* LOG_PREFIX = "inputstream.sabr: ";
/*! The notice shown while a new player version is prepared (see NSolver.h). */
constexpr uint32_t PREPARING_MESSAGE = 30015;

/*! A whole file's bytes; false when it can't be read or is empty. */
bool ReadFileText(const std::string& path, std::string& text)
{
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return false;
  text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return !text.empty();
}

} // namespace

CInputStream::CInputStream(const kodi::addon::IInstanceInfo& instance)
  : kodi::addon::CInstanceInputStream(instance)
{
}

CInputStream::~CInputStream()
{
  Close();
}

/*! Kodi asks after Open(), so a live stream can add its times (ITIME). */
void CInputStream::GetCapabilities(kodi::addon::InputstreamCapabilities& capabilities)
{
  uint32_t mask = INPUTSTREAM_SUPPORTS_IDEMUX | INPUTSTREAM_SUPPORTS_IDISPLAYTIME |
                  INPUTSTREAM_SUPPORTS_SEEK | INPUTSTREAM_SUPPORTS_PAUSE;
  if (m_session && m_session->IsLive())
    mask |= INPUTSTREAM_SUPPORTS_ITIME;
  capabilities.SetMask(mask);
}

bool CInputStream::IsRealTimeStream()
{
  return m_session && m_session->IsLive();
}

bool CInputStream::GetTimes(kodi::addon::InputstreamTimes& times)
{
  const std::optional<LiveMetadata> live = m_downloader ? m_downloader->LiveWindow() : std::nullopt;
  if (!live || live->maxSeekableMs <= live->minSeekableMs)
    return false;
  // Kodi's times are microseconds (DVD_TIME_BASE); the window's start is shown as 0.
  constexpr double MICROSECONDS_PER_MS = 1000.0;
  times.SetPtsStart(static_cast<double>(live->minSeekableMs) * MICROSECONDS_PER_MS);
  times.SetPtsBegin(static_cast<double>(live->minSeekableMs) * MICROSECONDS_PER_MS);
  times.SetPtsEnd(static_cast<double>(live->maxSeekableMs) * MICROSECONDS_PER_MS);
  // The wall clock at the window's start, from the head's.
  const int64_t startWallMs = live->wallTimeMs - (live->headTimeMs - live->minSeekableMs);
  times.SetStartTime(static_cast<time_t>(startWallMs / 1000));
  return true;
}

bool CInputStream::Open(const kodi::addon::InputstreamProperty& props)
{
  m_errorReported = false;
  if (!StartDownload(props))
    return false;
  if (!m_downloader->WaitForTracks(TRACK_TIMEOUT))
  {
    ReportError(m_downloader->Failed() ? m_downloader->Error()
                                       : Error{ErrorKind::TRACKS_TIMEOUT, ""});
    Close();
    return false;
  }
  if (!CheckCodecs())
  {
    Close();
    return false;
  }
  kodi::Log(ADDON_LOG_INFO, "%splaying itags %d and %d", LOG_PREFIX, m_session->Audio().Id().itag,
            m_session->Video().Id().itag);
  return true;
}

void CInputStream::Close()
{
  if (m_downloader)
    m_downloader->Stop();
  m_downloader.reset();
  m_demuxer.reset();
  m_session.reset();
  m_nResolver.reset();
  m_transport.reset();
}

bool CInputStream::GetStreamIds(std::vector<unsigned int>& ids)
{
  ids = {demux::STREAM_VIDEO, demux::STREAM_AUDIO};
  for (size_t track = 1; track < m_audioTracks.size(); ++track)
    ids.push_back(static_cast<unsigned int>(AudioStreamId(track)));
  return true;
}

/*! Video, or an audio stream: every audio track is described with the playing track's format. */
bool CInputStream::GetStream(int streamid, kodi::addon::InputstreamInfo& info)
{
  const demux::StreamId stream =
      streamid == demux::STREAM_VIDEO ? demux::STREAM_VIDEO : demux::STREAM_AUDIO;
  media::TrackInfo track;
  if (!m_demuxer || !m_demuxer->Track(stream, track))
    return false;
  DescribeTrack(track, info);
  if (IsAudioTrackStream(streamid))
    DescribeAudioTrack(m_audioTracks[streamid - demux::STREAM_AUDIO], info);
  return true;
}

bool CInputStream::OpenStream(int streamid)
{
  if (!IsAudioTrackStream(streamid) || streamid == m_audioStreamId || !m_downloader)
    return true;
  const AudioTrack& track = m_audioTracks[streamid - demux::STREAM_AUDIO];
  kodi::Log(ADDON_LOG_INFO, "%sswitching audio to track %s", LOG_PREFIX, track.id.c_str());
  m_audioStreamId = streamid;
  m_downloader->ChangeAudioTrack(track.id);
  return true;
}

int CInputStream::AudioStreamId(size_t trackIndex) const
{
  return demux::STREAM_AUDIO + static_cast<int>(trackIndex);
}

bool CInputStream::IsAudioTrackStream(int streamid) const
{
  return streamid >= demux::STREAM_AUDIO && streamid < AudioStreamId(m_audioTracks.size());
}

/*! The playing audio's stream is the track of the format playback starts with, named to the server. */
void CInputStream::StartWithAudioTrack(const FormatId& format,
                                       const std::vector<AudioTrack>& formats)
{
  const auto start = std::find_if(formats.begin(), formats.end(), [&format](const AudioTrack& entry)
                                  { return entry.format == format; });
  if (start == formats.end())
    return;
  for (size_t track = 0; track < m_audioTracks.size(); ++track)
  {
    if (m_audioTracks[track].id == start->id)
      m_audioStreamId = AudioStreamId(track);
  }
  m_downloader->SelectAudioTrack(*start);
}

DEMUX_PACKET* CInputStream::DemuxRead()
{
  if (!m_demuxer)
    return nullptr;
  demux::Packet packet;
  switch (m_demuxer->WaitForPacket(packet, PACKET_WAIT))
  {
    case demux::ReadResult::PACKET:
      return ToDemuxPacket(packet);
    case demux::ReadResult::STREAM_CHANGE:
      return StreamChangePacket();
    case demux::ReadResult::WAITING:
      return AllocateDemuxPacket(0);
    case demux::ReadResult::ENDED:
    default:
      if (m_downloader->Failed())
        ReportError(m_downloader->Error());
      return nullptr;
  }
}

bool CInputStream::DemuxSeekTime(double time, bool backwards, double& startpts)
{
  if (!m_downloader)
    return false;
  // Kodi asks for a time before the start when a step back is longer than the time played
  const int64_t timeMs = std::max<int64_t>(static_cast<int64_t>(time), 0);
  m_downloader->Seek(timeMs);
  m_lastPtsMs = timeMs;
  startpts = static_cast<double>(timeMs) * 1000;
  return true;
}

void CInputStream::SetVideoResolution(unsigned int width, unsigned int height)
{
  m_displayWidth = width;
  m_displayHeight = height;
  if (m_downloader)
    m_downloader->SetDisplaySize(width, height);
}

void CInputStream::SetVideoResolution(unsigned int width,
                                      unsigned int height,
                                      unsigned int maxWidth,
                                      unsigned int maxHeight)
{
  const bool switchesMode =
      kodi::gui::GetAdjustRefreshRateStatus() != ADJUST_REFRESHRATE_STATUS_OFF;
  const player::DisplaySize size =
      player::ChooseDisplaySize({width, height}, {maxWidth, maxHeight}, switchesMode);
  SetVideoResolution(size.width, size.height);
}

void CInputStream::LogAudioQualitySwitch(const AudioTrack& format, uint64_t bytesPerSecond)
{
  kodi::Log(ADDON_LOG_INFO, "%sswitching audio to itag %d (%u kbit/s) at %llu kbit/s estimated",
            LOG_PREFIX, format.format.itag, format.bitrate / 1000,
            static_cast<unsigned long long>(bytesPerSecond * 8 / 1000));
}

/*! Logs a change of the server's stream protection status, at debug level, for diagnosing PO token refusals. */
void CInputStream::LogProtectionStatus(int32_t status, int64_t playerTimeMs)
{
  const char* meaning = status == 1   ? "fine"
                        : status == 2 ? "attestation pending"
                        : status == 3 ? "attestation required"
                                      : "unknown";
  kodi::Log(ADDON_LOG_DEBUG, "%sstream protection status %d (%s) at %lld ms", LOG_PREFIX, status,
            meaning, static_cast<long long>(playerTimeMs));
}

void CInputStream::LogQualitySwitch(const VideoCandidate& format, uint64_t bytesPerSecond)
{
  kodi::Log(ADDON_LOG_INFO, "%sswitching video to itag %d (%ux%u) at %llu kbit/s estimated",
            LOG_PREFIX, format.format.itag, format.width, format.height,
            static_cast<unsigned long long>(bytesPerSecond * 8 / 1000));
}

int CInputStream::GetTotalTime()
{
  return m_downloader ? static_cast<int>(m_downloader->DurationMs()) : 0;
}

/*! Reads the properties and starts the download thread; false (reported) when they are unusable. */
bool CInputStream::StartDownload(const kodi::addon::InputstreamProperty& props)
{
  PlaybackProperties playback;
  Error error;
  if (!ReadProperties(props.GetURL(), props.GetProperties(), playback, error))
  {
    ReportError(error);
    return false;
  }
  m_transport = std::make_unique<KodiTransport>(playback.userAgent);
  if (!SolveAddressN(playback))
    return false;
  m_session = std::make_unique<Session>(playback.session, *m_transport);
  m_session->SetProtectionListener(&CInputStream::LogProtectionStatus);
  m_demuxer = std::make_unique<demux::Demuxer>();
  m_downloader = std::make_unique<player::Downloader>(*m_session, *m_demuxer);
  m_downloader->SetVideoCandidates(playback.videoCandidates, &CInputStream::LogQualitySwitch);
  m_audioTracks = DistinctTracks(playback.audioTracks);
  m_downloader->SetAudioFormats(playback.audioTracks, &CInputStream::LogAudioQualitySwitch);
  StartWithAudioTrack(playback.session.audioFormat, playback.audioTracks);
  m_downloader->SetDisplaySize(m_displayWidth, m_displayHeight);
  m_downloader->SetMaxBandwidth(playback.maxBandwidth);
  if (!playback.reloadUrl.empty())
    m_downloader->SetReloader(MakeReloader(playback.reloadUrl));
  m_downloader->Start();
  return true;
}

/*! Reloads through the caller's reload address, logging each attempt. */
player::Reloader CInputStream::MakeReloader(const std::string& reloadUrl)
{
  return [this, reloadUrl](ReloadReason reason, const std::string& token, ReloadInfo& info)
  {
    const bool reloaded =
        RequestReload(*m_transport, reloadUrl, reason, token, info) && SolveReloadedN(info);
    kodi::Log(reloaded ? ADDON_LOG_INFO : ADDON_LOG_ERROR, "inputstream.sabr: reload (%s) %s",
              reason == ReloadReason::REQUESTED ? "the server asked"
                                                : "address expiring or failing",
              reloaded ? "done" : "failed");
    return reloaded;
  };
}

/*! A resolver for the caller's player script, with the solver shipped in resources/ejs; null without it. */
std::unique_ptr<NResolver> CInputStream::MakeNResolver(const std::string& playerUrl)
{
  SolverScripts scripts;
  if (!ReadFileText(kodi::addon::GetAddonPath("resources/ejs/lib.min.js"), scripts.lib) ||
      !ReadFileText(kodi::addon::GetAddonPath("resources/ejs/core.min.js"), scripts.core))
    return nullptr;
  const std::string folder = kodi::addon::GetUserPath("players");
  kodi::vfs::CreateDirectory(folder);
  return std::make_unique<NResolver>(std::move(scripts), PlayerCache(folder), *m_transport,
                                     playerUrl, &CInputStream::AnnouncePreparing);
}

/*! Solves the address's `n` when the caller named a player script; false (reported) when it can't. */
bool CInputStream::SolveAddressN(PlaybackProperties& playback)
{
  if (playback.playerUrl.empty())
    return true;
  m_nResolver = MakeNResolver(playback.playerUrl);
  std::string error = "the solver's scripts are missing";
  const auto started = std::chrono::steady_clock::now();
  std::string resolved;
  if (!m_nResolver || !m_nResolver->Resolve(playback.session.url, resolved, error))
  {
    ReportError(Error{ErrorKind::N_UNSOLVED, error});
    return false;
  }
  const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  if (resolved != playback.session.url)
    kodi::Log(ADDON_LOG_INFO, "%ssolved n in %lld ms", LOG_PREFIX,
              static_cast<long long>(took.count()));
  playback.session.url = resolved;
  return true;
}

/*! Solves a reloaded address's `n`, when playback solves them; false (logged) when it can't. */
bool CInputStream::SolveReloadedN(ReloadInfo& info)
{
  if (!m_nResolver)
    return true;
  std::string resolved;
  std::string error;
  if (!m_nResolver->Resolve(info.url, resolved, error))
  {
    kodi::Log(ADDON_LOG_ERROR, "%s%s", LOG_PREFIX,
              Describe(Error{ErrorKind::N_UNSOLVED, error}).c_str());
    return false;
  }
  info.url = resolved;
  return true;
}

/*! Tells the viewer why playback takes a while to start: a new player version is being prepared. */
void CInputStream::AnnouncePreparing()
{
  kodi::Log(ADDON_LOG_INFO, "%spreparing a new player version", LOG_PREFIX);
  kodi::QueueNotification(QUEUE_INFO, "", kodi::addon::GetLocalizedString(PREPARING_MESSAGE));
}

/*! Whether Kodi can decode both streams; reports the first it can't. */
bool CInputStream::CheckCodecs()
{
  for (demux::StreamId stream : {demux::STREAM_VIDEO, demux::STREAM_AUDIO})
  {
    media::TrackInfo track;
    m_demuxer->Track(stream, track);
    if (track.codec.empty())
    {
      ReportError(Error{stream == demux::STREAM_VIDEO ? ErrorKind::VIDEO_CODEC_UNSUPPORTED
                                                      : ErrorKind::AUDIO_CODEC_UNSUPPORTED,
                        ""});
      return false;
    }
  }
  return true;
}

/*! A packet telling Kodi a stream's description changed, so it asks GetStream() again. */
DEMUX_PACKET* CInputStream::StreamChangePacket()
{
  DEMUX_PACKET* packet = AllocateDemuxPacket(0);
  if (packet)
    packet->iStreamId = DEMUX_SPECIALID_STREAMCHANGE;
  kodi::Log(ADDON_LOG_INFO, "%sa stream's format changed", LOG_PREFIX);
  return packet;
}

DEMUX_PACKET* CInputStream::ToDemuxPacket(const demux::Packet& packet)
{
  DEMUX_PACKET* out = AllocateDemuxPacket(static_cast<int>(packet.data.size()));
  if (!out)
    return nullptr;
  std::memcpy(out->pData, packet.data.data(), packet.data.size());
  out->iSize = static_cast<int>(packet.data.size());
  out->iStreamId = packet.stream == demux::STREAM_AUDIO ? m_audioStreamId.load() : packet.stream;
  out->dts = static_cast<double>(packet.dtsUs);
  out->pts = static_cast<double>(packet.ptsUs);
  out->duration = static_cast<double>(packet.durationUs);
  out->dispTime = static_cast<int>(packet.ptsUs / 1000);
  out->recoveryPoint = packet.keyframe;
  m_lastPtsMs = packet.ptsUs / 1000;
  m_downloader->SetPlayerTime(m_lastPtsMs);
  return out;
}

void CInputStream::ReportError(const Error& error)
{
  if (m_errorReported)
    return;
  m_errorReported = true;
  kodi::Log(ADDON_LOG_ERROR, "%s%s", LOG_PREFIX, Describe(error).c_str());
  kodi::QueueNotification(QUEUE_ERROR, kodi::addon::GetAddonInfo("name"), LocalizedMessage(error));
}

} // namespace sabr

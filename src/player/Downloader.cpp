/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "Downloader.h"

#include <algorithm>
#include <cstdlib>

namespace sabr::player
{

namespace
{
constexpr int MAX_RETRIES = 3;
constexpr int MAX_RELOADS = 2;
// How long before the address expires to reload, in seconds.
constexpr int64_t EXPIRY_MARGIN = 60;
constexpr std::chrono::milliseconds TRACK_POLL{50};

/*! The index of the format with the bitrate nearest `bitrate` (the lower of two as near). */
template<typename Format>
size_t NearestBitrate(const std::vector<Format>& formats, uint32_t bitrate)
{
  const auto distance = [bitrate](const Format& format)
  { return std::llabs(static_cast<int64_t>(format.bitrate) - static_cast<int64_t>(bitrate)); };
  size_t nearest = 0;
  for (size_t i = 1; i < formats.size(); ++i)
  {
    const bool nearer = distance(formats[i]) < distance(formats[nearest]) ||
                        (distance(formats[i]) == distance(formats[nearest]) &&
                         formats[i].bitrate < formats[nearest].bitrate);
    if (nearer)
      nearest = i;
  }
  return nearest;
}

/*! Removes the entry for `format`; false when there is none. */
template<typename Format>
bool Remove(std::vector<Format>& formats, const FormatId& format)
{
  const auto found = std::find_if(formats.begin(), formats.end(), [&format](const Format& entry)
                                  { return entry.format == format; });
  if (found == formats.end())
    return false;
  formats.erase(found);
  return true;
}
} // namespace

Downloader::Downloader(Session& session, demux::Demuxer& demuxer, DownloaderTiming timing)
  : m_session(session), m_demuxer(demuxer), m_timing(timing)
{
}

Downloader::~Downloader()
{
  Stop();
}

void Downloader::Start()
{
  ApplyAudioTrack();
  m_stop = false;
  m_retries = 0;
  m_thread = std::thread(&Downloader::Run, this);
}

void Downloader::Stop()
{
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_stop = true;
  }
  m_session.Abort();
  m_wake.notify_all();
  if (m_thread.joinable())
    m_thread.join();
}

void Downloader::Seek(int64_t timeMs)
{
  Stop();
  m_session.Seek(timeMs);
  m_demuxer.Clear(timeMs * 1000);
  // Kodi's big steps can land past the end, where the server sends nothing however often it's asked.
  const int64_t durationMs = m_durationMs;
  if (durationMs > 0 && timeMs >= durationMs)
    return m_demuxer.SetEnded();
  Start();
}

void Downloader::SetVideoCandidates(std::vector<VideoCandidate> candidates,
                                    QualityListener listener)
{
  const FormatId& playing = m_session.VideoFormat();
  const auto current =
      std::find_if(candidates.begin(), candidates.end(), [&playing](const VideoCandidate& candidate)
                   { return candidate.format == playing; });
  m_currentCandidate = current == candidates.end() ? 0 : current - candidates.begin();
  m_candidates = std::move(candidates);
  m_onQuality = std::move(listener);
}

void Downloader::SetAudioFormats(std::vector<AudioTrack> formats, AudioQualityListener listener)
{
  m_audioFormats = std::move(formats);
  m_onAudioQuality = std::move(listener);
}

void Downloader::SelectAudioTrack(const AudioTrack& format)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_pendingAudioTrack = format;
  m_pendingKeepsQuality = false;
}

void Downloader::ChangeAudioTrack(const std::string& trackId)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_pendingAudioTrack = AudioTrack();
  m_pendingAudioTrack->id = trackId;
  m_pendingKeepsQuality = true;
}

/*! Hands a chosen audio track to the Session; only while the download thread is stopped. */
void Downloader::ApplyAudioTrack()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!m_pendingAudioTrack)
    return;
  PlayAudioFormat(m_pendingKeepsQuality ? ComparableFormat(m_pendingAudioTrack->id)
                                        : *m_pendingAudioTrack);
  m_pendingAudioTrack.reset();
}

bool Downloader::TrackChangePending() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_pendingAudioTrack && m_pendingKeepsQuality;
}

/*! On the download thread: drops what is held and queued and goes on from the player time with the
 *  new track. */
void Downloader::RestartWithAudioTrack()
{
  m_session.Seek(m_session.PlayerTimeMs());
  m_demuxer.Clear();
  ApplyAudioTrack();
}

/*!
 * A track's format with the bitrate nearest the playing audio's (the lower of two as near), or its first
 * when the playing one's bitrate isn't known. Tracks' formats of one quality differ by a few kbit/s.
 */
AudioTrack Downloader::ComparableFormat(const std::string& trackId) const
{
  const std::vector<AudioTrack> formats = FormatsOfTrack(m_audioFormats, trackId);
  if (formats.empty())
    return {};
  const uint32_t playing = m_trackFormats.empty() ? 0 : m_trackFormats[m_currentAudio].bitrate;
  return playing == 0 ? formats.front() : formats[NearestBitrate(formats, playing)];
}

/*! Plays an audio format and makes its track's formats the ones adapted among. */
void Downloader::PlayAudioFormat(const AudioTrack& format)
{
  if (format.format.itag == 0)
    return;
  m_trackFormats = FormatsOfTrack(m_audioFormats, format.id);
  const auto found = std::find_if(m_trackFormats.begin(), m_trackFormats.end(),
                                  [&format](const AudioTrack& candidate)
                                  { return candidate.format == format.format; });
  m_currentAudio = static_cast<size_t>(found - m_trackFormats.begin());
  if (found == m_trackFormats.end())
    m_trackFormats.push_back(format);
  m_session.SelectAudioFormat(format.format, format.id);
}

void Downloader::SetDisplaySize(uint32_t width, uint32_t height)
{
  m_displayWidth = width;
  m_displayHeight = height;
}

void Downloader::SetPlayerTime(int64_t timeMs)
{
  m_session.SetPlayerTime(timeMs);
}

bool Downloader::WaitForTracks(std::chrono::milliseconds timeout)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!m_demuxer.HasTracks())
  {
    if (Failed() || std::chrono::steady_clock::now() >= deadline)
      return false;
    std::this_thread::sleep_for(TRACK_POLL);
  }
  return true;
}

std::optional<LiveMetadata> Downloader::LiveWindow() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_liveWindow;
}

bool Downloader::Failed() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_error.IsSet();
}

sabr::Error Downloader::Error() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_error;
}

void Downloader::Run()
{
  while (!m_stop)
  {
    if (TrackChangePending())
      RestartWithAudioTrack();
    if (m_session.Finished())
      return Finish({});
    if (!NeedsMore())
    {
      Pause(m_timing.idlePause);
      continue;
    }
    if (AddressExpiring() && !Reload(ReloadReason::EXPIRED, {ErrorKind::RELOAD_REQUIRED, ""}))
      return;
    const FetchResult result = m_session.Fetch(m_demuxer);
    if (!HandleResult(result))
      return;
    if (result == FetchResult::OK)
      AdaptQuality();
    m_durationMs = m_session.DurationMs();
    if (m_session.Live())
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_liveWindow = m_session.Live();
    }
    if (m_demuxer.Failed())
      return Finish(m_demuxer.Error());
    Pause(PauseAfterReply());
  }
}

/*! The server's backoff; at a live edge, with none, a pause before asking again. */
std::chrono::milliseconds Downloader::PauseAfterReply() const
{
  const std::chrono::milliseconds backoff(m_session.BackoffMs());
  const bool atLiveEdge = m_session.IsLive() && m_session.LastReply().mediaSegments == 0;
  return atLiveEdge && backoff.count() == 0 ? m_timing.liveEdgePause : backoff;
}

bool Downloader::NeedsMore() const
{
  // The Session's player time, which also moves when the server moves playback (to a live edge).
  return m_session.BufferedEndMs() < m_session.PlayerTimeMs() + m_session.TargetReadaheadMs();
}

/*! Whether to keep going after a request; on giving up it has finished the download. */
bool Downloader::HandleResult(FetchResult result)
{
  if (result == FetchResult::ABORTED)
    return false;
  if (result == FetchResult::OK)
  {
    m_retries = 0;
    m_reloadsWithoutProgress = 0;
    return true;
  }
  if (result == FetchResult::RELOAD)
    return Reload(ReloadReason::REQUESTED, m_session.Error());
  if (result == FetchResult::FORMAT_REFUSED)
    return DropRefusedFormat();
  if (result == FetchResult::RETRY && ++m_retries <= MAX_RETRIES)
  {
    Pause(m_timing.retryPause * m_retries);
    return true;
  }
  if (result == FetchResult::RETRY && m_reloader)
  {
    // The address may have stopped working; a fresh one is worth a try.
    m_retries = 0;
    return Reload(ReloadReason::EXPIRED, m_session.Error());
  }
  Finish(m_session.Error());
  return false;
}

/*! Goes on without the format the server refused; on giving up it has finished the download. */
bool Downloader::DropRefusedFormat()
{
  const bool dropped =
      m_session.RefusedStream() == SegmentKind::AUDIO ? DropRefusedAudio() : DropRefusedVideo();
  if (!dropped)
    Finish(m_session.Error());
  return dropped;
}

/*! Drops the refused video format and switches to the remaining one nearest its bitrate. */
bool Downloader::DropRefusedVideo()
{
  const FormatId refused = m_session.VideoFormat();
  const uint32_t bitrate = m_candidates.empty() ? 0 : m_candidates[m_currentCandidate].bitrate;
  if (!Remove(m_candidates, refused) || m_candidates.empty())
    return false;
  m_currentCandidate = NearestBitrate(m_candidates, bitrate);
  m_session.SelectVideoFormat(m_candidates[m_currentCandidate].format);
  if (m_onQuality)
    m_onQuality(m_candidates[m_currentCandidate], UsableBytesPerSecond());
  return true;
}

/*! Drops the refused audio format, from every track's, and switches to the playing track's remaining
 *  one nearest its bitrate. */
bool Downloader::DropRefusedAudio()
{
  const FormatId refused = m_session.AudioFormat();
  const uint32_t bitrate = m_trackFormats.empty() ? 0 : m_trackFormats[m_currentAudio].bitrate;
  Remove(m_audioFormats, refused);
  if (!Remove(m_trackFormats, refused) || m_trackFormats.empty())
    return false;
  m_currentAudio = NearestBitrate(m_trackFormats, bitrate);
  m_session.SwitchAudioFormat(m_trackFormats[m_currentAudio].format);
  if (m_onAudioQuality)
    m_onAudioQuality(m_trackFormats[m_currentAudio], UsableBytesPerSecond());
  return true;
}

/*! Whether the address expires within the margin, and hasn't been reloaded for that already. */
bool Downloader::AddressExpiring() const
{
  const int64_t expiresAt = m_session.ExpiresAt();
  if (!m_reloader || expiresAt == 0 || expiresAt == m_reloadedExpiry)
    return false;
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  return now >= expiresAt - EXPIRY_MARGIN;
}

/*! Reloads and goes on; on failure, or with no Reloader, finishes with `onFailure`. */
bool Downloader::Reload(ReloadReason reason, const sabr::Error& onFailure)
{
  ReloadInfo info;
  if (!m_reloader || ++m_reloadsWithoutProgress > MAX_RELOADS ||
      !m_reloader(reason, m_session.ReloadToken(), info))
  {
    Finish(onFailure);
    return false;
  }
  m_reloadedExpiry = m_session.ExpiresAt();
  m_session.ApplyReload(info);
  return true;
}

/*! After a reply: the estimate takes it in, the quality may change, and the server hears of both. */
void Downloader::AdaptQuality()
{
  const ReplyStats& reply = m_session.LastReply();
  if (!PacedByEncoder(reply))
    m_estimator.AddSample(reply.bytes, reply.TransferTime());
  const QualityInputs inputs = CurrentInputs();
  ChooseVideoQuality(inputs);
  ChooseAudioQuality(inputs);
  ReportClientState();
}

/*!
 * Whether a live reply came at, or near, the pace its segments were made (at the live edge the server
 * sends a segment as it is encoded, so part of the time goes on waiting for it): it delivered its media
 * less than four times faster than real time. Its speed is then the format's bitrate or a little more,
 * not the connection's, and would only ever make the quality go down. Replies catching up (at the start,
 * after a seek or switch) come many times faster and count.
 */
bool Downloader::PacedByEncoder(const ReplyStats& reply) const
{
  constexpr int64_t MIN_SPEED_UP = 4;
  const int64_t elapsedMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(reply.elapsed).count();
  return m_session.IsLive() && reply.mediaMs > 0 && elapsedMs * MIN_SPEED_UP > reply.mediaMs;
}

QualityInputs Downloader::CurrentInputs() const
{
  QualityInputs inputs;
  inputs.bytesPerSecond = UsableBytesPerSecond();
  inputs.maxHeight = m_displayHeight;
  inputs.bufferedAheadMs = m_session.BufferedEndMs() - m_session.PlayerTimeMs();
  if (m_session.IsLive())
    inputs.upSwitchBufferMs = 0;
  return inputs;
}

/*! The inputs with switching up held back while a live stream's last switch is recent. */
QualityInputs Downloader::HeldInputs(QualityInputs inputs,
                                     std::chrono::steady_clock::time_point lastSwitch) const
{
  if (m_session.IsLive() && std::chrono::steady_clock::now() - lastSwitch < m_timing.liveSwitchHold)
    inputs.upSwitchAllowed = false;
  return inputs;
}

void Downloader::ChooseVideoQuality(const QualityInputs& inputs)
{
  if (m_candidates.empty())
    return;
  const size_t next =
      ChooseVideo(m_candidates, m_currentCandidate, HeldInputs(inputs, m_lastVideoSwitch));
  if (next == m_currentCandidate)
    return;
  m_lastVideoSwitch = std::chrono::steady_clock::now();
  m_currentCandidate = next;
  m_session.SelectVideoFormat(m_candidates[next].format);
  if (m_onQuality)
    m_onQuality(m_candidates[next], inputs.bytesPerSecond);
}

void Downloader::ChooseAudioQuality(const QualityInputs& inputs)
{
  if (m_trackFormats.size() < 2)
    return;
  const size_t next =
      ChooseAudio(m_trackFormats, m_currentAudio, HeldInputs(inputs, m_lastAudioSwitch));
  if (next == m_currentAudio)
    return;
  m_lastAudioSwitch = std::chrono::steady_clock::now();
  m_currentAudio = next;
  m_session.SwitchAudioFormat(m_trackFormats[next].format);
  if (m_onAudioQuality)
    m_onAudioQuality(m_trackFormats[next], inputs.bytesPerSecond);
}

/*! The bandwidth estimate, within the cap when there is one. */
uint64_t Downloader::UsableBytesPerSecond() const
{
  const uint64_t estimate = m_estimator.BytesPerSecond();
  const uint64_t cap = m_maxBandwidth / 8;
  return cap && estimate > cap ? cap : estimate;
}

void Downloader::ReportClientState()
{
  const int32_t height =
      m_candidates.empty() ? 0 : static_cast<int32_t>(m_candidates[m_currentCandidate].height);
  m_session.SetClientState(UsableBytesPerSecond(), static_cast<int32_t>(m_displayWidth.load()),
                           static_cast<int32_t>(m_displayHeight.load()), height);
}

/*! Waits, waking early on Stop(); false when stopping. */
bool Downloader::Pause(std::chrono::milliseconds duration)
{
  if (duration.count() <= 0)
    return !m_stop;
  std::unique_lock<std::mutex> lock(m_mutex);
  m_wake.wait_for(lock, duration, [this] { return m_stop.load(); });
  return !m_stop;
}

void Downloader::Finish(const sabr::Error& error)
{
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_error = error;
  }
  m_demuxer.SetEnded();
}

} // namespace sabr::player

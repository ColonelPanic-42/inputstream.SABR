/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#pragma once

#include "BandwidthEstimator.h"
#include "QualityChooser.h"
#include "demux/Demuxer.h"
#include "sabr/Properties.h"
#include "sabr/Session.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace sabr::player
{

/*! \brief How long the Downloader pauses; the tests shorten these. */
struct DownloaderTiming
{
  /*! The pause before the first retry of a failed request; later retries wait longer. */
  std::chrono::milliseconds retryPause{1000};
  /*! The pause between checks while enough is held. */
  std::chrono::milliseconds idlePause{250};
  /*! The pause after a live stream's reply brought nothing new: it is at the live edge. */
  std::chrono::milliseconds liveEdgePause{1000};
  /*!
   * How long a live stream waits after a quality switch before switching up again: without the 10 s held a
   * video needs, it would otherwise move back and forth between two formats.
   */
  std::chrono::milliseconds liveSwitchHold{30000};
};

/*! \brief Told about each quality switch: the format switched to and the bandwidth estimate. */
using QualityListener = std::function<void(const VideoCandidate& format, uint64_t bytesPerSecond)>;

/*! \brief Told about each audio quality switch: the format switched to and the bandwidth estimate. */
using AudioQualityListener = std::function<void(const AudioTrack& format, uint64_t bytesPerSecond)>;

/*!
 * \brief Fetches a fresh player response's address and config for a reload; false when it can't.
 *        `token` is the server's reload token, empty when it sent none.
 */
using Reloader =
    std::function<bool(ReloadReason reason, const std::string& token, ReloadInfo& info)>;

/*!
 * \brief Runs a Session on its own thread, keeping the Demuxer fed ahead of playback.
 *
 * It requests while what is held reaches less than the server's readahead target past the player time,
 * waits the backoff the server asks for, retries failed requests a few times with growing pauses, and
 * stops for good on a fatal error, a segment that can't be read, or the end of the video. When it stops
 * it marks the Demuxer ended, so Kodi drains what is queued and ends playback.
 *
 * Given several video formats, it also adapts the quality: after each reply it updates its bandwidth
 * estimate, reports it with the display size to the server, and switches format when ChooseVideo says so.
 * Given several formats of the playing audio track, it switches among them when ChooseAudio says so.
 *
 * When the server refuses a selected format (FORMAT_REFUSED), it drops that format from those it
 * adapts among and goes on with the one nearest its bitrate; with none left, playback ends.
 *
 * At a live stream's edge, where replies bring nothing new until the next segment is made, it waits a
 * while between requests, unless the server says how long. A reply there comes as fast as the segment is
 * made, not as fast as the connection allows, so it doesn't count towards the bandwidth estimate.
 *
 * Given a Reloader, it reloads when the server asks to, a minute before the address expires, and when
 * requests keep failing; playback goes on from where it is. Without one, a server's reload request ends
 * playback.
 */
class Downloader
{
public:
  Downloader(Session& session, demux::Demuxer& demuxer, DownloaderTiming timing = {});
  ~Downloader();

  void Start();
  void Stop();

  /*! \brief Moves playback: stops downloading, forgets what is held and queued, starts again at timeMs;
   *         ends playback when timeMs is past the end. */
  void Seek(int64_t timeMs);

  /*!
   * \brief The video formats to adapt among, before Start(); playback starts with the Session's video
   *        format. `listener` is told about each switch.
   */
  void SetVideoCandidates(std::vector<VideoCandidate> candidates, QualityListener listener);

  /*!
   * \brief Every audio format the caller offered, of every track, before Start(); the playing track's
   *        formats are adapted among. `listener` is told about each audio quality switch.
   */
  void SetAudioFormats(std::vector<AudioTrack> formats, AudioQualityListener listener);

  /*!
   * \brief Plays this audio format, and its track, from the next Start() or Seek(): Kodi seeks right
   *        after the viewer picks another audio stream.
   */
  void SelectAudioTrack(const AudioTrack& format);

  /*!
   * \brief Plays another track, in its format with the bitrate nearest the playing one's. A running download
   *        restarts from the player time with it; Kodi seeks right after a viewer picks another audio
   *        stream, but not when it restores the one picked last time as playback starts.
   */
  void ChangeAudioTrack(const std::string& trackId);

  /*! \brief How to reload, before Start(). */
  void SetReloader(Reloader reloader) { m_reloader = std::move(reloader); }

  /*! \brief Caps the bandwidth the quality choice may use, bits per second; 0 for no limit. */
  void SetMaxBandwidth(uint64_t bitsPerSecond) { m_maxBandwidth = bitsPerSecond; }

  /*! \brief The display's size, from Kodi; quality stays within its height. */
  void SetDisplaySize(uint32_t width, uint32_t height);

  /*! \brief Where playback is now, from the packets Kodi took. */
  void SetPlayerTime(int64_t timeMs);

  /*! \brief Waits until both streams' tracks are known; false on failure or timeout. */
  bool WaitForTracks(std::chrono::milliseconds timeout);

  /*! \brief A live stream's latest metadata (head and seekable window), safe to read from any thread. */
  std::optional<LiveMetadata> LiveWindow() const;

  /*! \brief The video's length, once the formats' metadata arrived; 0 before. */
  int64_t DurationMs() const { return m_durationMs; }

  bool Failed() const;
  sabr::Error Error() const;

private:
  void Run();
  bool NeedsMore() const;
  std::chrono::milliseconds PauseAfterReply() const;
  bool HandleResult(FetchResult result);
  bool AddressExpiring() const;
  bool DropRefusedFormat();
  bool DropRefusedVideo();
  bool DropRefusedAudio();
  bool Reload(ReloadReason reason, const sabr::Error& onFailure);
  void AdaptQuality();
  bool PacedByEncoder(const ReplyStats& reply) const;
  QualityInputs CurrentInputs() const;
  QualityInputs HeldInputs(QualityInputs inputs,
                           std::chrono::steady_clock::time_point lastSwitch) const;
  void ChooseVideoQuality(const QualityInputs& inputs);
  void ChooseAudioQuality(const QualityInputs& inputs);
  AudioTrack ComparableFormat(const std::string& trackId) const;
  void PlayAudioFormat(const AudioTrack& format);
  void ReportClientState();
  void ApplyAudioTrack();
  bool TrackChangePending() const;
  void RestartWithAudioTrack();
  uint64_t UsableBytesPerSecond() const;
  bool Pause(std::chrono::milliseconds duration);
  void Finish(const sabr::Error& error);

  Session& m_session;
  demux::Demuxer& m_demuxer;
  DownloaderTiming m_timing;
  std::thread m_thread;
  std::atomic<bool> m_stop{false};
  std::atomic<int64_t> m_durationMs{0};
  int m_retries = 0;
  Reloader m_reloader;
  /*! Reloads since the last request that worked; a few in a row means reloading doesn't help. */
  int m_reloadsWithoutProgress = 0;
  /*! The expiry the last reload was for, so an address that came back unchanged isn't reloaded again. */
  int64_t m_reloadedExpiry = 0;
  std::vector<VideoCandidate> m_candidates;
  size_t m_currentCandidate = 0;
  QualityListener m_onQuality;
  BandwidthEstimator m_estimator;
  std::atomic<uint32_t> m_displayWidth{0};
  std::atomic<uint32_t> m_displayHeight{0};
  std::atomic<uint64_t> m_maxBandwidth{0};
  std::vector<AudioTrack> m_audioFormats;
  AudioQualityListener m_onAudioQuality;
  /*! The playing track's formats, and which plays. */
  std::vector<AudioTrack> m_trackFormats;
  size_t m_currentAudio = 0;
  /*! When each stream's quality last switched, for a live stream's hold. */
  std::chrono::steady_clock::time_point m_lastVideoSwitch;
  std::chrono::steady_clock::time_point m_lastAudioSwitch;
  std::optional<LiveMetadata> m_liveWindow;
  /*! An audio format chosen while downloading, applied while the thread is stopped; or a track whose
   *  format is chosen then (keeping the quality). */
  std::optional<AudioTrack> m_pendingAudioTrack;
  bool m_pendingKeepsQuality = false;
  sabr::Error m_error;
  mutable std::mutex m_mutex;
  std::condition_variable m_wake;
};

} // namespace sabr::player

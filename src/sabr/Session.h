/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#pragma once

#include "ContextStore.h"
#include "Error.h"
#include "FormatState.h"
#include "Messages.h"
#include "Reload.h"
#include "Request.h"
#include "SegmentSink.h"
#include "StreamFormats.h"
#include "net/Transport.h"
#include "ump/PartParser.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace sabr
{

/*!
 * \brief The player time that asks for a live stream's edge: later than any segment (JavaScript's
 *        largest safe integer, as YouTube's web player sends).
 */
constexpr int64_t LIVE_EDGE_MS = 9007199254740991;

/*! \brief Whether a SABR address is a live stream's or a premiere's (its `source` parameter). */
bool IsLiveAddress(const std::string& url);

/*! \brief Told a new stream protection status and the player time when it came (see Session). */
using ProtectionListener = std::function<void(int32_t status, int64_t playerTimeMs)>;

/*! \brief What a caller hands the add-on to play one video through SABR. */
struct SessionConfig
{
  std::string url;
  std::vector<uint8_t> ustreamerConfig;
  FormatId audioFormat;
  FormatId videoFormat;
  ClientInfo client;
  std::vector<uint8_t> poToken;
};

/*! \brief One reply's size, the time from sending its request to its last byte, and what it delivered. */
struct ReplyStats
{
  uint64_t bytes = 0;
  std::chrono::microseconds elapsed{0};
  /*! The part of `elapsed` before the reply began: the request's round trip and the server's wait. */
  std::chrono::microseconds waited{0};
  /*! How long the body took to arrive, from its first byte to its last: what download speed goes by. */
  std::chrono::microseconds TransferTime() const { return elapsed - waited; }
  /*! How many new media segments it delivered. */
  int mediaSegments = 0;
  /*! How much media time they cover: the longer of the audio and the video delivered. */
  int64_t mediaMs = 0;
};

/*! \brief How one request went. */
enum class FetchResult
{
  OK,
  RETRY,
  FATAL,
  /*! Abort() stopped the request; nothing went wrong. */
  ABORTED,
  /*! The server asked for a fresh player response (ReloadToken()); ApplyReload() goes on. */
  RELOAD,
  /*!
   * The server won't serve the selected format of one stream (RefusedStream(); sabr.no_audio_selected or
   * sabr.no_video_selected): selecting another goes on.
   */
  FORMAT_REFUSED,
};

/*!
 * \brief One SABR playback: sends requests and turns replies into segments.
 *
 * Each Fetch() sends one VideoPlaybackAbrRequest reporting what the player holds, reads the UMP reply
 * as it arrives, and hands every complete new segment to the sink. Between requests it keeps what the
 * server asked for: the playback cookie, SABR contexts, a redirected address, the backoff before the
 * next request, and how far ahead to buffer. A segment a reply was cut off in is kept, offered in the
 * next request (partial_segments), and continued if the server resumes it from where it stopped.
 * Gzip-compressed segments are inflated before delivery; other compression is refused. An uncompressed
 * media segment is also given to the sink as it arrives (OnMediaProgress), after each part.
 *
 * Fetch(), Seek() and the getters belong to one thread; SetPlayerTime() may be called from another.
 */
class Session
{
public:
  Session(SessionConfig config, net::Transport& transport);

  /*!
   * \brief Sends one request and delivers the segments in its reply.
   * \return OK, including when the reply held no media; RETRY when the request or reply failed in a
   *         way worth trying again; FATAL when the server refused playback. Error() says why.
   */
  FetchResult Fetch(SegmentSink& sink);

  /*!
   * \brief Stops the request in flight, between two reads of its reply, and any Fetch() until the next
   *        Seek(). Callable from any thread: the download stops for a seek or the end of playback.
   */
  void Abort() { m_aborted = true; }

  /*!
   * \brief Where playback is now, so the server paces what it sends. In a live stream it doesn't move back:
   *        Kodi plays seconds behind where the server has placed playback, and the server moves a player
   *        time behind that forward again (only Seek() moves it back).
   */
  void SetPlayerTime(int64_t timeMs);

  /*!
   * \brief Where playback is: as last set, or where the server moved it (SABR_SEEK). A live stream starts
   *        at LIVE_EDGE_MS, which asks the server for the live edge, until it moves playback there.
   */
  int64_t PlayerTimeMs() const { return m_playerTimeMs; }

  /*! \brief Whether this is a live stream (or a premiere), from its address. */
  bool IsLive() const { return m_isLive; }

  /*! \brief The live stream's latest metadata: its head and seekable window; nothing before any. */
  const std::optional<LiveMetadata>& Live() const { return m_live; }

  /*!
   * \brief What the player reports about itself in each request: its bandwidth estimate (bytes per
   *        second), the display size, and the video height it has settled on. Zeros are left out.
   */
  void SetClientState(uint64_t bandwidthEstimate,
                      int32_t width,
                      int32_t height,
                      int32_t stickyHeight);

  /*!
   * \brief Switches video to another format from where the current one is held to.
   *
   * The next requests select the new format, report what is held of the old one and list it as
   * initialized, and ask from the old format's held end, so the new format's segments follow on without
   * overlap. The old format is forgotten once the new one's first media segment arrives. (Reporting the
   * old format as held to its end, as a request for one format at a time may, makes the server send no
   * video at all.)
   */
  void SelectVideoFormat(const FormatId& format);

  /*!
   * \brief Plays another audio format (another track, or quality) from the next request on, naming its
   *        track (YouTube's track id; empty when there's none). Kodi seeks right after switching audio
   *        tracks, which drops what is held of the old format.
   */
  void SelectAudioFormat(const FormatId& format, const std::string& trackId);

  /*!
   * \brief Switches audio to another format of the same track (another quality or codec) from where
   *        audio is held to, the way SelectVideoFormat() switches video.
   */
  void SwitchAudioFormat(const FormatId& format);

  /*! \brief The audio format playing, or being switched to. */
  const FormatId& AudioFormat() const { return m_audio.Current().Id(); }

  /*! \brief The video format playing, or being switched to. */
  const FormatId& VideoFormat() const { return m_video.Current().Id(); }

  /*!
   * \brief Goes on with a fresh player response's address and ustreamer config (and PO token, when it
   *        has one), from where playback is: what is held stays, the SABR contexts start over.
   */
  void ApplyReload(const ReloadInfo& info);

  /*! \brief The token the server sent with its last reload request; empty when it sent none. */
  const std::string& ReloadToken() const { return m_reloadToken; }

  /*! \brief The stream whose format the last Fetch() was refused, after FORMAT_REFUSED. */
  SegmentKind RefusedStream() const { return m_refusedStream; }

  /*! \brief When the SABR address expires, in Unix seconds; 0 when it doesn't say. */
  int64_t ExpiresAt() const { return m_expiresAt; }

  /*! \brief Moves playback: what is held is forgotten and the next request starts at timeMs. */
  void Seek(int64_t timeMs);

  /*!
   * \brief Whether every format has been received to its end; for a live stream, whether the broadcast is
   *        over and everything up to its newest segment is held.
   */
  bool Finished() const;

  /*! \brief How far both formats are held, in milliseconds; 0 before any media arrived. */
  int64_t BufferedEndMs() const;

  /*! \brief The video's length from the formats' metadata; 0 until that arrives. */
  int64_t DurationMs() const;

  /*! \brief How long the server asked to wait before the next request. */
  int32_t BackoffMs() const { return m_backoffMs; }

  /*! \brief How far ahead of playback to keep requesting. */
  int32_t TargetReadaheadMs() const;

  /*! \brief The last Fetch()'s reply, for estimating bandwidth. */
  const ReplyStats& LastReply() const { return m_lastReply; }

  /*! \brief Why playback stopped, after Fetch() returned false. */
  const sabr::Error& Error() const { return m_error; }

  /*!
   * \brief Told each time the server's stream protection status changes, with the player time then, for
   *        diagnosis: 1 fine, 2 attestation (a PO token) pending, 3 required (which stops playback).
   */
  void SetProtectionListener(ProtectionListener listener)
  {
    m_protectionListener = std::move(listener);
  }

  const FormatState& Audio() const { return m_audio.Current(); }
  const FormatState& Video() const { return m_video.Current(); }

private:
  struct PendingSegment
  {
    MediaHeader header;
    std::vector<uint8_t> data;
  };

  AbrRequest BuildRequest() const;
  std::vector<BufferedRange> BufferedRanges() const;
  std::vector<PartialSegment> PartialSegments() const;
  void KeepPartialSegments();
  PendingSegment ResumeOrStart(const MediaHeader& header);
  int64_t RequestTimeMs() const;
  std::vector<FormatId> InitializedFormats() const;
  std::string RequestUrl();
  FetchResult ReadReply(net::ResponseStream& reply, SegmentSink& sink);
  bool HandlePart(const ump::Part& part, SegmentSink& sink);

  bool OnMediaHeader(const std::vector<uint8_t>& payload);
  bool OnMedia(const std::vector<uint8_t>& payload, SegmentSink& sink);
  void ReportProgress(const PendingSegment& segment, SegmentSink& sink);
  bool OnMediaEnd(const std::vector<uint8_t>& payload, SegmentSink& sink);
  bool OnFormatInitializationMetadata(const std::vector<uint8_t>& payload);
  bool OnNextRequestPolicy(const std::vector<uint8_t>& payload);
  bool OnSabrRedirect(const std::vector<uint8_t>& payload);
  bool OnSabrError(const std::vector<uint8_t>& payload);
  bool OnSabrSeek(const std::vector<uint8_t>& payload);
  bool OnLiveMetadata(const std::vector<uint8_t>& payload);
  bool HeldToLiveHead() const;
  bool LiveEnded() const;
  bool OnStreamProtectionStatus(const std::vector<uint8_t>& payload);
  void ReportProtectionStatus(int32_t status);
  bool OnReloadPlayerResponse(const std::vector<uint8_t>& payload);
  void SetUrl(const std::string& url);
  bool OnSabrContextUpdate(const std::vector<uint8_t>& payload);
  bool OnSabrContextSendingPolicy(const std::vector<uint8_t>& payload);

  void Deliver(const PendingSegment& segment, SegmentSink& sink);
  void CountDelivered(int64_t durationMs, SegmentKind kind);
  static bool Uncompress(PendingSegment& segment);
  FormatState* FindFormat(int32_t itag);
  SegmentKind KindOf(const FormatState* format) const;
  StreamFormats& StreamFor(const FormatState* format);
  bool Fail(ErrorKind kind, const std::string& detail = "");

  SessionConfig m_config;
  net::Transport& m_transport;
  std::string m_url;
  int64_t m_expiresAt = 0;
  bool m_isLive = false;
  std::optional<LiveMetadata> m_live;
  /*! How many live metadata updates in a row have named the same head segment. */
  int m_staleHeadUpdates = 0;
  /*! Whether the reply being read asked for a reload, and the token it sent. */
  bool m_reloadRequested = false;
  /*! Whether the reply being read refused a selected format, and of which stream. */
  bool m_formatRefused = false;
  SegmentKind m_refusedStream = SegmentKind::VIDEO;
  std::string m_reloadToken;
  ReplyStats m_lastReply;
  /*! The media time the last reply delivered, of each stream. */
  int64_t m_audioDeliveredMs = 0;
  int64_t m_videoDeliveredMs = 0;
  uint64_t m_bandwidthEstimate = 0;
  int32_t m_viewportWidth = 0;
  int32_t m_viewportHeight = 0;
  int32_t m_stickyResolution = 0;
  std::string m_audioTrackId;
  int m_requestNumber = 0;
  StreamFormats m_audio;
  StreamFormats m_video;
  ContextStore m_contexts;
  std::vector<uint8_t> m_playbackCookie;
  NextRequestPolicy m_policy;
  int32_t m_backoffMs = 0;
  std::atomic<int64_t> m_playerTimeMs{0};
  ProtectionListener m_protectionListener;
  /*! The last stream protection status the server sent; 0 before any. */
  int32_t m_protectionStatus = 0;
  std::atomic<bool> m_aborted{false};
  std::map<uint32_t, PendingSegment> m_pending;
  /*! Media segments the last reply was cut off in, with what arrived of them. */
  std::vector<PendingSegment> m_partials;
  sabr::Error m_error;
};

} // namespace sabr

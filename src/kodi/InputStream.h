/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#pragma once

#include "demux/Demuxer.h"
#include "kodi/KodiTransport.h"
#include "player/Downloader.h"
#include "sabr/Error.h"
#include "sabr/NResolver.h"
#include "sabr/Session.h"

#include <atomic>
#include <memory>

#include <kodi/addon-instance/Inputstream.h>

namespace sabr
{

/*!
 * \brief The Kodi InputStream instance that plays one SABR stream.
 *
 * Kodi creates one per playback. It is the only part of the add-on that speaks Kodi's InputStream API:
 * Open() reads the caller's properties and starts the download, GetStream() describes the two streams
 * from their init segments, and DemuxRead() hands Kodi the interleaved packets.
 */
class ATTR_DLL_LOCAL CInputStream : public kodi::addon::CInstanceInputStream
{
public:
  explicit CInputStream(const kodi::addon::IInstanceInfo& instance);
  ~CInputStream() override;

  /*!
   * \brief What this InputStream can do: it demuxes the streams itself, knows their length, and can
   *        seek and pause.
   */
  void GetCapabilities(kodi::addon::InputstreamCapabilities& capabilities) override;

  /*! \brief Starts playing the SABR address and ListItem properties Kodi passes in. */
  bool Open(const kodi::addon::InputstreamProperty& props) override;

  /*! \brief Stops playback and releases everything Open() set up. */
  void Close() override;

  /*! \brief A live stream is: Kodi then keeps playback near the live edge. */
  bool IsRealTimeStream() override;

  /*!
   * \brief A live stream's seekable window, for Kodi's timeshift bar: from its start to the newest
   *        segment that can be played, with positions shown from the window's start. False for a video.
   */
  bool GetTimes(kodi::addon::InputstreamTimes& times) override;

  bool GetStreamIds(std::vector<unsigned int>& ids) override;
  bool GetStream(int streamid, kodi::addon::InputstreamInfo& info) override;
  void EnableStream(int streamid, bool enable) override {}

  /*! \brief Kodi opens a stream to play it: an audio stream of another track switches to that track. */
  bool OpenStream(int streamid) override;

  /*! \brief The next packet; an empty one while none has arrived, nullptr when playback ended. */
  DEMUX_PACKET* DemuxRead() override;

  /*!
   * \brief Moves playback to `time` (milliseconds): the download restarts there with nothing held.
   * \param startpts Set to where packets will start, in Kodi's time base.
   */
  bool DemuxSeekTime(double time, bool backwards, double& startpts) override;

  /*!
   * \brief The display's size: video quality stays within its height. Kodi gives its current size and the
   *        largest the display allows; player::ChooseDisplaySize picks the one to go by.
   */
  void SetVideoResolution(unsigned int width, unsigned int height) override;
  void SetVideoResolution(unsigned int width,
                          unsigned int height,
                          unsigned int maxWidth,
                          unsigned int maxHeight) override;

  int GetTotalTime() override;
  int GetTime() override { return static_cast<int>(m_lastPtsMs); }

private:
  bool StartDownload(const kodi::addon::InputstreamProperty& props);
  bool CheckCodecs();
  DEMUX_PACKET* ToDemuxPacket(const demux::Packet& packet);
  DEMUX_PACKET* StreamChangePacket();
  int AudioStreamId(size_t trackIndex) const;
  bool IsAudioTrackStream(int streamid) const;
  void StartWithAudioTrack(const FormatId& format, const std::vector<AudioTrack>& formats);
  static void LogQualitySwitch(const VideoCandidate& format, uint64_t bytesPerSecond);
  static void LogAudioQualitySwitch(const AudioTrack& format, uint64_t bytesPerSecond);
  static void LogProtectionStatus(int32_t status, int64_t playerTimeMs);
  player::Reloader MakeReloader(const std::string& reloadUrl);
  std::unique_ptr<NResolver> MakeNResolver(const std::string& playerUrl);
  bool SolveAddressN(PlaybackProperties& playback);
  bool SolveReloadedN(ReloadInfo& info);
  static void AnnouncePreparing();
  /*! \brief Logs the error in English and shows the viewer its message in their language, once per
   *         playback: Kodi asks for packets again and again after the download has stopped. */
  void ReportError(const Error& error);

  std::unique_ptr<KodiTransport> m_transport;
  /*! Solves the addresses' `n` when the caller named a player script; null otherwise. */
  std::unique_ptr<NResolver> m_nResolver;
  std::unique_ptr<Session> m_session;
  std::unique_ptr<demux::Demuxer> m_demuxer;
  std::unique_ptr<player::Downloader> m_downloader;
  std::atomic<int64_t> m_lastPtsMs{0};
  /*! The display's size, kept for a download started after Kodi gave it. */
  std::atomic<uint32_t> m_displayWidth{0};
  std::atomic<uint32_t> m_displayHeight{0};
  /*! The caller's audio tracks (each one's first format), offered as streams STREAM_AUDIO,
   *  STREAM_AUDIO + 1, ... */
  std::vector<AudioTrack> m_audioTracks;
  /*! The stream id the playing audio's packets carry. */
  std::atomic<int> m_audioStreamId{demux::STREAM_AUDIO};
  bool m_errorReported = false;
};

} // namespace sabr

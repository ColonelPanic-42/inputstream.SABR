/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#pragma once

#include "Packet.h"
#include "media/Track.h"

#include <cstdint>
#include <deque>
#include <map>
#include <utility>
#include <vector>

namespace sabr::demux
{

/*!
 * \brief One stream's track descriptions and the packets waiting for Kodi.
 *
 * Each format (itag) is read with its own init segment: WebM when it starts with an EBML header,
 * fragmented MP4 otherwise. So a stream can switch codec and container, and a segment of the old format
 * arriving after the new one's init segment is still read correctly.
 *
 * Every init segment starts a new generation: the segments of its format are queued in it, and the track
 * description Kodi is given changes when the first of their packets comes up. A format played again after
 * another, without a new init segment (a live stream's, whose segments carry their own), starts a new
 * generation too.
 *
 * Segments can arrive out of order and overlap, mostly around a format switch, so each is merged into the
 * queue by decode time: a segment starting at or before the last packet handed out is dropped whole (its
 * tail alone would start without a keyframe), a segment of an older generation is dropped where a newer
 * one is already queued, queued packets of older generations that a newer segment covers are dropped, and
 * packets already queued at the same time are skipped. Holds no lock: the Demuxer that owns it does.
 *
 * A segment can be given while it arrives (AddPartOfSegment), and its samples whose bytes are all here are
 * queued at once; whether to keep it is decided on the first of them, and the rest follow as more
 * arrives, until AddMediaSegment gives the whole of it.
 */
class TrackBuffer
{
public:
  explicit TrackBuffer(StreamId stream) : m_stream(stream) {}

  /*! \brief Takes a format's track description from its init segment, starting a new generation;
   *         false when it can't be read. */
  bool SetInitSegment(int32_t itag, const std::vector<uint8_t>& data);

  bool HasTrack() const { return !m_tracks.empty(); }
  /*! \brief The track the next packet belongs to, or the latest one when nothing is queued. */
  const media::TrackInfo& Track() const;

  /*! \brief The next packet's generation. Only call when not Empty(). */
  uint32_t NextGeneration() const { return m_packets.front().generation; }

  /*!
   * \brief Merges a media segment's samples into the queue as packets, read with its format's init
   *        segment, or for a format without one, the init segment the media segment starts with (as a
   *        live stream's do); false when there is neither or the segment can't be read. A segment Kodi has
   *        already moved past is dropped, which isn't a failure.
   */
  bool AddMediaSegment(int32_t itag, const std::vector<uint8_t>& data, int32_t sequence = -1);

  /*!
   * \brief Queues the samples of a media segment still arriving whose bytes are here (`data` is all of
   *        it so far), that weren't queued before. `sequence` tells the segment's parts apart from
   *        others'. False when the format has no init segment or what arrived can't be read.
   */
  bool AddPartOfSegment(int32_t itag, int32_t sequence, const std::vector<uint8_t>& data);

  bool Empty() const { return m_packets.empty(); }

  /*! \brief The next packet's decode time; only meaningful when not Empty(). */
  int64_t NextDtsUs() const { return m_packets.front().dtsUs; }
  int64_t NextPtsUs() const { return m_packets.front().ptsUs; }

  /*! \brief Where the queued packets end, in microseconds; 0 when Empty(). */
  int64_t EndUs() const;

  /*! \brief Removes and returns the next packet. Only call when not Empty(). */
  Packet Pop();

  /*!
   * \brief Where playback starts after a seek to `targetUs`: the presentation time of the last queued
   *        keyframe at or before it but not before `notBeforeUs` (where the other stream starts), else
   *        of the first keyframe after it. False while it can't be told yet: until a packet decoded after
   *        `targetUs` is queued, or the stream `ended` (then the first keyframe, or the first packet).
   */
  bool SeekStartUs(int64_t targetUs, int64_t notBeforeUs, bool ended, int64_t& startUs) const;

  /*! \brief Drops the packets queued before the keyframe presented at `ptsUs`, if one is queued. */
  void DropBeforeKeyframeAt(int64_t ptsUs);

  /*! \brief Drops the packets at the front of the queue that end by `us`. */
  void DropEndingBy(int64_t us);

  /*! \brief Drops the queued packets, after a seek. The latest track description stays. */
  void Clear();

private:
  enum class Container
  {
    MP4,
    WEBM,
  };

  /*! \brief A format's init segment, as its media segments are read. */
  struct Format
  {
    Container container = Container::MP4;
    media::TrackInfo track;
    uint32_t generation = 0;
  };

  static bool ParseTrack(Container container,
                         const std::vector<uint8_t>& data,
                         media::TrackInfo& track);
  /*! \brief What is queued of a segment given in parts so far. */
  struct Progress
  {
    size_t queued = 0;
    bool dropped = false;
  };

  static bool ParseSamples(const Format& format,
                           const std::vector<uint8_t>& data,
                           std::vector<media::Sample>& samples);
  static bool ParseAvailableSamples(const Format& format,
                                    const std::vector<uint8_t>& data,
                                    std::vector<media::Sample>& samples);
  bool AddSamples(int32_t itag, int32_t sequence, const std::vector<uint8_t>& data, bool whole);
  void QueueSamples(Format& format,
                    const std::vector<media::Sample>& samples,
                    const std::vector<uint8_t>& data,
                    Progress& progress);
  static int64_t ToMicroseconds(const media::TrackInfo& track, int64_t ticks);
  Packet MakePacket(const Format& format,
                    const media::Sample& sample,
                    const std::vector<uint8_t>& data) const;
  bool IsBehindPlayback(int64_t fromDtsUs) const;
  bool IsOverlappedByNewer(uint32_t generation, int64_t fromDtsUs, int64_t toDtsUs) const;
  void DropOverlappedPackets(uint32_t generation, int64_t fromDtsUs, int64_t toDtsUs);
  void Insert(Packet packet);
  void ForgetUnusedTracks();
  bool IsBeforeNewer(uint32_t generation, int64_t fromDtsUs) const;
  void Renew(Format& format);

  StreamId m_stream;
  /*! Each format's latest init segment, by itag. */
  std::map<int32_t, Format> m_formats;
  /*! The latest generation given out. */
  uint32_t m_generation = 0;
  /*! The tracks of the generations still queued, and the latest. */
  std::map<uint32_t, media::TrackInfo> m_tracks;
  std::deque<Packet> m_packets;
  /*! Segments given in parts, by itag and sequence number, until given whole. */
  std::map<std::pair<int32_t, int32_t>, Progress> m_progress;
  /*! The last packet handed out's decode time, while there is one since the start or a seek. */
  bool m_handedOut = false;
  int64_t m_lastHandedOutDtsUs = 0;
};

} // namespace sabr::demux

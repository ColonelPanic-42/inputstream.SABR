/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#pragma once

#include "Packet.h"
#include "TrackBuffer.h"
#include "sabr/Error.h"
#include "sabr/SegmentSink.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>

namespace sabr::demux
{

/*! \brief What WaitForPacket found. */
enum class ReadResult
{
  PACKET,
  STREAM_CHANGE,
  WAITING,
  ENDED,
};

/*!
 * \brief Turns the session's segments into one stream of packets for Kodi.
 *
 * The download thread delivers segments (as the Session's SegmentSink); Kodi's demux thread takes
 * packets in decode order across audio and video. A packet is only handed out once the other stream
 * has a later one queued too, or has ended, so the two stay interleaved.
 */
class Demuxer : public SegmentSink
{
public:
  void OnInitSegment(SegmentKind kind,
                     const FormatId& format,
                     const std::vector<uint8_t>& data) override;
  void OnMediaSegment(SegmentKind kind,
                      const FormatId& format,
                      const MediaHeader& header,
                      const std::vector<uint8_t>& data) override;
  void OnMediaProgress(SegmentKind kind,
                       const FormatId& format,
                       const MediaHeader& header,
                       const std::vector<uint8_t>& dataSoFar) override;

  /*! \brief Whether both streams' track descriptions have arrived. */
  bool HasTracks() const;

  /*! \brief A stream's track description; false before its init segment arrived. */
  bool Track(StreamId stream, media::TrackInfo& track) const;

  /*!
   * \brief Takes the next packet in decode order, waiting up to `timeout` for one.
   * \return PACKET with `packet` set; STREAM_CHANGE, without taking a packet, when the next one starts a
   *         new generation of its stream (its format changed: Track() now describes the new one, and the
   *         packet follows on the next call); WAITING when none arrived in time; ENDED when everything
   *         was delivered and taken.
   */
  ReadResult WaitForPacket(Packet& packet, std::chrono::milliseconds timeout);

  /*! \brief Says no more segments will come, so the last packets go out without a partner. */
  void SetEnded();

  /*!
   * \brief Drops queued packets and the end mark, after a seek. Track descriptions stay.
   *
   * With a seek target, both streams then start together at the last video keyframe at or before it
   * that audio reaches back to (or the first one after it, when none does): the server answers a seek
   * from the start of a segment, several keyframes back, and its audio and video segments start at
   * different times. Video before that keyframe and audio ending by it are dropped, so Kodi neither
   * plays from well before the target, nor holds a still picture while its clock runs from earlier
   * audio, nor plays silent video until later audio starts.
   */
  void Clear(int64_t targetUs = -1);

  /*! \brief Whether a segment couldn't be read; Error() says which. */
  bool Failed() const;
  sabr::Error Error() const;

private:
  TrackBuffer& BufferFor(SegmentKind kind);
  ReadResult TakeNext(Packet& packet);
  bool AlignAfterSeek();
  TrackBuffer* NextBuffer();
  int64_t& AnnouncedGeneration(const TrackBuffer& buffer);
  void Fail(const std::string& segment);

  TrackBuffer m_audio{STREAM_AUDIO};
  TrackBuffer m_video{STREAM_VIDEO};
  bool m_ended = false;
  /*! After a seek: the target, until the start is decided, then the start, until both streams begin
   *  at it; -1 otherwise. */
  int64_t m_seekTargetUs = -1;
  int64_t m_seekStartUs = -1;
  /*! The generation each stream's packets were last handed out in; -1 before the first. */
  int64_t m_audioGeneration = -1;
  int64_t m_videoGeneration = -1;
  sabr::Error m_error;
  mutable std::mutex m_mutex;
  std::condition_variable m_arrived;
};

} // namespace sabr::demux

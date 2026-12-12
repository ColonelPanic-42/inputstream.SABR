/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "Demuxer.h"

#include <cstdint>

namespace sabr::demux
{

void Demuxer::OnInitSegment(SegmentKind kind,
                            const FormatId& format,
                            const std::vector<uint8_t>& data)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!BufferFor(kind).SetInitSegment(format.itag, data))
    Fail("the init segment of itag " + std::to_string(format.itag));
  m_arrived.notify_all();
}

void Demuxer::OnMediaSegment(SegmentKind kind,
                             const FormatId& format,
                             const MediaHeader& header,
                             const std::vector<uint8_t>& data)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  if (!BufferFor(kind).AddMediaSegment(format.itag, data, header.sequenceNumber))
    Fail("segment " + std::to_string(header.sequenceNumber) + " of itag " +
         std::to_string(format.itag));
  m_arrived.notify_all();
}

void Demuxer::OnMediaProgress(SegmentKind kind,
                              const FormatId& format,
                              const MediaHeader& header,
                              const std::vector<uint8_t>& dataSoFar)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  // What can't be read yet is left for the whole segment, which reports it.
  if (BufferFor(kind).AddPartOfSegment(format.itag, header.sequenceNumber, dataSoFar))
    m_arrived.notify_all();
}

bool Demuxer::HasTracks() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_audio.HasTrack() && m_video.HasTrack();
}

bool Demuxer::Track(StreamId stream, media::TrackInfo& track) const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  const TrackBuffer& buffer = stream == STREAM_AUDIO ? m_audio : m_video;
  if (!buffer.HasTrack())
    return false;
  track = buffer.Track();
  return true;
}

ReadResult Demuxer::WaitForPacket(Packet& packet, std::chrono::milliseconds timeout)
{
  std::unique_lock<std::mutex> lock(m_mutex);
  ReadResult result = ReadResult::WAITING;
  const bool ready = m_arrived.wait_for(lock, timeout,
                                        [&]
                                        {
                                          result = TakeNext(packet);
                                          return result != ReadResult::WAITING ||
                                                 (m_ended && m_audio.Empty() && m_video.Empty());
                                        });
  if (!ready)
    return ReadResult::WAITING;
  return result == ReadResult::WAITING ? ReadResult::ENDED : result;
}

void Demuxer::SetEnded()
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_ended = true;
  m_arrived.notify_all();
}

void Demuxer::Clear(int64_t targetUs)
{
  std::lock_guard<std::mutex> lock(m_mutex);
  m_audio.Clear();
  m_video.Clear();
  m_ended = false;
  m_seekTargetUs = targetUs;
  m_seekStartUs = -1;
}

bool Demuxer::Failed() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_error.IsSet();
}

sabr::Error Demuxer::Error() const
{
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_error;
}

TrackBuffer& Demuxer::BufferFor(SegmentKind kind)
{
  return kind == SegmentKind::AUDIO ? m_audio : m_video;
}

/*! The stream with the earlier next packet, once the other stream has one queued or has ended. */
TrackBuffer* Demuxer::NextBuffer()
{
  const bool audioWaiting = m_audio.Empty() && !m_ended;
  const bool videoWaiting = m_video.Empty() && !m_ended;
  if (audioWaiting || videoWaiting || (m_audio.Empty() && m_video.Empty()))
    return nullptr;
  const bool takeAudio =
      m_video.Empty() || (!m_audio.Empty() && m_audio.NextDtsUs() <= m_video.NextDtsUs());
  return takeAudio ? &m_audio : &m_video;
}

int64_t& Demuxer::AnnouncedGeneration(const TrackBuffer& buffer)
{
  return &buffer == &m_audio ? m_audioGeneration : m_videoGeneration;
}

/*! The next packet, or STREAM_CHANGE first when it starts a new generation of its stream. */
ReadResult Demuxer::TakeNext(Packet& packet)
{
  if (!AlignAfterSeek())
    return ReadResult::WAITING;
  TrackBuffer* buffer = NextBuffer();
  if (!buffer)
    return ReadResult::WAITING;
  int64_t& announced = AnnouncedGeneration(*buffer);
  const int64_t generation = buffer->NextGeneration();
  const bool changed = announced >= 0 && announced != generation;
  announced = generation;
  if (changed)
    return ReadResult::STREAM_CHANGE;
  packet = buffer->Pop();
  return ReadResult::PACKET;
}

/*! Drops what comes before the start after a seek (see Clear); false while it isn't done. */
bool Demuxer::AlignAfterSeek()
{
  if (m_seekTargetUs >= 0)
  {
    if (m_audio.Empty() && !m_ended)
      return false;
    // Audio frames and video keyframes rarely start at the very same time.
    constexpr int64_t TOLERANCE_US = 100000;
    const int64_t notBeforeUs =
        m_audio.Empty() ? INT64_MIN : m_audio.NextPtsUs() - TOLERANCE_US;
    if (!m_video.SeekStartUs(m_seekTargetUs, notBeforeUs, m_ended, m_seekStartUs))
      return false;
    m_video.DropBeforeKeyframeAt(m_seekStartUs);
    m_seekTargetUs = -1;
  }
  if (m_seekStartUs < 0)
    return true;
  m_audio.DropEndingBy(m_seekStartUs);
  if (m_audio.Empty() && !m_ended)
    return false;
  m_seekStartUs = -1;
  return true;
}

void Demuxer::Fail(const std::string& segment)
{
  if (!m_error.IsSet())
    m_error = sabr::Error{ErrorKind::UNREADABLE_SEGMENT, segment};
}

} // namespace sabr::demux

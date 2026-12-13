/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "TrackBuffer.h"

#include "mp4/Fragment.h"
#include "mp4/InitSegment.h"
#include "webm/Cluster.h"
#include "webm/InitSegment.h"

#include <algorithm>

namespace sabr::demux
{

namespace
{
constexpr int64_t MICROSECONDS = 1000000;
} // namespace

bool TrackBuffer::SetInitSegment(int32_t itag, const std::vector<uint8_t>& data)
{
  Format format;
  format.container = webm::IsWebm(data.data(), data.size()) ? Container::WEBM : Container::MP4;
  if (!ParseTrack(format.container, data, format.track))
    return false;
  if (HasTrack())
    ++m_generation;
  format.generation = m_generation;
  m_tracks[m_generation] = format.track;
  m_formats[itag] = format;
  return true;
}

const media::TrackInfo& TrackBuffer::Track() const
{
  // A late segment of an older format can be queued first after its generation's track was forgotten;
  // the latest track stands in rather than failing.
  const auto found = m_tracks.find(m_packets.empty() ? m_generation : m_packets.front().generation);
  return found != m_tracks.end() ? found->second : m_tracks.rbegin()->second;
}

void TrackBuffer::Clear()
{
  m_packets.clear();
  m_progress.clear();
  m_handedOut = false;
  ForgetUnusedTracks();
}

bool TrackBuffer::AddMediaSegment(int32_t itag, const std::vector<uint8_t>& data, int32_t sequence)
{
  return AddSamples(itag, sequence, data, true);
}

bool TrackBuffer::AddPartOfSegment(int32_t itag, int32_t sequence, const std::vector<uint8_t>& data)
{
  return AddSamples(itag, sequence, data, false);
}

/*! Queues the samples of a segment, whole or so far, that weren't queued before. */
bool TrackBuffer::AddSamples(int32_t itag,
                             int32_t sequence,
                             const std::vector<uint8_t>& data,
                             bool whole)
{
  // A live segment carries its own init segment (ftyp and moov before the moof); a format first seen that
  // way takes its track from it, once.
  if (m_formats.count(itag) == 0 && !SetInitSegment(itag, data))
    return false;
  const auto found = m_formats.find(itag);
  std::vector<media::Sample> samples;
  const bool parsed = whole ? ParseSamples(found->second, data, samples)
                            : ParseAvailableSamples(found->second, data, samples);
  if (!parsed)
    return false;
  const auto key = std::make_pair(itag, sequence);
  Progress& progress = m_progress[key];
  if (samples.size() > progress.queued)
  {
    const std::vector<media::Sample> fresh(samples.begin() + progress.queued, samples.end());
    QueueSamples(found->second, fresh, data, progress);
    progress.queued = samples.size();
  }
  if (whole)
    m_progress.erase(key);
  return true;
}

/*!
 * Merges samples into the queue. The first of a segment decide whether it is kept: not when Kodi has
 * moved past where it starts, or a newer format is queued there.
 */
void TrackBuffer::QueueSamples(Format& format,
                               const std::vector<media::Sample>& samples,
                               const std::vector<uint8_t>& data,
                               Progress& progress)
{
  const int64_t fromDtsUs = ToMicroseconds(format.track, samples.front().dts);
  const int64_t toDtsUs = ToMicroseconds(format.track, samples.back().dts);
  if (progress.queued == 0 &&
      (IsBehindPlayback(fromDtsUs) || IsOverlappedByNewer(format.generation, fromDtsUs, toDtsUs)))
    progress.dropped = true;
  if (progress.dropped)
    return;
  if (progress.queued == 0 && format.generation != m_generation &&
      !IsBeforeNewer(format.generation, fromDtsUs))
    Renew(format);
  DropOverlappedPackets(format.generation, fromDtsUs, toDtsUs);
  for (const media::Sample& sample : samples)
    Insert(MakePacket(format, sample, data));
}

/*! Whether a segment starts at or before the last packet handed out, so Kodi has moved past it. */
bool TrackBuffer::IsBehindPlayback(int64_t fromDtsUs) const
{
  return m_handedOut && fromDtsUs <= m_lastHandedOutDtsUs;
}

/*! Whether a newer generation's packets are already queued within an older segment's span. */
bool TrackBuffer::IsOverlappedByNewer(uint32_t generation, int64_t fromDtsUs, int64_t toDtsUs) const
{
  return std::any_of(m_packets.begin(), m_packets.end(),
                     [&](const Packet& packet) {
                       return packet.generation > generation && packet.dtsUs >= fromDtsUs &&
                              packet.dtsUs <= toDtsUs;
                     });
}

/*! Drops queued packets of older generations within a newer segment's span. */
void TrackBuffer::DropOverlappedPackets(uint32_t generation, int64_t fromDtsUs, int64_t toDtsUs)
{
  m_packets.erase(std::remove_if(m_packets.begin(), m_packets.end(),
                                 [&](const Packet& packet) {
                                   return packet.generation < generation &&
                                          packet.dtsUs >= fromDtsUs && packet.dtsUs <= toDtsUs;
                                 }),
                  m_packets.end());
}

/*! Puts a packet in decode-time order, unless one is already queued at that time. */
void TrackBuffer::Insert(Packet packet)
{
  const auto position =
      std::upper_bound(m_packets.begin(), m_packets.end(), packet.dtsUs,
                       [](int64_t dtsUs, const Packet& queued) { return dtsUs < queued.dtsUs; });
  if (position != m_packets.begin() && std::prev(position)->dtsUs == packet.dtsUs)
    return;
  m_packets.insert(position, std::move(packet));
}

/*! Whether a newer generation's packets are queued at or after a segment's start: it is a late one. */
bool TrackBuffer::IsBeforeNewer(uint32_t generation, int64_t fromDtsUs) const
{
  return std::any_of(m_packets.begin(), m_packets.end(), [&](const Packet& packet)
                     { return packet.generation > generation && packet.dtsUs >= fromDtsUs; });
}

/*! Gives a format played again after another a new generation, so Kodi is told the stream changed back. */
void TrackBuffer::Renew(Format& format)
{
  format.generation = ++m_generation;
  m_tracks[m_generation] = format.track;
}

/*! Forgets the tracks of generations no packet is queued for, keeping the latest. */
void TrackBuffer::ForgetUnusedTracks()
{
  const uint32_t oldest = m_packets.empty() ? m_generation : m_packets.front().generation;
  m_tracks.erase(m_tracks.begin(), m_tracks.lower_bound(oldest));
}

int64_t TrackBuffer::EndUs() const
{
  if (m_packets.empty())
    return 0;
  const Packet& last = m_packets.back();
  return last.dtsUs + last.durationUs;
}

Packet TrackBuffer::Pop()
{
  Packet packet = std::move(m_packets.front());
  m_packets.pop_front();
  m_handedOut = true;
  m_lastHandedOutDtsUs = packet.dtsUs;
  ForgetUnusedTracks();
  return packet;
}

bool TrackBuffer::SeekStartUs(int64_t targetUs,
                              int64_t notBeforeUs,
                              bool ended,
                              int64_t& startUs) const
{
  if (m_packets.empty())
    return ended;
  const bool past = std::any_of(m_packets.begin(), m_packets.end(), [targetUs](const Packet& packet)
                                { return packet.dtsUs > targetUs; });
  const Packet* chosen = nullptr;
  for (const Packet& packet : m_packets)
  {
    if (!packet.keyframe || packet.ptsUs < notBeforeUs)
      continue;
    if (packet.ptsUs > targetUs && chosen)
      break;
    chosen = &packet;
    if (packet.ptsUs > targetUs)
      break;
  }
  if (chosen && (past || chosen->ptsUs > targetUs))
  {
    startUs = chosen->ptsUs;
    return true;
  }
  if (!ended)
    return false;
  const auto keyframe = std::find_if(m_packets.begin(), m_packets.end(),
                                     [](const Packet& packet) { return packet.keyframe; });
  startUs = keyframe != m_packets.end() ? keyframe->ptsUs : m_packets.front().ptsUs;
  return true;
}

void TrackBuffer::DropBeforeKeyframeAt(int64_t ptsUs)
{
  const auto keyframe =
      std::find_if(m_packets.begin(), m_packets.end(), [ptsUs](const Packet& packet)
                   { return packet.keyframe && packet.ptsUs == ptsUs; });
  if (keyframe == m_packets.end())
    return;
  for (auto count = keyframe - m_packets.begin(); count > 0; --count)
    Pop();
}

void TrackBuffer::DropEndingBy(int64_t us)
{
  while (!m_packets.empty() && m_packets.front().ptsUs + m_packets.front().durationUs <= us)
    Pop();
}

bool TrackBuffer::ParseTrack(Container container,
                             const std::vector<uint8_t>& data,
                             media::TrackInfo& track)
{
  if (container == Container::WEBM)
    return webm::ParseInitSegment(data.data(), data.size(), track);
  return mp4::ParseInitSegment(data.data(), data.size(), track);
}

bool TrackBuffer::ParseSamples(const Format& format,
                               const std::vector<uint8_t>& data,
                               std::vector<media::Sample>& samples)
{
  if (format.container == Container::WEBM)
    return webm::ParseClusters(data.data(), data.size(), format.track, samples);
  return mp4::ParseFragments(data.data(), data.size(), format.track, samples);
}

bool TrackBuffer::ParseAvailableSamples(const Format& format,
                                        const std::vector<uint8_t>& data,
                                        std::vector<media::Sample>& samples)
{
  if (format.container == Container::WEBM)
    return webm::ParseAvailableClusters(data.data(), data.size(), format.track, samples);
  return mp4::ParseAvailableFragments(data.data(), data.size(), format.track, samples);
}

int64_t TrackBuffer::ToMicroseconds(const media::TrackInfo& track, int64_t ticks)
{
  return ticks * MICROSECONDS / track.timescale;
}

Packet TrackBuffer::MakePacket(const Format& format,
                               const media::Sample& sample,
                               const std::vector<uint8_t>& data) const
{
  Packet packet;
  packet.stream = m_stream;
  packet.dtsUs = ToMicroseconds(format.track, sample.dts);
  packet.ptsUs = ToMicroseconds(format.track, sample.pts);
  packet.durationUs = ToMicroseconds(format.track, sample.duration);
  packet.keyframe = sample.keyframe;
  packet.generation = format.generation;
  packet.data.assign(data.begin() + sample.offset, data.begin() + sample.offset + sample.size);
  return packet;
}

} // namespace sabr::demux

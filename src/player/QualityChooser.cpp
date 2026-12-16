/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "QualityChooser.h"

namespace sabr::player
{

namespace
{

// The shares of the estimated bandwidth video and audio may use.
constexpr double VIDEO_SHARE = 0.8;
constexpr double AUDIO_SHARE = 0.2;
constexpr uint64_t BITS_PER_BYTE = 8;
constexpr size_t NONE = static_cast<size_t>(-1);

double Budget(const QualityInputs& inputs, double share)
{
  return static_cast<double>(inputs.bytesPerSecond * BITS_PER_BYTE) * share;
}

bool FitsDisplay(const VideoCandidate& candidate, uint32_t maxHeight)
{
  return maxHeight == 0 || candidate.height <= maxHeight;
}

size_t Lowest(const std::vector<VideoCandidate>& candidates, uint32_t maxHeight, bool mustFit)
{
  size_t best = NONE;
  for (size_t i = 0; i < candidates.size(); ++i)
  {
    const bool allowed = !mustFit || FitsDisplay(candidates[i], maxHeight);
    if (allowed && (best == NONE || candidates[i].bitrate < candidates[best].bitrate))
      best = i;
  }
  return best;
}

size_t Smallest(const std::vector<VideoCandidate>& candidates, uint32_t maxHeight)
{
  const size_t fitting = Lowest(candidates, maxHeight, true);
  return fitting != NONE ? fitting : Lowest(candidates, maxHeight, false);
}

/*! Whether `a` beats `b`: taller, or as tall for less. */
bool Better(const VideoCandidate& a, const VideoCandidate& b)
{
  return a.height > b.height || (a.height == b.height && a.bitrate < b.bitrate);
}

bool Fits(const VideoCandidate& candidate, const QualityInputs& inputs)
{
  return FitsDisplay(candidate, inputs.maxHeight) &&
         candidate.bitrate <= Budget(inputs, VIDEO_SHARE);
}

size_t Best(const std::vector<VideoCandidate>& candidates, const QualityInputs& inputs)
{
  size_t best = NONE;
  for (size_t i = 0; i < candidates.size(); ++i)
  {
    if (Fits(candidates[i], inputs) && (best == NONE || Better(candidates[i], candidates[best])))
      best = i;
  }
  return best;
}

size_t Target(const std::vector<VideoCandidate>& candidates, const QualityInputs& inputs)
{
  const size_t best = Best(candidates, inputs);
  return best != NONE ? best : Smallest(candidates, inputs.maxHeight);
}

/*! The highest-bitrate audio format within the budget, or the lowest; formats without one left out. */
size_t AudioTarget(const std::vector<AudioTrack>& formats, double budget)
{
  size_t best = NONE;
  size_t lowest = NONE;
  for (size_t i = 0; i < formats.size(); ++i)
  {
    const uint32_t bitrate = formats[i].bitrate;
    if (bitrate == 0)
      continue;
    if (lowest == NONE || bitrate < formats[lowest].bitrate)
      lowest = i;
    if (bitrate <= budget && (best == NONE || bitrate > formats[best].bitrate))
      best = i;
  }
  return best != NONE ? best : lowest;
}

} // namespace

size_t ChooseAudio(const std::vector<AudioTrack>& formats,
                   size_t current,
                   const QualityInputs& inputs)
{
  if (current >= formats.size() || formats[current].bitrate == 0 || inputs.bytesPerSecond == 0)
    return current;
  const size_t target = AudioTarget(formats, Budget(inputs, AUDIO_SHARE));
  const bool up = formats[target].bitrate > formats[current].bitrate;
  if (up && (!inputs.upSwitchAllowed || inputs.bufferedAheadMs < inputs.upSwitchBufferMs))
    return current;
  return target;
}

size_t ChooseVideo(const std::vector<VideoCandidate>& candidates,
                   size_t current,
                   const QualityInputs& inputs)
{
  if (candidates.empty() || current >= candidates.size())
    return current;
  const VideoCandidate& playing = candidates[current];
  const bool currentFits = FitsDisplay(playing, inputs.maxHeight);
  if (inputs.bytesPerSecond == 0)
    return currentFits ? current : Smallest(candidates, inputs.maxHeight);
  const size_t target = Target(candidates, inputs);
  const VideoCandidate& next = candidates[target];
  if (next.height == playing.height && Fits(playing, inputs))
    return current;
  const bool up = next.height > playing.height ||
                  (next.height == playing.height && next.bitrate > playing.bitrate);
  if (up && currentFits &&
      (!inputs.upSwitchAllowed || inputs.bufferedAheadMs < inputs.upSwitchBufferMs))
    return current;
  const bool down = next.height < playing.height;
  if (down && currentFits && inputs.bufferedAheadMs >= DOWN_SWITCH_HOLD_MS &&
      playing.bitrate <= static_cast<double>(inputs.bytesPerSecond * BITS_PER_BYTE))
    return current;
  return target;
}

DisplaySize ChooseDisplaySize(DisplaySize current, DisplaySize largest, bool switchesMode)
{
  if (switchesMode && largest.width > current.width && largest.height > current.height)
    return largest;
  return current;
}

} // namespace sabr::player

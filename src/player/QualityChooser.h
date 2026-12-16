/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#pragma once

#include "sabr/Properties.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace sabr::player
{

constexpr int64_t UP_SWITCH_BUFFER_MS = 10000;
/*!
 * With this much held, a lower estimate doesn't switch down while it still carries the playing format's
 * own bitrate: one slow reply (a small one is mostly round trip) would otherwise switch down and, seconds
 * later, back up, and each switch makes Kodi reopen the decoder.
 */
constexpr int64_t DOWN_SWITCH_HOLD_MS = 10000;

/*! \brief What the quality choice goes by. */
struct QualityInputs
{
  /*! The bandwidth estimate; 0 while there isn't one yet. */
  uint64_t bytesPerSecond = 0;
  /*! The display's height; 0 when Kodi hasn't said. */
  uint32_t maxHeight = 0;
  /*! How far past the player time the video is held. */
  int64_t bufferedAheadMs = 0;
  /*!
   * How much must be held to switch up. At a live stream's edge what is held is bounded by how far behind
   * the newest segment playback is, not by the connection, so there it is 0.
   */
  int64_t upSwitchBufferMs = UP_SWITCH_BUFFER_MS;
  /*! Whether switching up is allowed now (a live stream holds it a while after a switch). */
  bool upSwitchAllowed = true;
};

/*!
 * \brief Picks the video format to play next, as an index into `candidates`.
 *
 * The pick is the tallest candidate that fits 80 % of the bandwidth estimate and the display's height,
 * and of several that tall, the lowest bitrate: candidates can be of different codecs, and at one height
 * the more efficient codec needs less. The current format stays when it is that tall and fits. When none
 * fits, the pick is the lowest-bitrate one that fits the display. Switching down to a shorter format
 * happens at once, unless at least DOWN_SWITCH_HOLD_MS is held and the estimate still carries the playing
 * format's whole bitrate;
 * switching up only with at least upSwitchBufferMs held, so a short burst of speed doesn't cause a
 * switch the buffer can't carry. Without an estimate the current format stays, unless it's taller than the
 * display.
 *
 * \param current The index of the format playing now.
 */
size_t ChooseVideo(const std::vector<VideoCandidate>& candidates,
                   size_t current,
                   const QualityInputs& inputs);

/*!
 * \brief Picks the audio format to play next among one track's formats, as an index into `formats`.
 *
 * The pick is the highest bitrate within 20 % of the bandwidth estimate (what video leaves), or when none
 * fits, the lowest. Formats without a bitrate aren't chosen, and when the playing one has none it stays.
 * Switching down happens at once, up only with at least upSwitchBufferMs held; without an estimate
 * the current format stays.
 *
 * \param current The index of the format playing now.
 */
size_t ChooseAudio(const std::vector<AudioTrack>& formats,
                   size_t current,
                   const QualityInputs& inputs);

/*! \brief A display's size in pixels. */
struct DisplaySize
{
  uint32_t width = 0;
  uint32_t height = 0;
};

/*!
 * \brief The display size formats are chosen for, from the two Kodi gives through SetVideoResolution: its
 *        current one (the GUI's) and the largest mode the display allows.
 *
 * The largest when Kodi switches the display's mode for the video (Adjust refresh rate on: VideoPlayer
 * switches for every setting but off) and the current one is smaller, as with the GUI at 1080p on a 4K
 * screen: the mode Kodi switches to follows the video, so held to the GUI's size the video would never be
 * taller than it. Otherwise the current one, the display staying as it is. inputstream.adaptive does the same.
 */
DisplaySize ChooseDisplaySize(DisplaySize current, DisplaySize largest, bool switchesMode);

} // namespace sabr::player

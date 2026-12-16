/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "player/QualityChooser.h"

#include <gtest/gtest.h>

using namespace sabr;
using namespace sabr::player;

namespace
{

// 480p at 1 Mbit/s, 720p at 2.5, 1080p at 5, 2160p at 20.
const std::vector<VideoCandidate> LADDER{
    {{135, 1, ""}, 1000000, 854, 480},
    {{136, 1, ""}, 2500000, 1280, 720},
    {{137, 1, ""}, 5000000, 1920, 1080},
    {{313, 1, ""}, 20000000, 3840, 2160},
};

QualityInputs Inputs(double megabitsPerSecond, uint32_t maxHeight, int64_t bufferedAheadMs)
{
  QualityInputs inputs;
  inputs.bytesPerSecond = static_cast<uint64_t>(megabitsPerSecond * 1000000 / 8);
  inputs.maxHeight = maxHeight;
  inputs.bufferedAheadMs = bufferedAheadMs;
  return inputs;
}

} // namespace

TEST(PlayerQualityChooser, GoesByTheLargestDisplayModeWhenKodiSwitchesToIt)
{
  // The GUI at 1080p on a 4K screen: with Adjust refresh rate on, Kodi switches the mode for the video.
  const DisplaySize gui{1920, 1080};
  const DisplaySize largest{3840, 2160};
  DisplaySize size = ChooseDisplaySize(gui, largest, true);
  EXPECT_EQ(size.width, 3840u);
  EXPECT_EQ(size.height, 2160u);
  // Off, the display stays at the GUI's size.
  size = ChooseDisplaySize(gui, largest, false);
  EXPECT_EQ(size.width, 1920u);
  EXPECT_EQ(size.height, 1080u);
  // Nothing larger to switch to.
  size = ChooseDisplaySize(largest, largest, true);
  EXPECT_EQ(size.height, 2160u);
  size = ChooseDisplaySize(gui, {0, 0}, true);
  EXPECT_EQ(size.height, 1080u);
}

TEST(PlayerQualityChooser, PicksTheBestFormatTheBandwidthCarries)
{
  // 80 % of 8 Mbit/s is 6.4: 1080p fits, 2160p doesn't.
  EXPECT_EQ(ChooseVideo(LADDER, 0, Inputs(8, 0, 30000)), 2u);
  EXPECT_EQ(ChooseVideo(LADDER, 0, Inputs(100, 0, 30000)), 3u);
}

TEST(PlayerQualityChooser, KeepsToTheDisplaysHeight)
{
  EXPECT_EQ(ChooseVideo(LADDER, 0, Inputs(100, 1080, 30000)), 2u);
  EXPECT_EQ(ChooseVideo(LADDER, 0, Inputs(100, 720, 30000)), 1u);
}

TEST(PlayerQualityChooser, SwitchesDownAtOnce)
{
  EXPECT_EQ(ChooseVideo(LADDER, 3, Inputs(4, 0, 0)), 1u);
}

TEST(PlayerQualityChooser, HoldsItsQualityThroughADipWithEnoughBuffered)
{
  // 2160p's 20 Mbit/s needs 25 at 80 %; at 22 the estimate still carries it whole, so with enough held
  // it stays, and only switches down once little is held or the estimate can't carry it at all.
  EXPECT_EQ(ChooseVideo(LADDER, 3, Inputs(22, 0, DOWN_SWITCH_HOLD_MS)), 3u);
  EXPECT_EQ(ChooseVideo(LADDER, 3, Inputs(22, 0, DOWN_SWITCH_HOLD_MS - 1)), 2u);
  EXPECT_EQ(ChooseVideo(LADDER, 3, Inputs(19, 0, 30000)), 2u);
  // Taller than the display it still goes at once.
  EXPECT_EQ(ChooseVideo(LADDER, 3, Inputs(100, 1080, 30000)), 2u);
}

TEST(PlayerQualityChooser, SwitchesUpOnlyWithEnoughBuffered)
{
  EXPECT_EQ(ChooseVideo(LADDER, 1, Inputs(100, 0, UP_SWITCH_BUFFER_MS - 1)), 1u);
  EXPECT_EQ(ChooseVideo(LADDER, 1, Inputs(100, 0, UP_SWITCH_BUFFER_MS)), 3u);
}

TEST(PlayerQualityChooser, FallsBackToTheLowestBitrate)
{
  EXPECT_EQ(ChooseVideo(LADDER, 2, Inputs(0.5, 0, 0)), 0u);
}

TEST(PlayerQualityChooser, StaysWithoutAnEstimate)
{
  EXPECT_EQ(ChooseVideo(LADDER, 2, Inputs(0, 0, 0)), 2u);
}

TEST(PlayerQualityChooser, LeavesAFormatTallerThanTheDisplayEvenWithoutAnEstimate)
{
  EXPECT_EQ(ChooseVideo(LADDER, 3, Inputs(0, 1080, 0)), 0u);
}

TEST(PlayerQualityChooser, PicksTheSmallestWhenNothingFitsTheDisplay)
{
  EXPECT_EQ(ChooseVideo(LADDER, 3, Inputs(100, 240, 30000)), 0u);
}

TEST(PlayerQualityChooser, KeepsTheIndexWithoutCandidates)
{
  EXPECT_EQ(ChooseVideo({}, 0, Inputs(100, 0, 0)), 0u);
}

namespace
{
// H.264 and VP9 formats together: at one height VP9 needs less.
const std::vector<VideoCandidate> MIXED{
    {{136, 1, ""}, 2500000, 1280, 720},  {{247, 1, ""}, 1500000, 1280, 720},
    {{137, 1, ""}, 5000000, 1920, 1080}, {{248, 1, ""}, 3000000, 1920, 1080},
    {{271, 1, ""}, 9000000, 2560, 1440},
};
} // namespace

TEST(PlayerQualityChooser, PicksTheCheapestOfTheTallestThatFits)
{
  // 80 % of 8 Mbit/s is 6.4: both 1080p formats fit, VP9's for less; 1440p doesn't.
  EXPECT_EQ(ChooseVideo(MIXED, 0, Inputs(8, 0, 30000)), 3u);
  // 80 % of 5 is 4: only VP9's 1080p fits.
  EXPECT_EQ(ChooseVideo(MIXED, 0, Inputs(5, 0, 30000)), 3u);
}

TEST(PlayerQualityChooser, StaysWithAFormatAsTallThatFits)
{
  EXPECT_EQ(ChooseVideo(MIXED, 2, Inputs(8, 0, 30000)), 2u);
}

TEST(PlayerQualityChooser, MovesAtOnceToAsTallACheaperFormat)
{
  EXPECT_EQ(ChooseVideo(MIXED, 2, Inputs(5, 0, 0)), 3u);
}

namespace
{
// Opus at 160 and 70 kbit/s, AAC at 128 and 48.
std::vector<AudioTrack> AudioFormats()
{
  std::vector<AudioTrack> formats(4);
  formats[0].format = {251, 1, ""};
  formats[0].bitrate = 160000;
  formats[1].format = {250, 1, ""};
  formats[1].bitrate = 70000;
  formats[2].format = {140, 1, ""};
  formats[2].bitrate = 128000;
  formats[3].format = {139, 1, ""};
  formats[3].bitrate = 48000;
  return formats;
}
} // namespace

TEST(PlayerAudioChooser, PicksTheBestWithinItsShare)
{
  // 20 % of 1 Mbit/s is 200 kbit/s; of 0.5, 100; of 0.3, 60.
  EXPECT_EQ(ChooseAudio(AudioFormats(), 3, Inputs(1, 0, 30000)), 0u);
  EXPECT_EQ(ChooseAudio(AudioFormats(), 3, Inputs(0.5, 0, 30000)), 1u);
  EXPECT_EQ(ChooseAudio(AudioFormats(), 0, Inputs(0.3, 0, 0)), 3u);
}

TEST(PlayerAudioChooser, FallsBackToTheLowest)
{
  EXPECT_EQ(ChooseAudio(AudioFormats(), 0, Inputs(0.1, 0, 0)), 3u);
}

TEST(PlayerAudioChooser, SwitchesUpOnlyWithEnoughBuffered)
{
  EXPECT_EQ(ChooseAudio(AudioFormats(), 3, Inputs(1, 0, UP_SWITCH_BUFFER_MS - 1)), 3u);
}

TEST(PlayerAudioChooser, StaysWithoutAnEstimateOrBitrates)
{
  EXPECT_EQ(ChooseAudio(AudioFormats(), 0, Inputs(0, 0, 0)), 0u);
  std::vector<AudioTrack> unknown = AudioFormats();
  unknown[0].bitrate = 0;
  EXPECT_EQ(ChooseAudio(unknown, 0, Inputs(0.1, 0, 0)), 0u);
  unknown[0].bitrate = 160000;
  unknown[3].bitrate = 0;
  EXPECT_EQ(ChooseAudio(unknown, 0, Inputs(0.1, 0, 0)), 1u);
}

TEST(PlayerQualityChooser, SwitchesUpWithLittleHeldWhenToldTo)
{
  // At a live edge only a few seconds can be held.
  QualityInputs inputs = Inputs(100, 0, 2000);
  EXPECT_EQ(ChooseVideo(LADDER, 1, inputs), 1u);
  inputs.upSwitchBufferMs = 0;
  EXPECT_EQ(ChooseVideo(LADDER, 1, inputs), 3u);
}

TEST(PlayerQualityChooser, HoldsSwitchingUpButNotDown)
{
  QualityInputs inputs = Inputs(100, 0, 30000);
  inputs.upSwitchAllowed = false;
  EXPECT_EQ(ChooseVideo(LADDER, 1, inputs), 1u);
  EXPECT_EQ(ChooseVideo(LADDER, 3, Inputs(4, 0, 0)), 1u);
  QualityInputs slow = Inputs(4, 0, 0);
  slow.upSwitchAllowed = false;
  EXPECT_EQ(ChooseVideo(LADDER, 3, slow), 1u);
  EXPECT_EQ(ChooseAudio(AudioFormats(), 3, inputs), 3u);
}

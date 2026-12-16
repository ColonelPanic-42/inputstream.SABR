/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#pragma once

#include <chrono>
#include <cstdint>

namespace sabr::player
{

/*!
 * \brief Estimates download speed from how long replies take: an exponentially weighted average, so it
 *        follows changes within a few replies without jumping on one slow or fast one.
 *
 * The time a request waits for its reply to begin is left out: on a fast connection it is most of a
 * small reply's time, and counting it made a 1 Gbit/s line read as 5-20 Mbit/s. Replies too small to
 * measure (under MIN_BYTES) are left out too.
 */
class BandwidthEstimator
{
public:
  static constexpr uint64_t MIN_BYTES = 64 * 1024;

  /*! \brief Adds one reply: its size and how long its body took, from first byte to last. */
  void AddSample(uint64_t bytes, std::chrono::microseconds elapsed);

  /*! \brief The estimate in bytes per second; 0 before any sample. */
  uint64_t BytesPerSecond() const { return static_cast<uint64_t>(m_estimate); }

private:
  double m_estimate = 0;
  bool m_hasSample = false;
};

} // namespace sabr::player

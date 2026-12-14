/*
 *  Copyright (C) 2026 inputstream.sabr
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE for more information.
 */

#include "CodecProfile.h"

#include <cstddef>

namespace sabr::media
{

namespace
{
constexpr size_t AVCC_PROFILE = 1;
constexpr size_t AV1C_PROFILE = 1;
constexpr int AV1C_PROFILE_SHIFT = 5;
constexpr uint8_t VP9_FEATURE_PROFILE = 1;
constexpr size_t VP9_FEATURE_HEADER = 2;
} // namespace

int H264Profile(const std::vector<uint8_t>& avcC)
{
  return avcC.size() > AVCC_PROFILE ? avcC[AVCC_PROFILE] : -1;
}

int Av1Profile(const std::vector<uint8_t>& av1C)
{
  return av1C.size() > AV1C_PROFILE ? av1C[AV1C_PROFILE] >> AV1C_PROFILE_SHIFT : -1;
}

int Vp9Profile(const std::vector<uint8_t>& codecPrivate)
{
  for (size_t pos = 0; pos + VP9_FEATURE_HEADER <= codecPrivate.size();)
  {
    const uint8_t id = codecPrivate[pos];
    const uint8_t length = codecPrivate[pos + 1];
    const size_t value = pos + VP9_FEATURE_HEADER;
    if (value + length > codecPrivate.size())
      return -1;
    if (id == VP9_FEATURE_PROFILE && length == 1)
      return codecPrivate[value];
    pos = value + length;
  }
  return -1;
}

} // namespace sabr::media

// The memory msga and msga-huddle share for a call's pictures: one per slot,
// 0xFFRRGGBB in native endianness (gfx::Bitmap's own), rows packed at the
// width the "frame" line gave. msga makes it (engine.cpp); only the pages
// used ever exist.
#pragma once

#include <cstddef>

namespace huddle::frames {

inline constexpr int    kSlots = 12; // 0: my own camera
inline constexpr int    kMaxW = 1920, kMaxH = 1080;
inline constexpr size_t kSlotPixels = size_t(kMaxW) * kMaxH;
inline constexpr size_t kBytes      = kSlotPixels * 4 * kSlots;
inline constexpr int    kCameraKbps = 1400; // what I send at most
inline constexpr int    kScreenKbps = 2500;

} // namespace huddle::frames

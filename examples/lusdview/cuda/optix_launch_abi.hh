// SPDX-License-Identifier: Apache-2.0
#pragma once
namespace lusdview {
// Shared by pipeline compilation, the host upload, and the device IR.
inline constexpr unsigned int kOptixLaunchParamsBytes = 432u;
// The WF2 block's state word offsets (LusdviewOptixLaunchParams::wf2Off).
enum OptixWf2Offset : unsigned int {
  kOptixWf2Ro, kOptixWf2Rd, kOptixWf2HitTri, kOptixWf2HitInst,
  kOptixWf2HitU, kOptixWf2HitV, kOptixWf2HitT, kOptixWf2Bounce,
  kOptixWf2OffsetCount
};
}

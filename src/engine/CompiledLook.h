/*---------------------------------------------------------*\
|| CompiledLook.h                                            ||
||                                                           ||
||   R-11 (directional looks on the wireless fans): render  ||
||   one seamless cycle of the scene's own look for a Lian  ||
||   Li wireless group and build the loop the backend       ||
||   uploads (SDK packet 4001).                              ||
||                                                           ||
||   The frames come from the SAME pieces live output uses:||
||   the prepared document + runtime layers the scene       ||
||   worker evaluates (fresh layer drives, absolute time)   ||
||   and a DeviceMapper over the current snapshots — so a   ||
||   fan LED shows exactly what live output would send it   ||
||   at that scene time. Frame k is t = k * cycle / N; the  ||
||   shared BuildLoopFromRenderer picks N (60 fps, shrunk   ||
||   to the 12 KiB upload limit). The tray master scale is  ||
||   not applied (uploaded loops are not scaled).           ||
||                                                           ||
||   SPDX-License-Identifier: GPL-2.0-or-later               ||
\*---------------------------------------------------------*/

#pragma once

#include "EngineTypes.h"
#include "StudioScenePreparation.h"

#include "playback/PlaybackLoop.h"

#include <string>
#include <vector>

namespace openrgb2
{

/* Builds the loop for `group` (its LED count and order) from
   `scene`, `cycle_s` long (0 = one held frame). False + `err`
   when the scene does not drive the group (fans not placed or
   not bound) or the loop cannot fit the upload limit. Never
   throws. */
bool CompileLookLoop(const PreparedStudioScene& scene,
                     const std::vector<DeviceSnapshot>& snapshots,
                     const DeviceSnapshot& group,
                     double cycle_s,
                     LianLiWireless::PlaybackLoop& out,
                     std::string& err);

} /* namespace openrgb2 */

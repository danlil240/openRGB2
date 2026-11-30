/*---------------------------------------------------------*\
|| RGBController_LianLiWireless.h                            ||
||                                                           ||
||   RGBController for one Lian Li wireless fan group        ||
||   (SL V3 and other ClassifyFanType-supported variants).   ||
||   Zones follow the physical fan layout: one linear zone   ||
||   per fan.                                                ||
||                                                           ||
||   This file is part of the OpenRGB project                ||
||   SPDX-License-Identifier: GPL-2.0-or-later               ||
\*---------------------------------------------------------*/

#pragma once

#include "LianLiWirelessController.h"
#include "RGBController.h"
#include "playback/PlaybackLoop.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <string>

class RGBController_LianLiWireless : public RGBController
{
public:
    RGBController_LianLiWireless(LianLiWirelessController* controller_ptr);
    ~RGBController_LianLiWireless();

    void SetupZones();

    void DeviceConfigureZone(int zone_idx);

    void DeviceUpdateLEDs();
    void DeviceUpdateZoneLEDs(int zone);
    void DeviceUpdateSingleLED(int led);

    void DeviceUpdateMode();

    /*-----------------------------------------------------*\
    | R-11 compiled loop (SDK packet 4001): keep the loop  |
    | the engine rendered and select the "Compiled loop"   |
    | mode; DeviceUpdateMode uploads it on the controller's|
    | update thread like every other mode. The last loop   |
    | stays so a re-applied mode re-uploads it. False with |
    | `err` when this group has no such mode.              |
    \*-----------------------------------------------------*/
    bool SetCompiledLoop(LianLiWireless::PlaybackLoop loop, std::string& err);

private:
    std::mutex                                          compiled_mutex;
    std::shared_ptr<const LianLiWireless::PlaybackLoop> compiled_loop;
    LianLiWirelessController*   controller;
    std::atomic<uint64_t> mode_revision{0};
};

/*---------------------------------------------------------*\
| GigabyteRGBFusion2BlackwellGPUController.h                |
|                                                           |
|   Driver for Gigabyte RGB Fusion 2 Blackwell GPU          |
|                                                           |
|   This file is part of the OpenRGB project                |
|   SPDX-License-Identifier: GPL-2.0-or-later               |
\*---------------------------------------------------------*/

#pragma once

#include <chrono>
#include <string>
#include "i2c_smbus.h"
#include "RGBController.h"
#include "GigabyteRGBFusion2BlackwellGPUDefinitions.h"

typedef unsigned char   rgb_fusion_dev_id;

struct fusion2_config
{
    uint8_t     brightness;
    RGBColor    colors[8];
    uint8_t     numberOfColors;
    uint8_t     speed;
    uint8_t     direction;
    /*-----------------------------------------------------*\
    | Trace diagnostics only — never serialized into the    |
    | wire packet. diag_sm = smoother state existed when    |
    | this write was built; diag_who = low byte of the      |
    | RGBController instance that built it; diag_tid = low  |
    | byte of a hash of the thread that built it.           |
    \*-----------------------------------------------------*/
    uint8_t     diag_sm;
    uint8_t     diag_who;
    uint8_t     diag_tid;
};

enum
{
    RGB_FUSION2_BLACKWELL_GPU_REG_MODE              = 0x12, // Limits updates to at most 9 per second
    RGB_FUSION2_BLACKWELL_GPU_REG_COLOR             = 0x16, // Used for 'Intelligent' mode, faster updates (used for direct mode)
};

enum
{
    RGB_FUSION2_BLACKWELL_GPU_MODE_DIRECT          = 0x00, // Used for Intelligent mode (0x16) and Off (0x12)
    RGB_FUSION2_BLACKWELL_GPU_MODE_STATIC          = 0x01,
    RGB_FUSION2_BLACKWELL_GPU_MODE_BREATHING       = 0x02,
    RGB_FUSION2_BLACKWELL_GPU_MODE_FLASHING        = 0x03,
    RGB_FUSION2_BLACKWELL_GPU_MODE_DUAL_FLASHING   = 0x04,
    RGB_FUSION2_BLACKWELL_GPU_MODE_COLOR_CYCLE     = 0x05,
    RGB_FUSION2_BLACKWELL_GPU_MODE_WAVE            = 0x06, // Not available to Eagle/Aero
    RGB_FUSION2_BLACKWELL_GPU_MODE_GRADIENT        = 0x07, // Not available to Eagle/Aero
    RGB_FUSION2_BLACKWELL_GPU_MODE_COLOR_SHIFT     = 0x08, // Not available to Eagle/Aero
    RGB_FUSION2_BLACKWELL_GPU_MODE_TRICOLOR        = 0x09, // Available to Waterforce
    RGB_FUSION2_BLACKWELL_GPU_MODE_DAZZLE          = 0x0A, // Not available to Eagle/Aero/Waterforce
    RGB_FUSION2_BLACKWELL_GPU_MODE_CLAWS           = 0x0C, // Available to AORUS 5080 MASTER
};

enum
{
    RGB_FUSION2_BLACKWELL_GPU_SPEED_SLOWEST        = 0x01,
    RGB_FUSION2_BLACKWELL_GPU_SPEED_NORMAL         = 0x03,
    RGB_FUSION2_BLACKWELL_GPU_SPEED_FASTEST        = 0x06
};

enum
{
    RGB_FUSION2_BLACKWELL_GPU_BRIGHTNESS_MIN       = 0x01,
    RGB_FUSION2_BLACKWELL_GPU_BRIGHTNESS_MAX       = 0x0A
};

enum
{
    RGB_FUSION2_BLACKWELL_GPU_SINGLE_ZONE                          = 0,
    RGB_FUSION2_BLACKWELL_GPU_GAMING_LAYOUT                        = 1,
    RGB_FUSION2_BLACKWELL_GPU_WATERFORCE_LAYOUT                    = 2,
    RGB_FUSION2_BLACKWELL_GPU_AORUS_WATERFORCE_LAYOUT              = 3,
    RGB_FUSION2_BLACKWELL_GPU_AORUS_MASTER_5080_LAYOUT             = 4,
    RGB_FUSION2_BLACKWELL_GPU_AORUS_MASTER_5090D_V2_ICE_LAYOUT     = 5,
};

class RGBFusion2BlackwellGPUController
{
public:
    RGBFusion2BlackwellGPUController(i2c_smbus_interface* bus, rgb_fusion_dev_id dev, std::string dev_name, int gpu_layout);
    ~RGBFusion2BlackwellGPUController();

    RGBColor        zone_color[RGB_FUSION_2_BLACKWELL_GPU_NUMBER_OF_ZONES];

    std::string     GetDeviceLocation();
    std::string     GetDeviceName();

    void            SaveConfig();

    void            SetZone(uint8_t zone, uint8_t mode, fusion2_config zone_config);
    void            SetMode(uint8_t type, uint8_t zone, uint8_t mode, fusion2_config zone_config);

    /*-----------------------------------------------------*\
    | Unchanged-zone suppression for streamed (Direct)      |
    | writes: skips the I2C write when the packet is byte-  |
    | identical to the last one written to this zone, the   |
    | last write succeeded, and it is younger than the      |
    | refresh period (re-sent after that in case the        |
    | firmware drifted). Returns true if a write was made.  |
    | SetZone/SetMode always write (and refresh the cache). |
    \*-----------------------------------------------------*/
    bool            SetZoneIfChanged(uint8_t zone, uint8_t mode, fusion2_config zone_config,
                                     std::chrono::steady_clock::time_point now,
                                     std::chrono::milliseconds refresh);

    /*-----------------------------------------------------*\
    | Transport experiment (diagnostic; off unless the      |
    | OPENRGB_BWGPU_EXPERIMENT_FILE environment variable    |
    | names a file at process start). The file is re-read   |
    | every 250 ms, so a zone's streamed packet shape can   |
    | be changed while the stack runs. One line per zone:   |
    |   zone=3 type=0x16 mode=0 sz=1 speed=3 repeat=1 hold=45|
    | type/mode/speed/brt override the packet bytes, sz>0   |
    | repeats the single color as an sz-entry palette,      |
    | repeat writes the packet N times, hold is the         |
    | streamed-write hold (ms) for that zone. A missing or  |
    | empty file clears every override.                     |
    \*-----------------------------------------------------*/
    void            PollExperiment(std::chrono::steady_clock::time_point now);
    int             ExperimentHoldMs(uint8_t zone) const;

private:
    struct ZoneExperiment
    {
        int type    = -1;
        int mode    = -1;
        int sz      = -1;
        int speed   = -1;
        int brt     = -1;
        int repeat  = 1;
        int hold_ms = -1;
    };
    ZoneExperiment                          experiment[RGB_FUSION_2_BLACKWELL_GPU_NUMBER_OF_ZONES];
    std::string                             experiment_path;
    std::chrono::steady_clock::time_point   experiment_checked{};

    i2c_smbus_interface*    bus;
    rgb_fusion_dev_id       dev;
    std::string             name;
    int                     gpu_layout;

    uint8_t                                 last_pkt[RGB_FUSION_2_BLACKWELL_GPU_NUMBER_OF_ZONES][64] = {};
    bool                                    last_pkt_valid[RGB_FUSION_2_BLACKWELL_GPU_NUMBER_OF_ZONES] = {};
    std::chrono::steady_clock::time_point   last_pkt_time[RGB_FUSION_2_BLACKWELL_GPU_NUMBER_OF_ZONES] = {};

    uint8_t         ResolveTransport(uint8_t& mode, fusion2_config& zone_config);
    int             BuildPacket(uint8_t type, uint8_t zone, uint8_t mode, const fusion2_config& zone_config, uint8_t* zone_pkt);
    void            WritePacket(uint8_t zone, const uint8_t* zone_pkt, int palette_pos, const fusion2_config& zone_config, std::chrono::steady_clock::time_point now);

};

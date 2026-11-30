/*---------------------------------------------------------*\
|| CompiledLook.cpp                                          ||
||                                                           ||
||   SPDX-License-Identifier: GPL-2.0-or-later               ||
\*---------------------------------------------------------*/

#include "CompiledLook.h"

#include "DeviceMapper.h"
#include "SceneWorker.h"         /* EvaluatedFrame */

#include "effects/EffectEngine.h"
#include "scene/SceneGraph.h"    /* ResolveWorldMatrices */

#include <exception>
#include <map>

namespace openrgb2
{

bool CompileLookLoop(const PreparedStudioScene& scene,
                     const std::vector<DeviceSnapshot>& snapshots,
                     const DeviceSnapshot& group,
                     double cycle_s,
                     LianLiWireless::PlaybackLoop& out,
                     std::string& err)
{
    const uint32_t leds = group.LedCount();
    if(!scene.doc || scene.layers.empty())
    {
        err = "no look is applied";
        return false;
    }
    if(leds == 0)
    {
        err = "the wireless group reports no LEDs";
        return false;
    }

    try
    {
        studio::EffectEngine engine;
        engine.SetLayers(scene.layers);
        const std::map<std::string, studio::Mat4> world =
            studio::ResolveWorldMatrices(*scene.doc);

        /* A private mapper: same bindings and layout as live
           output, none of its per-tick state. */
        DeviceMapper mapper;
        mapper.SetScene(scene.doc, 0);
        mapper.SyncDevices(snapshots);

        bool reached = false;
        EvaluatedFrame eval;
        eval.scene_revision = 0;
        eval.sample_time    = TimePoint{};

        auto render = [&](size_t frames)
        {
            std::vector<uint8_t> rgb(frames * leds * 3, 0);
            for(size_t f = 0; f < frames; ++f)
            {
                eval.sequence     = f + 1;
                eval.scene_time_s = cycle_s * (double)f / (double)frames;
                engine.Evaluate(*scene.doc, world, eval.scene_time_s,
                                eval.colors);
                for(const RgbFrame& fr : mapper.MapFrame(eval))
                {
                    if(!(fr.controller == group.key) ||
                       fr.colors.size() != leds)
                    {
                        continue;
                    }
                    reached = true;
                    uint8_t* px = &rgb[f * leds * 3];
                    for(uint32_t i = 0; i < leds; ++i)
                    {
                        px[i * 3]     = fr.colors[i].r;
                        px[i * 3 + 1] = fr.colors[i].g;
                        px[i * 3 + 2] = fr.colors[i].b;
                    }
                }
            }
            return rgb;
        };

        out = LianLiWireless::BuildLoopFromRenderer(cycle_s * 1000.0,
                                                    leds, render);
        if(!reached)
        {
            err = "the look does not reach the wireless fans (place "
                  "and bind them in the scene)";
            return false;
        }
        return true;
    }
    catch(const std::exception& e)
    {
        err = e.what();
        return false;
    }
}

} /* namespace openrgb2 */

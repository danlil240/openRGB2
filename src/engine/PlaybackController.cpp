/*---------------------------------------------------------*\
|| PlaybackController.cpp                                    ||
||                                                           ||
||   SPDX-License-Identifier: GPL-2.0-or-later               ||
\*---------------------------------------------------------*/

#include "PlaybackController.h"

#include "DeviceMapper.h"        /* IsWirelessGroupController */

#include "scene/SceneJson.h"     /* studio::ToJson — doc hash  */

#include <cmath>
#include <cstdio>
#include <utility>

namespace openrgb2
{

namespace
{
constexpr const char* kOwnReason =
    "uploaded playback owns the wireless group";

/* R-11 compiled-look identity: FNV-1a over the canonical
   scene JSON — any edit to the look, the layout, the colors
   or the brightness changes it (and re-uploads). */
uint64_t DocHash(const studio::SceneDocument& doc)
{
    const std::string j = studio::ToJson(doc).dump();
    uint64_t h = 1469598103934665603ull;
    for(const char ch : j)
    {
        h ^= (uint64_t)(uint8_t)ch;
        h *= 1099511628211ull;
    }
    return h;
}

/* The colors frame `phase` (wrapped) of a compiled loop shows:
   frame-major RGB, LED i of frame f at (f * leds + i) * 3. */
std::vector<RgbColor> LoopFrameColors(
    const LianLiWireless::PlaybackLoop& loop, uint32_t leds,
    double phase)
{
    std::vector<RgbColor> out;
    if(loop.frame_count == 0 || leds == 0 ||
       loop.rgb.size() != (size_t)loop.frame_count * leds * 3)
    {
        return out;
    }
    phase -= std::floor(phase);
    size_t f = (size_t)(phase * loop.frame_count);
    if(f >= loop.frame_count)
    {
        f = loop.frame_count - 1;
    }
    out.resize(leds);
    const uint8_t* px = loop.rgb.data() + f * leds * 3;
    for(uint32_t i = 0; i < leds; ++i)
    {
        out[i] = RgbColor{ px[i * 3], px[i * 3 + 1], px[i * 3 + 2] };
    }
    return out;
}
}

PlaybackController::PlaybackController(Deps deps, Config cfg)
    : deps_(std::move(deps)), cfg_(cfg), clock_(cfg.clock)
{
    if(!deps_.now)
    {
        deps_.now = [] { return Clock::now(); };
    }
}

void PlaybackController::SetSceneProvider(
    std::function<std::shared_ptr<const studio::SceneDocument>()> fn)
{
    std::lock_guard<std::mutex> lock(mutex_);
    deps_.scene = std::move(fn);
}

/*---------------------------------------------------------*\
|| Small helpers                                            ||
\*---------------------------------------------------------*/

uint32_t PlaybackController::PackColor(RgbColor c)
{
    /* OpenRGB colors are 0x00BBGGRR on the wire. */
    return uint32_t(c.r) | (uint32_t(c.g) << 8) |
           (uint32_t(c.b) << 16);
}

std::string PlaybackController::SceneKey(
    const studio::SceneDocument& doc)
{
    if(!doc.name.empty())
    {
        return "name:" + doc.name;
    }
    /* Unnamed document: stable content identity (FNV-1a over
       the canonical scene JSON). */
    const std::string j = studio::ToJson(doc).dump();
    uint64_t h = 1469598103934665603ull;
    for(const char ch : j)
    {
        h ^= (uint64_t)(uint8_t)ch;
        h *= 1099511628211ull;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "doc:%016llx",
                  (unsigned long long)h);
    return buf;
}

void PlaybackController::Changed()
{
    std::function<void()> fn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fn = deps_.changed;
    }
    if(fn)
    {
        fn();
    }
}

void PlaybackController::TouchSceneLocked(const std::string& key)
{
    for(auto it = scene_lru_.begin(); it != scene_lru_.end(); ++it)
    {
        if(*it == key)
        {
            scene_lru_.erase(it);
            break;
        }
    }
    scene_lru_.push_back(key);
    while(scene_lru_.size() > kMaxScenes)
    {
        per_scene_.erase(scene_lru_.front());
        scene_lru_.pop_front();
    }
}

void PlaybackController::PersistLocked()
{
    if(scene_key_.empty())
    {
        return;
    }
    PerScene& ps    = per_scene_[scene_key_];
    ps.mode         = requested_mode_;
    ps.params       = params_;
    TouchSceneLocked(scene_key_);
    modes_dirty_    = true;
}

void PlaybackController::FlushPersisted()
{
    std::vector<PersistedSceneMode> modes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(!modes_dirty_ || !deps_.save_modes)
        {
            /* Clear regardless — an in-memory-only controller
               must not keep the flag forever. */
            modes_dirty_ = false;
            return;
        }
        modes_dirty_ = false;
        modes.reserve(scene_lru_.size());
        for(const std::string& key : scene_lru_)
        {
            const auto it = per_scene_.find(key);
            if(it != per_scene_.end())
            {
                modes.push_back(PersistedSceneMode{
                    key, it->second.mode, it->second.params });
            }
        }
    }
    /* File I/O outside the mutex — a slow disk can never stall
       Status/Poll/Tick readers. */
    std::string err;
    if(!deps_.save_modes(modes, err))
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_detail_ = "playback profile save failed: " + err;
    }
}

size_t PlaybackController::RestoreSceneModes(
    const std::vector<PersistedSceneMode>& modes)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for(const PersistedSceneMode& m : modes)
    {
        if(m.scene_key.empty())
        {
            continue;
        }
        per_scene_[m.scene_key] = PerScene{ m.mode, m.params };
        TouchSceneLocked(m.scene_key);
    }
    return per_scene_.size();
}

bool PlaybackController::FindWireless(DeviceSnapshot& out) const
{
    if(!deps_.snapshots)
    {
        return false;
    }
    for(const DeviceSnapshot& snap : deps_.snapshots())
    {
        if(IsWirelessGroupController(snap) &&
           snap.connection == ConnectionState::Connected)
        {
            out = snap;
            return true;
        }
    }
    return false;
}

PlaybackModePatch PlaybackController::BuildPatch(
    LianLiWireless::PlaybackPreset preset,
    const PlaybackParams& params) const
{
    /* Only the controls the preset actually supports are
       patched — other fields keep the enumerated value. */
    const PlaybackPresetSupport sup = PlaybackPresetControls(preset);
    PlaybackModePatch p;
    if(sup.speed)
    {
        p.has_speed = true;
        p.speed     = (uint32_t)ClampPlaybackSpeed(params.speed);
    }
    if(sup.direction)
    {
        p.has_direction = true;
        /* MODE_DIRECTION_RIGHT == 1 (RGBControllerInterface.h). */
        p.direction     = params.reverse ? 1u : 0u;
    }
    if(sup.color)
    {
        p.has_colors = true;
        p.colors.push_back(PackColor(params.color));
    }
    return p;
}

PlaybackController::Expect PlaybackController::BuildExpect(
    const char* mode_name,
    LianLiWireless::PlaybackPreset preset,
    const PlaybackParams& params) const
{
    /* The acknowledgement surface: what RefreshStatus must
       report for the applied revision to land. */
    Expect e;
    e.mode_name = mode_name;
    const PlaybackPresetSupport sup = PlaybackPresetControls(preset);
    if(sup.speed)
    {
        e.speed = (uint32_t)ClampPlaybackSpeed(params.speed);
    }
    if(sup.direction)
    {
        e.check_direction = true;
        e.direction       = params.reverse ? 1u : 0u;
    }
    if(sup.color)
    {
        e.check_color = true;
        e.color       = PackColor(params.color);
    }
    return e;
}

bool PlaybackController::BackendReports(const Expect& exp,
                                        const DeviceKey& key)
{
    if(!deps_.active_mode)
    {
        return false;
    }
    BackendModeReport rep;
    if(!deps_.active_mode(key, rep) || !rep.valid)
    {
        return false;
    }
    if(rep.name != exp.mode_name)
    {
        return false;
    }
    if(exp.speed != 0 && rep.speed != exp.speed)
    {
        return false;
    }
    if(exp.check_direction && rep.direction != exp.direction)
    {
        return false;
    }
    if(exp.check_color &&
       (rep.colors.empty() || rep.colors[0] != exp.color))
    {
        return false;
    }
    return true;
}

void PlaybackController::MarkFailedLocked(const std::string& detail)
{
    upload_        = UploadState::Failed;
    status_detail_ = detail;
    ack_pending_   = false;
}

/*---------------------------------------------------------*\
|| Requests                                                 ||
\*---------------------------------------------------------*/

PlaybackController::Result PlaybackController::Request(
    PlaybackMode mode, PlaybackControl control,
    const PlaybackParams& params)
{
    std::shared_ptr<const studio::SceneDocument> doc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        doc = deps_.scene ? deps_.scene() : nullptr;
        /* An explicit choice replaces a restore still waiting
           for the wireless group. */
        restore_pending_ = false;
    }
    return RequestImpl(mode, control, params, doc);
}

PlaybackController::Result PlaybackController::RequestImpl(
    PlaybackMode mode, PlaybackControl control,
    const PlaybackParams& params,
    const std::shared_ptr<const studio::SceneDocument>& doc,
    bool force_restore)
{
    Result        r;
    const TimePoint now = deps_.now();
    DeviceSnapshot    wireless;
    /* F01: wireless_key_ is mutex_-guarded state — every
       unlocked dep call below uses this snapshot, never the
       member itself. */
    DeviceKey         owned_key;
    bool              to_animation = false;
    bool              to_live      = false;
    bool              control_only_req = false;
    bool              early_accept     = false;
    /* The controller already owned (suppressed) the target lane
       before this request — an animation->animation switch. A
       failed switch must then leave the suppression in place:
       the previous upload is still Active and owns the group,
       so releasing it would let live frames reach the owned
       group until the ack watchdog notices. */
    bool              lane_owned_before = false;
    std::string       sdk_name;
    LianLiWireless::PlaybackPreset want_preset =
        LianLiWireless::PlaybackPreset::SpectrumCycle;
    /* R-11: the request compiles the scene's own look. The
       identity hash is computed before the lock (JSON dump). */
    bool              want_compiled = false;
    double            want_cycle_s  = 0.0;
    const uint64_t    want_hash =
        (doc && mode == PlaybackMode::AnimationPlayback)
            ? DocHash(*doc) : 0;

    /*---- Validate + plan under the lock -------------------*/
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(transition_)
        {
            /* Mode changes are serialized — a second request
               while one is in flight is rejected, never
               silently queued. */
            r.reason = "a playback transition is already in progress";
            status_detail_ = r.reason;
            return r;
        }
        if(doc)
        {
            scene_key_ = SceneKey(*doc);
        }

        const ScenePlaybackCaps caps = ClassifyScenePlayback(doc.get());
        if(mode == PlaybackMode::AnimationPlayback)
        {
            if(!caps.caps.animation_playback)
            {
                r.reason = caps.reason;
                status_detail_ = r.reason;
                return r;
            }
            want_compiled = caps.compiled;
            want_cycle_s  = caps.compiled_cycle_s;
            const bool transport = want_compiled
                ? (deps_.compile_loop && deps_.upload_loop)
                : static_cast<bool>(deps_.select_mode);
            if(!transport || !deps_.set_suppressed ||
               !deps_.snapshots)
            {
                r.reason = "no backend transport configured";
                status_detail_ = r.reason;
                return r;
            }
            if(!FindWireless(wireless))
            {
                r.reason = "no Lian Li wireless group is connected";
                status_detail_ = r.reason;
                return r;
            }
            sdk_name = want_compiled
                ? std::string(kCompiledLoopModeName)
                : PlaybackPresetSdkName(caps.preset);
            bool offered = false;
            for(const std::string& m : wireless.modes)
            {
                if(m == sdk_name)
                {
                    offered = true;
                    break;
                }
            }
            if(!offered)
            {
                r.reason = want_compiled
                    ? "the running backend cannot play compiled "
                      "looks (no 'Compiled loop' mode on the "
                      "wireless group) — update OpenRGB.exe"
                    : "the backend does not offer mode '" +
                      sdk_name + "' on the wireless group";
                status_detail_ = r.reason;
                return r;
            }
            want_preset = caps.preset;
            /* NOTE: the loop geometry is computed AFTER the
               lock releases — BuildPlaybackLoop runs the full
               tinyuz/divsufsort compression for large loops
               and must never hold mutex_ (blocks Status/Poll). */
        }
        else if(mode == PlaybackMode::LiveEffects &&
                !caps.caps.live_effects          &&
                (upload_ == UploadState::Uploading ||
                 upload_ == UploadState::Active))
        {
            /* The symmetric refusal (BUG-1): the applied
               scene's effect names an uploaded-only preset
               that resolves to NO live layer stack — the
               switch would evaluate an empty stack and black
               out every LED while reporting live delivery.
               Refusing while an upload is in flight or owning
               the group preserves the running loop and keeps
               the recorded selection; the reason is already
               on the wire as unavailable_reason. With nothing
               owned (None) or a FAILED upload the request
               still runs — it is the cheap no-op and, after a
               failure, the explicit lane-restore recovery
               path (playback_mode_test TestFailedRestore). */
            r.reason = caps.reason;
            status_detail_ = r.reason;
            return r;
        }

        /* Idempotent no-op: identical already-applied state. */
        const bool same_params =
            params.speed   == params_.speed   &&
            params.reverse == params_.reverse &&
            params.color   == params_.color;
        /* Idempotent no-op: identical already-applied state.
           For Live this additionally requires the lane to be
           actually released — after a FAILED upload the
           applied mode reads LiveEffects while the lane is
           still suppressed; an explicit Live request must
           then run the real restore path, not swallow
           silently. */
        const bool live_is_rest =
            mode == PlaybackMode::LiveEffects &&
            applied_mode_ == PlaybackMode::LiveEffects &&
            upload_ == UploadState::None &&
            !suppressed_ && !has_wireless_;
        /* Identical applied state INCLUDES the preset identity
           (F03): a preset->preset change with equal speed/
           reverse/color/control is NOT a no-op — the backend
           still runs the old mode until select_mode lands the
           new one. Mirrors the control_only check below. */
        /* Upload identity: the preset, or (R-11) the compiled
           look's document hash — an edited look re-uploads. */
        const bool same_upload = caps.compiled
            ? (compiled_ && want_hash == compiled_hash_)
            : (!compiled_ && caps.preset == preset_);
        const bool anim_is_same =
            mode == PlaybackMode::AnimationPlayback &&
            applied_mode_ == PlaybackMode::AnimationPlayback &&
            upload_ == UploadState::Active &&
            same_upload &&
            same_params && control == control_;
        /* force_restore (Task 3.7 RevalidateAndRestore) skips
           the idempotent no-op: it runs only after the backend's
           reported state proved the bookkeeping stale, so the
           "already applied" shortcut must not fire. */
        if(!force_restore && !ack_pending_ &&
           (live_is_rest || anim_is_same))
        {
            /* The persisted per-scene selection records THIS
               request — a stale requested_mode_/params_ left
               by an earlier failed transition must not leak
               into the per-scene store. */
            requested_mode_ = mode;
            params_         = params;
            r.accepted = true;
            r.revision = applied_param_rev_;
            PersistLocked();
            early_accept = true;
        }
        else if((power_gate_ || output_hold_) && !force_restore)
        {
            /* Parked across the power gate (Task 5.4) or the
               Task 11 calibration output hold: the request is
               already validated above, so record the
               selection + intent and DO NOT write — the
               suspend/wake window (or the calibration
               session's group ownership) must see zero
               hardware writes from the request path, matching
               the lifecycle's own SetIntendedControl parking.
               Poll() replays the parked intent through this
               same validated path the first ungated tick;
               the latest parked intent wins. */
            requested_mode_    = mode;
            requested_control_ =
                mode == PlaybackMode::AnimationPlayback
                    ? control : PlaybackControl::Playing;
            params_            = params;
            deferred_request_  = true;
            hold_overridden_   = true;
            r.accepted = true;
            r.pending  = true;
            r.revision = requested_rev_;
            PersistLocked();
            early_accept = true;
        }
        else
        {
            /* Control-only request on an acknowledged upload —
               the uploaded loop already matches, so pause/stop/
               resume needs no new select: it runs the transport-
               control path directly. */
            const bool control_only =
                mode == PlaybackMode::AnimationPlayback &&
                applied_mode_ == PlaybackMode::AnimationPlayback &&
                upload_ == UploadState::Active && !ack_pending_ &&
                same_params && same_upload &&
                control != control_;
            if(control_only)
            {
                transition_        = true;
                ++epoch_;
                requested_mode_    = mode;
                requested_control_ = control;
                if(!force_restore)
                {
                    /* USER intent only — the lifecycle's own
                       force_restore write is not a user request
                       and must not mark the hold overridden
                       (HoldOverridden contract); otherwise a
                       mid-failing wake restore would wrongly
                       block the deferral-revert in
                       PowerLifecycle::AttemptRestore. */
                    hold_overridden_ = true;
                }
                ++next_rev_;
                requested_rev_ = next_rev_;
                PersistLocked();
                control_only_req = true;
            }
            else
            {
                /* Claim the transition. */
                transition_ = true;
                ++epoch_;
                to_animation =
                    (mode == PlaybackMode::AnimationPlayback);
                lane_owned_before =
                    to_animation && suppressed_ && has_wireless_ &&
                    wireless_key_ == wireless.key;
                /* Back to live only needs a transition when an
                   owned group actually exists — has_wireless_ is
                   set and cleared together with upload state. */
                to_live      = (mode == PlaybackMode::LiveEffects &&
                                has_wireless_);
                /* Snapshot the owned-group key under the lock —
                   the blocking dep calls below run unlocked and
                   must never read wireless_key_ directly. */
                owned_key    = wireless_key_;
                requested_mode_    = mode;
                requested_control_ =
                    to_animation ? control : PlaybackControl::Playing;
                if(!force_restore)
                {
                    hold_overridden_ = true;   /* user intent only */
                }
            }
        }
    }

    if(early_accept)
    {
        /* The mutex is released — durable persistence may do
           file I/O. */
        FlushPersisted();
        return r;
    }

    /*---- Blocking section — no lock held ------------------*/
    std::string io_err;
    bool        live_needs_ack = false;
    if(control_only_req)
    {
        DoControl(control, io_err);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            transition_ = false;
            if(!io_err.empty())
            {
                status_detail_ = io_err;
                r.reason       = io_err;
                return r;
            }
            r.accepted = true;
            r.pending  = ack_pending_;
            r.revision = requested_rev_;
        }
        FlushPersisted();
        Changed();
        return r;
    }
    PlaybackLoopGeometry geometry;
    std::shared_ptr<const LianLiWireless::PlaybackLoop> compiled_loop;
    if(to_animation && want_compiled)
    {
        /* R-11: render + compress the scene's look for the
           group OUTSIDE the mutex (tens of ms). */
        LianLiWireless::PlaybackLoop loop;
        std::string cerr;
        bool ok = false;
        try
        {
            ok = doc && deps_.compile_loop(*doc, wireless,
                                           want_cycle_s, loop, cerr);
        }
        catch(const std::exception& e)
        {
            cerr = e.what();
        }
        if(!ok || loop.frame_count == 0)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            transition_    = false;
            r.reason       = cerr.empty()
                ? "the look could not be compiled for the fans"
                : "the look could not be compiled for the fans: " +
                  cerr;
            status_detail_ = r.reason;
            return r;
        }
        geometry.frame_count      = loop.frame_count;
        geometry.cycle_s          = loop.effective_cycle_ms / 1000.0;
        geometry.frame_interval_s = geometry.cycle_s / loop.frame_count;
        compiled_loop = std::make_shared<const LianLiWireless::PlaybackLoop>(
            std::move(loop));
    }
    else if(to_animation)
    {
        /* Build the loop geometry OUTSIDE the mutex —
           BuildPlaybackLoop runs the full tinyuz/divsufsort
           compression for large loops and must never hold
           mutex_ (it would block Status/Poll/Tick reads). */
        try
        {
            geometry = EffectiveLoopGeometry(want_preset,
                                             params,
                                             wireless.LedCount());
        }
        catch(const std::exception& e)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            transition_    = false;
            r.reason       = e.what();
            status_detail_ = r.reason;
            return r;
        }
    }
    if(to_animation)
    {

        /* One producer: suppress FIRST (subsequent live
           submissions reject with reason), then invalidate
           queued work, then serialize behind the last
           in-flight send — a queued live frame can never
           overwrite the new uploaded loop. */
        deps_.set_suppressed(wireless.key, true, kOwnReason);
        if(deps_.drop_pending)
        {
            deps_.drop_pending(wireless.key);
        }
        if(deps_.wait_idle &&
           !deps_.wait_idle(wireless.key, cfg_.drain_timeout))
        {
            if(!lane_owned_before)
            {
                deps_.set_suppressed(wireless.key, false, "");
            }
            std::lock_guard<std::mutex> lock(mutex_);
            transition_      = false;
            r.reason = "a live send could not drain before the "
                       "mode switch; retry";
            status_detail_   = r.reason;
            return r;
        }
        const PlaybackModePatch patch =
            BuildPatch(want_preset, params);
        const bool sent = want_compiled
            ? deps_.upload_loop(wireless.key, *compiled_loop, io_err)
            : deps_.select_mode(wireless.key, sdk_name, patch, io_err);
        if(!sent)
        {
            if(!lane_owned_before)
            {
                deps_.set_suppressed(wireless.key, false, "");
            }
            std::lock_guard<std::mutex> lock(mutex_);
            transition_ = false;
            r.reason    = io_err.empty() ? "mode select failed"
                                         : io_err;
            status_detail_ = r.reason;
            return r;
        }
    }
    else if(to_live)
    {
        DeviceSnapshot ws;
        if(FindWireless(ws))
        {
            /* Invalidate obsolete live work and serialize
               behind in-flight sends BEFORE selecting Direct —
               then the lane stays suppressed until the backend
               reports Direct applied (the ack path resumes
               it). */
            if(deps_.drop_pending)
            {
                deps_.drop_pending(owned_key);
            }
            if(deps_.wait_idle)
            {
                deps_.wait_idle(owned_key, cfg_.drain_timeout);
            }
            if(deps_.set_custom_mode &&
               !deps_.set_custom_mode(owned_key, io_err))
            {
                std::lock_guard<std::mutex> lock(mutex_);
                transition_      = false;
                status_detail_   = io_err;
                r.reason = "could not restore the direct mode: " +
                           io_err;
                return r;
            }
            live_needs_ack = deps_.set_custom_mode != nullptr;
        }
        /* else: the group is gone — nothing on hardware needs
           restoring; the commit below lands live immediately. */
    }

    /*---- Commit -------------------------------------------*/
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++next_rev_;
        requested_rev_ = next_rev_;
        params_         = params;   /* persisted selection    */

        if(to_animation)
        {
            /* A genuine preset change (animation -> animation on
               a different preset) is a preset-identity
               transition too — compare BEFORE preset_ is
               overwritten so preset_revision tracks identity
               on ack (F03). */
            const bool preset_changed = want_compiled
                ? !(compiled_ && want_hash == compiled_hash_)
                : (compiled_ || want_preset != preset_);
            has_wireless_   = true;
            wireless_key_   = wireless.key;
            wireless_gen_   = wireless.topology_generation;
            wireless_leds_  = wireless.LedCount();
            suppressed_     = true;
            upload_         = UploadState::Uploading;
            status_detail_.clear();
            compiled_       = want_compiled;
            if(want_compiled)
            {
                compiled_hash_         = want_hash;
                compiled_loop_         = compiled_loop;
                compiled_look_cycle_s_ = want_cycle_s;
                /* The backend reports only the mode name. */
                expect_           = Expect{};
                expect_.mode_name = kCompiledLoopModeName;
            }
            else
            {
                preset_ = want_preset;
                compiled_loop_.reset();
                expect_ = BuildExpect(sdk_name.c_str(),
                                      want_preset, params);
            }
            geometry_       = geometry;
            pending_param_rev_ = next_rev_;
            if(applied_mode_ != PlaybackMode::AnimationPlayback ||
               preset_changed)
            {
                pending_preset_rev_ = next_rev_;
            }
            ack_pending_  = true;
            ack_deadline_ = now + cfg_.ack_timeout;
            next_refresh_ = now;
            r.pending     = true;
        }
        else if(to_live && live_needs_ack)
        {
            /* Applied state stays animation until Direct is
               reported — then the ack path resumes the lane. */
            expect_         = Expect{};
            expect_.mode_name = "Direct";
            pending_param_rev_ = next_rev_;
            ack_pending_  = true;
            ack_deadline_ = now + cfg_.ack_timeout;
            next_refresh_ = now;
            r.pending     = true;
        }
        else if(to_live)
        {
            /* The group is gone — nothing to wait on. */
            applied_mode_      = PlaybackMode::LiveEffects;
            control_           = PlaybackControl::Playing;
            upload_            = UploadState::None;
            status_detail_.clear();
            applied_param_rev_ = next_rev_;
            suppressed_        = false;
            has_wireless_      = false;
        }
        else
        {
            /* Already live: nothing to transition. */
            applied_mode_ = PlaybackMode::LiveEffects;
            control_      = PlaybackControl::Playing;
            upload_       = UploadState::None;
            status_detail_.clear();
            applied_param_rev_ = next_rev_;
            suppressed_        = false;
        }
        transition_ = false;
        PersistLocked();
        r.accepted = true;
        r.revision = requested_rev_;
    }
    if(to_live && !live_needs_ack)
    {
        /* Lane resume follows the same ordering as the ack
           path: delivered-state reset first, then submissions
           flow again. */
        if(deps_.reset_delivered)
        {
            deps_.reset_delivered(owned_key);
        }
        if(deps_.set_suppressed)
        {
            deps_.set_suppressed(owned_key, false, "");
        }
    }
    FlushPersisted();
    Changed();
    return r;
}

/*---------------------------------------------------------*\
|| Scene persistence                                        ||
\*---------------------------------------------------------*/

PlaybackController::Result PlaybackController::OnSceneApplied(
    std::shared_ptr<const studio::SceneDocument> doc)
{
    if(!doc)
    {
        Result r;
        r.reason = "no scene document";
        std::lock_guard<std::mutex> lock(mutex_);
        last_apply_result_ = r;
        return r;
    }
    PerScene   choice;
    const std::string key = SceneKey(*doc);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        scene_key_ = key;
        const auto it = per_scene_.find(key);
        if(it != per_scene_.end())
        {
            choice = it->second;
            TouchSceneLocked(key);
        }
    }
    /* Re-apply the scene's persisted selection. A scene that
       never chose playback defaults to live; one whose
       persisted animation no longer qualifies under the NEW
       document's capabilities falls back to live — the
       persisted choice is kept so a qualifying reload can
       still restore it. */
    const PerScene wanted = choice;
    bool fell_back = false;
    if(choice.mode == PlaybackMode::AnimationPlayback &&
       !ClassifyScenePlayback(doc.get()).caps.animation_playback)
    {
        choice.mode = PlaybackMode::LiveEffects;
        fell_back   = true;
    }
    /* The Result is surfaced, never dropped (F03): a rejected
       re-apply (persisted preset no longer qualifies, the
       backend refuses the mode, a transition is in flight)
       reaches the caller and LastApplyResult(). */
    /* R-1: an engaged tray hold/Off survives the re-apply (a
       tray workspace switch must not silently resume a loop the
       user turned off) — the selection lands with the
       override's control, and its release resumes Playing. */
    PlaybackControl control = PlaybackControl::Playing;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(ovr_engaged_ &&
           choice.mode == PlaybackMode::AnimationPlayback)
        {
            control = ovr_blackout_ ? PlaybackControl::Stopped
                                    : PlaybackControl::Paused;
        }
    }
    const Result r = RequestImpl(choice.mode, control,
                                 choice.params, doc);
    /* A persisted Animation selection refused only because the
       wireless group is not there yet stays wanted: Poll()
       restores it when the group connects. */
    bool await_group = false;
    if(!r.accepted && choice.mode == PlaybackMode::AnimationPlayback)
    {
        DeviceSnapshot ws;
        await_group = !FindWireless(ws);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        restore_pending_   = await_group;
        last_apply_result_ = r;
        if(fell_back)
        {
            /* The fallback above is not the user's choice: the
               request just recorded Live for this scene, so put
               the scene's own selection back. An edit that
               qualifies again (a look sped back up under the
               loop limit) then restores Animation by itself. */
            per_scene_[key] = wanted;
            TouchSceneLocked(key);
            modes_dirty_ = true;
        }
        if(ovr_engaged_)
        {
            ovr_prior_         = PlaybackControl::Playing;
            ovr_applied_       = control;
            ovr_applied_valid_ =
                r.accepted &&
                choice.mode == PlaybackMode::AnimationPlayback;
        }
    }
    if(fell_back)
    {
        /* The request above already saved Live for this scene.
           Save the corrected choice now: a restart before the
           next playback request must not come back with Live. */
        FlushPersisted();
    }
    return r;
}

PlaybackController::Result PlaybackController::LastApplyResult() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return last_apply_result_;
}

/*---------------------------------------------------------*\
|| R-1 user override (tray hold / Off)                      ||
\*---------------------------------------------------------*/

PlaybackController::Result PlaybackController::SetUserOverride(
    bool hold, bool blackout)
{
    Result          r;
    PlaybackMode    mode    = PlaybackMode::LiveEffects;
    PlaybackParams  params;
    PlaybackControl want    = PlaybackControl::Playing;
    const bool      engaged = hold || blackout;
    /* Restored when the request is refused as busy, so the
       Poll retry re-runs the same transition. */
    bool            was_engaged       = false;
    PlaybackControl was_prior         = PlaybackControl::Playing;
    bool            was_applied_valid = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        was_engaged       = ovr_engaged_;
        was_prior         = ovr_prior_;
        was_applied_valid = ovr_applied_valid_;
        const bool animation =
            requested_mode_ == PlaybackMode::AnimationPlayback;
        ovr_hold_     = hold;
        ovr_blackout_ = blackout;
        ovr_retry_    = false;
        if(engaged && !ovr_engaged_)
        {
            ovr_prior_         = animation ? requested_control_
                                           : PlaybackControl::Playing;
            ovr_applied_valid_ = false;
        }
        const bool releasing = !engaged && ovr_engaged_;
        ovr_engaged_ = engaged;
        mode   = requested_mode_;
        params = params_;
        r.accepted = true;
        if(!animation)
        {
            /* Live output: the worker hold + mapper scale own it. */
            if(!engaged)
            {
                ovr_applied_valid_ = false;
            }
            return r;
        }
        if(engaged)
        {
            want = blackout ? PlaybackControl::Stopped
                            : PlaybackControl::Paused;
        }
        else
        {
            if(!releasing)
            {
                return r;              /* nothing was engaged */
            }
            const bool user_took_over =
                ovr_applied_valid_ && requested_control_ != ovr_applied_;
            ovr_applied_valid_ = false;
            if(user_took_over)
            {
                return r;              /* keep the user's choice */
            }
            want = ovr_prior_;
        }
        if(requested_control_ == want)
        {
            if(engaged)
            {
                ovr_applied_       = want;
                ovr_applied_valid_ = true;
            }
            return r;
        }
    }

    r = Request(mode, want, params);

    std::lock_guard<std::mutex> lock(mutex_);
    if(r.accepted)
    {
        if(engaged)
        {
            ovr_applied_       = want;
            ovr_applied_valid_ = true;
        }
    }
    else if(r.reason == "a playback transition is already in progress")
    {
        ovr_engaged_       = was_engaged;
        ovr_prior_         = was_prior;
        ovr_applied_valid_ = was_applied_valid;
        ovr_retry_         = true;
    }
    return r;
}

bool PlaybackController::UserOverrideActive() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return ovr_engaged_;
}

void PlaybackController::SetTransitionBusyForTesting(bool busy)
{
    std::lock_guard<std::mutex> lock(mutex_);
    transition_ = busy;
}

/*---------------------------------------------------------*\
|| Transport control (pause / stop / resume)                ||
\*---------------------------------------------------------*/

void PlaybackController::DoControl(PlaybackControl control,
                                   std::string& err)
{
    DeviceSnapshot    wireless;
    LianLiWireless::PlaybackPreset preset;
    PlaybackParams    params;
    PlaybackLoopGeometry geometry;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        preset   = preset_;
        params   = params_;
        geometry = geometry_;
    }

    if(control == PlaybackControl::Playing)
    {
        /* Resume: re-upload the preset — a direct-mode write
           (pause/stop) ended the device's own loop. */
        if(!FindWireless(wireless))
        {
            err = "the wireless group disappeared";
            return;
        }
        PlaybackModePatch patch;
        std::string       name;
        bool              compiled = false;
        std::shared_ptr<const LianLiWireless::PlaybackLoop> loop;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            compiled = compiled_;
            loop     = compiled_loop_;
            patch = BuildPatch(preset_, params_);
            name  = compiled ? std::string(kCompiledLoopModeName)
                             : PlaybackPresetSdkName(preset_);
        }
        const bool sent = compiled
            ? (loop && deps_.upload_loop &&
               deps_.upload_loop(wireless.key, *loop, err))
            : deps_.select_mode(wireless.key, name, patch, err);
        if(!sent)
        {
            if(err.empty())
            {
                err = "the compiled loop could not be re-uploaded";
            }
            return;
        }
        const TimePoint now = deps_.now();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++next_rev_;
            requested_rev_     = next_rev_;
            pending_param_rev_ = next_rev_;
            if(compiled)
            {
                expect_           = Expect{};
                expect_.mode_name = kCompiledLoopModeName;
            }
            else
            {
                expect_ = BuildExpect(name.c_str(), preset_, params_);
            }
            upload_            = UploadState::Uploading;
            ack_pending_       = true;
            ack_deadline_      = now + cfg_.ack_timeout;
            next_refresh_      = now;
        }
        return;
    }

    /* Paused / Stopped: the direct mode takes the group back
       from the uploaded loop, then ONE complete-controller
       frame lands the hold state — a sampled frame for pause,
       black for stop. */
    if(!FindWireless(wireless))
    {
        err = "the wireless group disappeared";
        return;
    }
    if(deps_.set_custom_mode &&
       !deps_.set_custom_mode(wireless.key, err))
    {
        return;
    }
    std::vector<RgbColor> colors;
    if(control == PlaybackControl::Paused)
    {
        const TimePoint now = deps_.now();
        double phase = 0.0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto p = clock_.Phase(now, geometry.cycle_s);
            if(p)
            {
                phase = *p;
            }
            else
            {
                /* Local-timeline fallback — the hold is the
                   frame the loop would show at this instant. */
                const double elapsed = std::chrono::duration<double>(
                    now - active_since_).count();
                phase = geometry.cycle_s > 0.0
                    ? elapsed / geometry.cycle_s : 0.0;
            }
        }
        std::shared_ptr<const LianLiWireless::PlaybackLoop> loop;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            loop = compiled_ ? compiled_loop_ : nullptr;
        }
        colors = loop
            ? LoopFrameColors(*loop, wireless.LedCount(), phase)
            : sampler_.Sample(preset, params,
                              wireless.LedCount(),
                              geometry.frame_count, phase);
    }
    else
    {
        colors.assign(wireless.LedCount(), RgbColor{ 0, 0, 0 });
    }

    if(deps_.direct_submit)
    {
        RgbFrame frame;
        frame.controller          = wireless.key;
        frame.topology_generation = wireless.topology_generation;
        frame.sample_time         = deps_.now();
        frame.synthetic           = true;
        frame.colors              = std::move(colors);
        const SubmitResult r = deps_.direct_submit(frame);
        if(r.status == SubmitStatus::Rejected)
        {
            err = r.reason;
            return;
        }
    }

    /* Wired peers converge on the same held state. */
    if(control == PlaybackControl::Stopped && deps_.wired_submit &&
       deps_.wired_targets)
    {
        for(const DeviceSnapshot& t : deps_.wired_targets())
        {
            RgbFrame frame;
            frame.controller          = t.key;
            frame.topology_generation = t.topology_generation;
            frame.sample_time         = deps_.now();
            frame.synthetic           = true;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                frame.sequence = ++wired_seq_;
            }
            frame.colors.assign(t.LedCount(), RgbColor{0,0,0});
            deps_.wired_submit(frame);
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        control_ = control;
    }
}

/*---------------------------------------------------------*\
|| Wired producer (scene-clock hook)                        ||
\*---------------------------------------------------------*/

void PlaybackController::Tick(TimePoint now)
{
    LianLiWireless::PlaybackPreset preset;
    PlaybackParams       params;
    PlaybackLoopGeometry geometry;
    double               cycle_s = 0.0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(applied_mode_ != PlaybackMode::AnimationPlayback ||
           upload_      != UploadState::Active             ||
           control_     != PlaybackControl::Playing        ||
           compiled_)
        {
            /* R-11: a compiled look's wired devices run the
               live evaluator on the loop's clock
               (CompiledSceneTime) — nothing to bake here. */
            return;
        }
        if(now - last_wired_send_ < cfg_.wired_frame_interval)
        {
            return;
        }
        preset   = preset_;
        params   = params_;
        geometry = geometry_;
        cycle_s  = geometry_.cycle_s;
    }

    /* The validated wireless clock drives the phase when
       Healthy; otherwise the honest fallback is the local
       timeline anchored at activation (status reports the
       real sync health — never a false lock). */
    double phase = 0.0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto p = clock_.Phase(now, cycle_s);
        if(p)
        {
            phase = *p;
        }
        else if(cycle_s > 0.0)
        {
            phase = std::chrono::duration<double>(
                now - active_since_).count() / cycle_s;
        }
        last_wired_send_ = now;
    }

    if(!deps_.wired_targets || !deps_.wired_submit ||
       geometry.frame_count == 0)
    {
        return;
    }
    for(const DeviceSnapshot& t : deps_.wired_targets())
    {
        if(t.connection != ConnectionState::Connected)
        {
            continue;
        }
        std::vector<RgbColor> colors =
            sampler_.Sample(preset, params, t.LedCount(),
                            geometry.frame_count, phase);
        if(colors.empty())
        {
            continue;
        }
        RgbFrame frame;
        frame.controller          = t.key;
        frame.topology_generation = t.topology_generation;
        frame.sample_time         = now;
        frame.synthetic           = true;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            frame.sequence = ++wired_seq_;
        }
        frame.colors = std::move(colors);
        /* Rejections (lane gone, generation bump) are absorbed
           by the pipeline's own counters — bounded, never
           silently lost. */
        deps_.wired_submit(frame);
    }
}

/*---------------------------------------------------------*\
|| Maintenance (owner-loop hook)                            ||
\*---------------------------------------------------------*/

void PlaybackController::Poll(TimePoint now)
{
    /*---- Parked-request replay (Task 5.4) ------------------*\
    || A request recorded while the power gate held re-runs    ||
    || through the normal validated path on the first ungated  ||
    || tick — never written across the suspend boundary, never ||
    || silently dropped (a post-wake rejection is reported in  ||
    || status_detail_ honestly).                               ||
    \*---------------------------------------------------------*/
    {
        bool            replay  = false;
        PlaybackMode    mode    = PlaybackMode::LiveEffects;
        PlaybackControl control = PlaybackControl::Playing;
        PlaybackParams  params;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(deferred_request_ && !transition_ &&
               !power_gate_ && !output_hold_)
            {
                deferred_request_ = false;
                replay            = true;
                mode              = requested_mode_;
                control           = requested_control_;
                params            = params_;
            }
        }
        if(replay)
        {
            std::shared_ptr<const studio::SceneDocument> doc;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                doc = deps_.scene ? deps_.scene() : nullptr;
            }
            const Result r = RequestImpl(mode, control, params, doc);
            if(!r.accepted)
            {
                std::lock_guard<std::mutex> lock(mutex_);
                status_detail_ =
                    "playback request parked across the power "
                    "gate failed on replay: " + r.reason;
            }
            Changed();
            return;   /* maintenance continues next tick */
        }
    }

    /*---- R-1 user-override retry ---------------------------*\
    || A tray hold/Off refused because another transition was  ||
    || in flight re-runs here once the controller is free.     ||
    \*---------------------------------------------------------*/
    {
        bool retry    = false;
        bool hold     = false;
        bool blackout = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(ovr_retry_ && !transition_)
            {
                ovr_retry_ = false;
                retry      = true;
                hold       = ovr_hold_;
                blackout   = ovr_blackout_;
            }
        }
        if(retry)
        {
            SetUserOverride(hold, blackout);
            Changed();
            return;   /* maintenance continues next tick */
        }
    }

    /*---- Persisted-selection restore awaiting the group -----*\
    || At engine start the scene is applied before the backend  ||
    || has detected the wireless fans, so the persisted         ||
    || Animation selection is refused ("no Lian Li wireless     ||
    || group is connected"). Check once a second and re-run the ||
    || same restore path when the group connects.               ||
    \*---------------------------------------------------------*/
    {
        bool check = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(restore_pending_ && !transition_ && !power_gate_ &&
               !output_hold_ && now >= next_restore_check_)
            {
                check               = true;
                next_restore_check_ = now + std::chrono::seconds(1);
            }
        }
        DeviceSnapshot ws;
        if(check && FindWireless(ws))
        {
            std::shared_ptr<const studio::SceneDocument> doc;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                restore_pending_ = false;
                doc = deps_.scene ? deps_.scene() : nullptr;
            }
            if(doc)
            {
                OnSceneApplied(doc);   /* re-arms itself if the
                                          group vanished again */
            }
            Changed();
            return;   /* maintenance continues next tick */
        }
    }

    /*---- Gather due work ----------------------------------*/
    bool     do_refresh  = false;
    bool     do_clock    = false;
    bool     do_control  = false;
    uint64_t epoch       = 0;
    DeviceKey key;
    Expect   exp;
    PlaybackControl want_control = PlaybackControl::Playing;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(transition_ || power_gate_ || output_hold_)
        {
            /* A serialized transition is in flight — or the
               lifecycle parked the controller across a suspend,
               or a calibration session owns the group (Task
               11): no acknowledgement refresh, clock sampling,
               or transport control may run while the power
               gate or output hold is set (Task 3.7). */
            return;
        }
        epoch = epoch_;
        key   = wireless_key_;

        if(suppressed_ && has_wireless_ && deps_.set_suppressed)
        {
            /* A lane recreated by a topology change loses its
               suppression flag — re-assert it (idempotent).
               This runs under the lock deliberately: the dep is
               a non-blocking flag set on the lane, and checking
               suppressed_/has_wireless_ then calling unlocked
               would reopen a check/act race against a
               concurrent Request releasing the lane. */
            deps_.set_suppressed(wireless_key_, true, kOwnReason);
        }

        if(ack_pending_ && now >= next_refresh_ &&
           deps_.refresh_status)
        {
            do_refresh = true;
            exp        = expect_;
        }
        if(upload_ == UploadState::Active &&
           applied_mode_ == PlaybackMode::AnimationPlayback &&
           control_ == PlaybackControl::Playing &&
           deps_.clock_sample &&
           now - last_clock_poll_ >= cfg_.clock_poll_interval)
        {
            do_clock = true;
        }
        if(upload_ == UploadState::Active &&
           applied_mode_ == PlaybackMode::AnimationPlayback &&
           !ack_pending_ &&
           control_ != requested_control_)
        {
            do_control   = true;
            want_control = requested_control_;
            transition_  = true;   /* serialize like a request */
        }
    }

    /*---- Acknowledgement polling (unlocked I/O) ------------*/
    if(do_refresh)
    {
        bool applied = false;
        std::string io_err;
        if(deps_.refresh_status(io_err))
        {
            applied = BackendReports(exp, key);
        }
        bool           resumed_live = false;
        bool           run_control  = false;
        PlaybackControl want        = PlaybackControl::Playing;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(epoch_ == epoch && ack_pending_)
            {
                if(applied)
                {
                    /* The backend reported the expected mode:
                       the requested revision is now applied. */
                    ack_pending_       = false;
                    applied_param_rev_ = pending_param_rev_;
                    if(requested_mode_ ==
                       PlaybackMode::AnimationPlayback)
                    {
                        applied_preset_rev_ = pending_preset_rev_;
                        applied_mode_       =
                            PlaybackMode::AnimationPlayback;
                        upload_             = UploadState::Active;
                        active_since_       = now;
                        clock_.Reset();
                        if(requested_control_ ==
                           PlaybackControl::Playing)
                        {
                            control_ = PlaybackControl::Playing;
                        }
                        else
                        {
                            run_control = true;
                            want        = requested_control_;
                        }
                    }
                    else
                    {
                        /* "Direct" reported — the uploaded loop
                           is released. Resume the lane AFTER
                           its delivered-state reset so the
                           next freshly evaluated complete-
                           group frame always delivers. */
                        applied_mode_ = PlaybackMode::LiveEffects;
                        upload_       = UploadState::None;
                        control_      = PlaybackControl::Playing;
                        suppressed_   = false;
                        /* Ownership released — has_wireless_ is
                           set and cleared together with upload
                           state, so a later Live request is the
                           cheap no-op again. The lane un-suppress
                           below uses the captured `key`. */
                        has_wireless_ = false;
                        wireless_key_ = DeviceKey{};
                        wireless_gen_ = 0;
                        wireless_leds_= 0;
                        status_detail_.clear();
                        resumed_live  = true;
                    }
                }
                else if(now >= ack_deadline_)
                {
                    MarkFailedLocked(
                        "the backend did not report the applied "
                        "mode before the acknowledgement bound");
                }
                else
                {
                    next_refresh_ = now + cfg_.ack_poll_interval;
                }
            }
        }
        if(resumed_live)
        {
            /* Outside the lock: clear the delivered-state
               memory, then let live submissions through — a
               stale delivered frame from before the loop can
               never eat the fresh return-to-live frame. */
            if(deps_.reset_delivered)
            {
                deps_.reset_delivered(key);
            }
            if(deps_.set_suppressed)
            {
                deps_.set_suppressed(key, false, "");
            }
        }
        if(run_control)
        {
            std::string err;
            DoControl(want, err);
            if(!err.empty())
            {
                std::lock_guard<std::mutex> lock(mutex_);
                status_detail_ = err;
            }
        }
        Changed();
    }

    /*---- Validated clock sampling --------------------------*/
    if(do_clock)
    {
        PlaybackClockSnapshot snap;
        if(deps_.clock_sample(snap))
        {
            std::lock_guard<std::mutex> lock(mutex_);
            clock_.Update(snap);
            last_clock_poll_ = now;
        }
        else
        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_clock_poll_ = now;
        }
    }

    /*---- Topology re-resolution ----------------------------*/
    {
        bool      lost = false;
        DeviceKey rescan_key;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lost = has_wireless_ &&
                   upload_ != UploadState::None;
            if(lost)
            {
                /* F01: snapshot the owned key under the lock —
                   the enumeration compare below runs unlocked
                   and must never read wireless_key_ itself. */
                rescan_key = wireless_key_;
            }
        }
        if(lost)
        {
            bool found = false;
            DeviceSnapshot snap;
            if(deps_.snapshots)
            {
                for(const DeviceSnapshot& s : deps_.snapshots())
                {
                    if(s.key == rescan_key &&
                       s.connection == ConnectionState::Connected)
                    {
                        snap  = s;
                        found = true;
                        break;
                    }
                }
            }
            bool failed = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if(!found)
                {
                    MarkFailedLocked(
                        "the wireless group disappeared");
                    failed = true;
                }
                else
                {
                    wireless_gen_  = snap.topology_generation;
                    wireless_leds_ = snap.LedCount();
                }
            }
            if(failed)
            {
                /* Changed() re-locks mutex_ to fetch the dep —
                   it must never run under the lock. */
                Changed();
            }
        }
    }

    /*---- Post-ack transport control ------------------------*/
    if(do_control)
    {
        std::string err;
        DoControl(want_control, err);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            transition_ = false;
            if(!err.empty())
            {
                status_detail_ = err;
            }
        }
        Changed();
    }
}

/*---------------------------------------------------------*\
|| Reporting                                                ||
\*---------------------------------------------------------*/

/*---------------------------------------------------------*\
||| Power/lifecycle interface (Task 3.7)                     ||
\*---------------------------------------------------------*/

PlaybackController::Result PlaybackController::RequestPowerControl(
    PlaybackControl control)
{
    Result r;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        hold_overridden_ = false;   /* lifecycle re-asserts control */
        if(transition_)
        {
            r.reason = "a playback transition is already in progress";
            return r;
        }
        if(applied_mode_ != PlaybackMode::AnimationPlayback ||
           upload_ != UploadState::Active || ack_pending_)
        {
            /* Nothing to hold/resume at the transport level —
               "not applicable", never a failure. The caller
               (PowerLifecycle) falls back to SetIntendedControl
               so an in-flight upload still lands held. */
            r.reason = "no acknowledged upload to control";
            return r;
        }
        if(control_ == control && requested_control_ == control)
        {
            r.accepted = true;
            r.revision = applied_param_rev_;
            return r;
        }
        /* Same serialized slot as a user control request, but
           the per-scene persisted selection is NOT touched —
           a power hold is lifecycle state, not user choice. */
        transition_        = true;
        ++epoch_;
        requested_control_ = control;
        ++next_rev_;
        requested_rev_     = next_rev_;
    }
    std::string err;
    DoControl(control, err);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        transition_ = false;
        if(!err.empty())
        {
            status_detail_ = err;
            r.reason       = err;
            return r;
        }
        r.accepted = true;
        r.pending  = ack_pending_;
        r.revision = requested_rev_;
    }
    Changed();
    return r;
}

void PlaybackController::SetIntendedControl(PlaybackControl control)
{
    std::lock_guard<std::mutex> lock(mutex_);
    requested_control_ = control;
    hold_overridden_   = false;   /* lifecycle re-asserts control */
}

PlaybackControl PlaybackController::IntendedControl() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return requested_control_;
}

bool PlaybackController::HoldOverridden() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return hold_overridden_;
}

void PlaybackController::SetPowerGate(bool gated)
{
    std::lock_guard<std::mutex> lock(mutex_);
    power_gate_ = gated;
}

bool PlaybackController::PowerGate() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return power_gate_;
}

void PlaybackController::SetOutputHold(bool held)
{
    std::lock_guard<std::mutex> lock(mutex_);
    output_hold_ = held;
}

bool PlaybackController::OutputHold() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return output_hold_;
}

PlaybackController::RevalidateResult
PlaybackController::RevalidateAndRestore()
{
    PlaybackMode    want_mode;
    PlaybackControl want_control;
    PlaybackParams  want_params;
    PlaybackMode    applied;
    UploadState     upload;
    bool            suppressed;
    DeviceKey       key;
    LianLiWireless::PlaybackPreset preset;
    bool            compiled;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(!has_wireless_ || upload_ == UploadState::None)
        {
            return RevalidateResult::NotOwned;
        }
        if(transition_)
        {
            return RevalidateResult::Busy;
        }
        key          = wireless_key_;
        want_mode    = requested_mode_;
        want_control = requested_control_;
        want_params  = params_;
        preset       = preset_;
        compiled     = compiled_;
        applied      = applied_mode_;
        upload       = upload_;
        suppressed   = suppressed_;
    }

    /*---- Phase 1: revalidate identity BEFORE any restore ----*\
    || RefreshStatus re-fetches the backend's controller state  ||
    || (falling through to a full enumeration on structural     ||
    || change), then the owned group's identity is re-resolved  ||
    || against the fresh enumeration. No write may run while    ||
    || either step can still fail (plan section 3.4 lifecycle). ||
    \*---------------------------------------------------------*/
    if(!deps_.refresh_status)
    {
        return RevalidateResult::TransportFailed;
    }
    {
        std::string io_err;
        if(!deps_.refresh_status(io_err))
        {
            std::lock_guard<std::mutex> lock(mutex_);
            status_detail_ =
                "wake/reconnect revalidation failed: " + io_err;
            return RevalidateResult::TransportFailed;
        }
    }
    DeviceSnapshot snap;
    bool           found = false;
    if(deps_.snapshots)
    {
        for(const DeviceSnapshot& s : deps_.snapshots())
        {
            if(s.key == key &&
               s.connection == ConnectionState::Connected)
            {
                snap  = s;
                found = true;
                break;
            }
        }
    }
    if(!found)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            MarkFailedLocked(
                "the wireless group was absent in the post-wake "
                "identity revalidation");
        }
        Changed();
        return RevalidateResult::IdentityLost;
    }

    /*---- Phase 2: is the reported state already the intended --*\
    || A consistent owned group gets NO restore write — the      ||
    || loop it never lost is not restarted (reconnect recovery   ||
    || must not restart hardware state the engine didn't own).   ||
    \*-----------------------------------------------------------*/
    Expect exp;
    if(want_mode == PlaybackMode::AnimationPlayback &&
       want_control == PlaybackControl::Playing)
    {
        if(compiled)
        {
            /* A compiled look (R-11) runs as its own backend mode,
               and the backend reports only the mode name — the
               same expectation the upload's acknowledgement uses.
               Expecting the preset's name here would never match
               and restart a loop that is still playing. */
            exp.mode_name = kCompiledLoopModeName;
        }
        else
        {
            exp = BuildExpect(PlaybackPresetSdkName(preset),
                              preset, want_params);
        }
    }
    else
    {
        exp.mode_name = "Direct";
    }
    const bool applied_matches =
        applied == want_mode &&
        (want_mode == PlaybackMode::AnimationPlayback
             ? (upload == UploadState::Active)
             : !suppressed);
    if(applied_matches && BackendReports(exp, key))
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wireless_gen_  = snap.topology_generation;
        wireless_leds_ = snap.LedCount();
        return RevalidateResult::Consistent;
    }

    /*---- Phase 3: restore the intended selection -------------*/
    std::shared_ptr<const studio::SceneDocument> doc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        doc = deps_.scene ? deps_.scene() : nullptr;
    }
    const Result r = RequestImpl(want_mode, want_control,
                                 want_params, doc,
                                 /*force_restore*/ true);
    if(!r.accepted)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_detail_ = "wake/reconnect restore failed: " +
                         r.reason;
        return RevalidateResult::TransportFailed;
    }
    return RevalidateResult::Restored;
}

/*---------------------------------------------------------*\
||| Reporting                                                ||
\*---------------------------------------------------------*/

PlaybackStatus PlaybackController::Status() const
{
    const TimePoint now = deps_.now();
    std::lock_guard<std::mutex> lock(mutex_);
    PlaybackStatus st;
    st.mode               = applied_mode_;
    st.preset_revision    = applied_preset_rev_;
    st.parameter_revision = applied_param_rev_;
    st.upload             = upload_;
    st.control            = control_;
    if(applied_mode_ == PlaybackMode::AnimationPlayback ||
       upload_ == UploadState::Uploading)
    {
        st.effective_frame_count      = geometry_.frame_count;
        st.effective_frame_interval_s = geometry_.frame_interval_s;
        st.clock_sample_s             = clock_.ClockSeconds(now);
        st.clock_uncertainty_s        = clock_.UncertaintyS(now);
        st.sync                       = clock_.Health(now);
    }
    /* physical stays provenance Unknown — no hardware-side
       measurement channel exists over the SDK protocol. */
    return st;
}

PlaybackMode PlaybackController::RequestedMode() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return requested_mode_;
}

PlaybackParams PlaybackController::CurrentParams() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return params_;
}

uint64_t PlaybackController::RequestedRevision() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return requested_rev_;
}

bool PlaybackController::AckPending() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return ack_pending_ || transition_ || deferred_request_;
}

std::string PlaybackController::Detail() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return status_detail_;
}

PlaybackCapabilities PlaybackController::Caps() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const std::shared_ptr<const studio::SceneDocument> doc =
        deps_.scene ? deps_.scene() : nullptr;
    return ClassifyScenePlayback(doc.get()).caps;
}

ScenePlaybackCaps PlaybackController::SceneCaps() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const std::shared_ptr<const studio::SceneDocument> doc =
        deps_.scene ? deps_.scene() : nullptr;
    return ClassifyScenePlayback(doc.get());
}

bool PlaybackController::OwnsGroup(const DeviceKey& key) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return suppressed_ && has_wireless_ && wireless_key_ == key;
}

bool PlaybackController::PlaybackOwnsWired() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    /* A playing compiled look leaves wired output to the live
       evaluator (same look, loop-locked clock); paused or
       stopped it holds like a preset. */
    return applied_mode_ == PlaybackMode::AnimationPlayback &&
           upload_       == UploadState::Active &&
           (!compiled_ || control_ != PlaybackControl::Playing);
}

bool PlaybackController::CompiledActive() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return compiled_ &&
           applied_mode_ == PlaybackMode::AnimationPlayback &&
           upload_       == UploadState::Active;
}

std::optional<double> PlaybackController::CompiledSceneTime(
    TimePoint now) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if(!compiled_ ||
       applied_mode_ != PlaybackMode::AnimationPlayback ||
       upload_       != UploadState::Active ||
       control_      != PlaybackControl::Playing ||
       geometry_.cycle_s <= 0.0 || compiled_look_cycle_s_ <= 0.0)
    {
        return std::nullopt;
    }
    /* The loop position comes from the firmware's own cycle
       (quantized interval); the look time it shows is that
       position times the look's cycle the frames span. */
    double phase = 0.0;
    const auto p = clock_.Phase(now, geometry_.cycle_s);
    if(p)
    {
        phase = *p;
    }
    else
    {
        phase = std::chrono::duration<double>(
            now - active_since_).count() / geometry_.cycle_s;
        phase -= std::floor(phase);
    }
    return phase * compiled_look_cycle_s_;
}

size_t PlaybackController::PersistedScenes() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return per_scene_.size();
}

} /* namespace openrgb2 */

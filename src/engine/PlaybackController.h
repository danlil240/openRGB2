/*---------------------------------------------------------*\
|| PlaybackController.h                                      ||
||                                                           ||
||   The playback-mode state machine (plan sections 3.4     ||
||   and 4 — Task 3.6): owns the LiveEffects <->            ||
||   AnimationPlayback contract for the engine.             ||
||                                                           ||
||   Responsibilities:                                      ||
||   - persist the selected PlaybackMode + parameters per   ||
||     scene (scene documents carry no playback field —     ||
||     src/core is frozen — so the engine keeps a per-scene │
||     store keyed by scene identity; it survives UI        ||
||     restarts because the engine owns output state)       ||
||   - validate requests against preset capabilities: only  ||
||     Spectrum Cycle / Rainbow Wave / Breathing may use    ||
||     AnimationPlayback; everything else is rejected with  ||
||     the classifier's short reason                        ||
||   - run the serialized transition protocol: suppress the ||
||     wireless group's lane FIRST (new live submissions    ||
||     rejected with reason), drop queued work, wait for    ||
||     in-flight sends to drain, then UPDATEMODE-select the │
||     uploaded preset through the SDK                      ||
||   - revision acknowledgement: mode/parameter changes are │
||     fire-and-forget on the SDK wire, so the applied      ||
||     revision only lands when RefreshStatus() reports the │
||     expected mode — the status stays pending until then  │
||   - produce the matching wired-effect timeline: while    ||
||     the uploaded loop owns the group, other devices      ||
||     receive sampled frames from the same preset on the   ||
||     same timeline (validated wireless clock when a       ||
||     diagnostics channel feeds one; a local-timeline      ||
||     fallback otherwise — sync is reported honestly)      ||
||   - lifecycle: pause = sampled-frame hold, stop = black,  ||
||     return-to-live ends with the lane resumed and its    ||
||     delivered-state reset so the next freshly evaluated  ||
||     complete-group frame always delivers                  ||
||                                                           ||
||   The controller is transport-agnostic: every backend/   ||
||   pipeline/persistence operation is an injected          ||
||   std::function — production wires OpenRgbClient +       ||
||   DeliveryPipeline, tests wire fakes. No Qt.             ||
||                                                           ||
||   SPDX-License-Identifier: GPL-2.0-or-later               ||
\*---------------------------------------------------------*/

#pragma once

#include "EngineTypes.h"
#include "PlaybackClockSync.h"
#include "PlaybackPresets.h"

#include "scene/SceneTypes.h"

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace openrgb2
{

/*---------------------------------------------------------*\
|| PlaybackModePatch — engine-side parameter patch for a    ||
|| backend mode select (mirrors the SDK ModePatch fields;  ||
|| unset fields keep the enumerated values). Colors are    ||
|| packed 0x00BBGGRR.                                      ||
\*---------------------------------------------------------*/
struct PlaybackModePatch
{
    bool                  has_speed     = false;   uint32_t speed     = 0;
    bool                  has_direction = false;   uint32_t direction = 0;
    bool                  has_colors    = false;
    std::vector<uint32_t> colors;
};

/*---------------------------------------------------------*\
|| BackendModeReport — the last server-reported active     ||
|| mode for a controller (the applied-mode acknowledgement ||
|| surface).                                               ||
\*---------------------------------------------------------*/
struct BackendModeReport
{
    bool                  valid     = false;
    std::string           name;
    uint32_t              speed     = 0;
    uint32_t              direction = 0;
    std::vector<uint32_t> colors;      /* 0x00BBGGRR */
};

class PlaybackController
{
public:
    /*-----------------------------------------------------*\
    || All backend/pipeline/scene operations are injected   ||
    || functions. A dep left empty means "not available":   ||
    || playback requests fail honestly rather than guess.   ||
    || Deps may block (socket I/O) — the controller never   ||
    || holds its mutex across a blocking dep call.          ||
    \*-----------------------------------------------------*/
    struct Deps
    {
        /* The applied scene document (capability source). */
        std::function<std::shared_ptr<const studio::SceneDocument>()>
            scene;

        /* Current controller snapshots (all + the wired
           playback targets — production filters bound,
           connected, non-wireless controllers). */
        std::function<std::vector<DeviceSnapshot>()> snapshots;
        std::function<std::vector<DeviceSnapshot>()> wired_targets;

        /* Backend operations. select_mode sends UPDATEMODE
           (mode_name resolved by name backend-side).           */
        std::function<bool(const DeviceKey&,
                           const std::string& mode_name,
                           const PlaybackModePatch&,
                           std::string& err)>            select_mode;
        std::function<bool(const DeviceKey&,
                           BackendModeReport&)>          active_mode;
        std::function<bool(std::string& err)>            refresh_status;
        std::function<bool(const DeviceKey&,
                           std::string& err)>            set_custom_mode;

        /* direct_submit writes a complete-controller frame
           straight to the transport (bypasses the lane —
           used by pause-hold and stop-black while the lane
           is suppressed; the controller itself is the one
           allowed producer). wired_submit goes through the
           normal lane path for other controllers. */
        std::function<SubmitResult(const RgbFrame&)>    direct_submit;
        std::function<SubmitResult(const RgbFrame&)>    wired_submit;

        /* DeliveryPipeline ownership primitives. */
        std::function<void(const DeviceKey&, bool,
                           const std::string&)>          set_suppressed;
        std::function<size_t(const DeviceKey&)>          drop_pending;
        std::function<void(const DeviceKey&)>            reset_delivered;
        std::function<bool(const DeviceKey&,
                           Clock::duration)>             wait_idle;

        /* R-11 compiled looks. compile_loop renders one
           seamless cycle of the scene's look for the wireless
           group (its LED order, `cycle_s` long; 0 = still)
           through the same evaluator + mapper live output
           uses, and builds the loop (shrinking to the 12 KiB
           upload limit). upload_loop sends it (SDK packet
           4001). Either absent => compiled looks are refused
           honestly. compile_loop may be slow (tens of ms):
           never called under the mutex. */
        std::function<bool(const studio::SceneDocument&,
                           const DeviceSnapshot& wireless,
                           double cycle_s,
                           LianLiWireless::PlaybackLoop& out,
                           std::string& err)>            compile_loop;
        std::function<bool(const DeviceKey&,
                           const LianLiWireless::PlaybackLoop&,
                           std::string& err)>            upload_loop;

        /* Optional validated wireless-clock source. Absent =>
           sync honestly Unknown/Stale; wired devices still run
           on the local-timeline fallback. */
        std::function<bool(PlaybackClockSnapshot&)>     clock_sample;

        /* Status may have changed — production emits the IPC
           "playback" event. Called WITHOUT the mutex held. */
        std::function<void()>                           changed;

        /* Task 3.8 durable persistence: PersistLocked() marks
           the per-scene store dirty; FlushPersisted() (run at
           the end of every mutating entry point, never under
           the mutex) snapshots it in LRU order and hands it
           here — production writes the profile store, tests a
           fake. Empty -> in-memory only; a false return is
           reported in Detail(), never silently dropped. */
        std::function<bool(const std::vector<PersistedSceneMode>&,
                           std::string& err)>             save_modes;

        /* Clock injection (tests). */
        std::function<TimePoint()>                      now;
    };

    struct Config
    {
        /* Bound for draining in-flight live sends before a
           mode select — must exceed the transport's own send
           timeout (4 s default). */
        Clock::duration drain_timeout       =
            std::chrono::milliseconds(5500);
        /* RefreshStatus cadence while an acknowledgement is
           outstanding, and the overall ack bound. */
        Clock::duration ack_poll_interval   =
            std::chrono::milliseconds(500);
        Clock::duration ack_timeout         =
            std::chrono::seconds(8);
        /* Validated-clock sampling cadence while Active. */
        Clock::duration clock_poll_interval =
            std::chrono::seconds(3);
        /* Baked wired-frame production cadence. */
        Clock::duration wired_frame_interval =
            std::chrono::milliseconds(33);

        PlaybackClockSync::Config clock;
    };

    struct Result
    {
        bool        accepted = false;
        std::string reason;             /* set on rejection      */
        bool        pending  = false;   /* backend ack pending   */
        uint64_t    revision = 0;       /* request revision      */
    };

    explicit PlaybackController(Deps deps, Config cfg = Config{});

    /* EngineService installs the scene provider after both
       objects exist. */
    void SetSceneProvider(
        std::function<std::shared_ptr<const studio::SceneDocument>()>
            fn);

    /* The one request entry point (IPC SET_PLAYBACK_MODE):
       mode + transport control + parameters in a single
       serialized transition. Rejected requests carry a short
       human reason and change nothing. While the power gate
       is set the request is validated, recorded, and parked —
       NEVER written across the suspend/wake boundary (Task
       5.4): Poll() re-runs it through the same validated path
       the first ungated tick. */
    Result Request(PlaybackMode mode, PlaybackControl control,
                   const PlaybackParams& params);

    /* Scene-apply hook (Task 3.6 persistence): re-evaluates
       capabilities against the NEW document and re-applies
       the scene's persisted selection (or Live when it never
       had one / no longer qualifies). Returns the same
       Result Request() produces — a rejected re-apply (the
       persisted preset lost its capability, the backend
       doesn't offer the mode, ...) is surfaced, never
       silently dropped. The result is also retained for
       LastApplyResult() so consumers that only observe the
       controller can still read it. */
    Result OnSceneApplied(
        std::shared_ptr<const studio::SceneDocument> doc);

    /* The Result of the most recent OnSceneApplied call
       (accepted=false + reason when the persisted selection
       was rejected). Empty reason before the first apply. */
    Result LastApplyResult() const;

    /* Scene-clock hook (worker frame callback): while an
       acknowledged uploaded loop is Playing, produce the
       matching baked frame for each wired target at the
       configured cadence. Cheap early-out otherwise. */
    void   Tick(TimePoint now);

    /* Maintenance hook (engine owner loop, ~500 ms):
       acknowledgement polling, clock sampling, topology
       re-resolution, suppression re-assert. While the power gate
       is set (system suspending — Task 3.7) Poll is fully
       parked: no acknowledgement refresh, no clock sampling, no
       transport control, so the controller can never emit a
       hardware write across a suspend boundary. The first
       ungated tick first replays any request parked while the
       gate held (Task 5.4). */
    void   Poll(TimePoint now);

    /*---- Task 3.7 — power/lifecycle interface ---------------*\
    || These entry points serve the engine's power lifecycle   ||
    || (display-off freeze, suspend/wake restore, reconnect    ||
    || recovery). They are lifecycle state, not user input:    ||
    || RequestPowerControl never rewrites the per-scene        ||
    || persisted selection.                                    ||
    |\*--------------------------------------------------------*/

    /* The power-driven transport hold: freezes an acknowledged
       Playing upload to the sampled-frame hold (ONE
       maintenance/freeze transition — the loop is paused by an
       explicit write, never by stopping required traffic), or
       resumes Playing on wake. Returns accepted=false with a
       reason when no acknowledged upload exists or a
       transition is in flight — the caller treats that as
       "nothing to freeze", never as a failure. */
    Result RequestPowerControl(PlaybackControl control);

    /* The intended transport control WITHOUT a hardware write:
       display-off during an in-flight upload parks the intent
       so the post-ack do_control convergence lands the hold;
       wake paths set Playing so revalidation compares the
       intended state, not the frozen one. Lifecycle-owned —
       calling it clears HoldOverridden (the power side
       re-asserting control). */
    void   SetIntendedControl(PlaybackControl control);
    PlaybackControl IntendedControl() const;

    /* True when a USER request (Request/OnSceneApplied, never
       the lifecycle's own control writes) asserted a
       transport-control intent after the last power-imposed
       hold — the wake un-hold must never revert a user
       intent. Cleared by SetIntendedControl and
       RequestPowerControl. */
    bool   HoldOverridden() const;

    /* Parks Poll() (see Poll doc) and parks user Request()s —
       validated + recorded + deferred-replayed on release,
       never written across the boundary (Task 5.4). Set while
       the system is suspending; cleared by the lifecycle after
       the post-wake revalidation + restore completes. */
    void   SetPowerGate(bool gated);
    bool   PowerGate() const;

    /* Task 11 calibration hold — a physical calibration
       session owns the WHOLE wireless group for its
       duration: same park semantics as the power gate
       (Requests validate+record+defer, Poll stays dark),
       but an independent flag because the lifecycle's
       ApplyGateAndCapture rewrites power_gate_ on every
       event — a shared flag would let a display-off/on
       edge silently lift the calibration hold. Released
       by CalibrationSession's end path BEFORE the
       RevalidateAndRestore that replays parked intent. */
    void   SetOutputHold(bool held);
    bool   OutputHold() const;

    /*---- R-1 — the user's runtime output override -----------*\
    || OutputControl's hold/blackout routed to an uploaded      ||
    || loop. Uploaded loops are never scaled by the master       ||
    || (PlaybackParams has no brightness), so:                   ||
    ||   blackout -> control Stopped (stop-black)                ||
    ||   hold     -> control Paused                              ||
    ||   release  -> the control the user had when the override ||
    ||               engaged — unless the user changed it while  ||
    ||               engaged (their later choice is kept).       ||
    || Live mode routes nothing (the worker hold and the mapper  ||
    || scale own live output) and returns accepted. The request  ||
    || goes through Request(), so the power gate / calibration   ||
    || parking applies; it never touches the per-scene store     ||
    || (control is not persisted). A request refused because a   ||
    || transition is in flight is retried by the next Poll().    ||
    \*---------------------------------------------------------*/
    Result SetUserOverride(bool hold, bool blackout);
    bool   UserOverrideActive() const;
    /* Test hook: holds the transition-serialization flag as a
       concurrent request would. */
    void   SetTransitionBusyForTesting(bool busy);

    /* Suspend/reconnect recovery (plan section 3.4: recovery
       revalidates identity before restoring playback):
       Phase 1 — RefreshStatus + re-resolve the owned group's
         identity in the current enumeration. NOTHING is written
         while either can still fail.
       Phase 2 — compare the backend-reported mode against the
         intended selection. A still-consistent owned group gets
         NO restore write — a loop it never lost is not
         restarted, and reconnect recovery never restarts
         hardware state the engine didn't own/lose.
       Phase 3 — divergence re-runs the intended selection's
         transition (the force path skips the idempotent no-op,
         which would otherwise trust stale bookkeeping). */
    enum class RevalidateResult
    {
        NotOwned,        /* no group owned — nothing to do       */
        Busy,            /* a serialized transition is in flight */
        TransportFailed, /* refresh/identity could not run —
                            nothing was written; retry later     */
        IdentityLost,    /* owned group absent after revalidation
                            (marked Failed)                       */
        Consistent,      /* backend still reports the intended
                            state — no restore write issued      */
        Restored,        /* divergence: the restore transition
                            was issued                          */
    };
    RevalidateResult RevalidateAndRestore();

    /*---- Reporting ----------------------------------------*\
    || Status(): the APPLIED PlaybackStatus — selected mode  ||
    || only moves on acknowledgement. RequestedMode/         ||
    || RequestedRevision/AckPending expose the pending side. ||
    \*------------------------------------------------------*/
    PlaybackStatus       Status() const;
    PlaybackMode         RequestedMode() const;
    /* The recorded parameter selection — the value
       SET_PLAYBACK_MODE omitted params fields preserve
       (the wire reports parameter revisions, not values, so
       this record is the only authoritative source). */
    PlaybackParams       CurrentParams() const;
    uint64_t             RequestedRevision() const;
    bool                 AckPending() const;
    PlaybackCapabilities Caps() const;

    /* The last transition/ack/control failure detail (empty
       when none) — surfaced in PLAYBACK for honest error
       reporting. */
    std::string          Detail() const;

    /* Capability classification of the current scene,
       including the human reason animation is unavailable. */
    ScenePlaybackCaps    SceneCaps() const;

    /* True while this controller's lane is suppressed — the
       wireless group belongs to the uploaded loop (or a
       serialized transition). main.cpp's SetCustomMode
       maintenance must skip owned groups. */
    bool                 OwnsGroup(const DeviceKey& key) const;

    /* True while baked playback frames are the intended
       wired producers (animation mode owns the output) —
       the live frame callback then skips wired submissions
       and lets Tick() produce them. */
    bool                 PlaybackOwnsWired() const;

    /*---- Task 3.8 — durable per-scene store ----------------*\
    || RestoreSceneModes: replay the profile's persisted       ||
    || selections at startup (LRU order, bounded to            ||
    || kMaxScenes — the tail/most-recent entries survive).     ||
    || Returns the entries held. Does NOT apply a selection:   ||
    || OnSceneApplied does that when its scene loads.          ||
    \*---------------------------------------------------------*/
    size_t RestoreSceneModes(const std::vector<PersistedSceneMode>& modes);

    /*---------------------------------------------------------*\
    || R-11 compiled looks: while a compiled loop plays on the ||
    || fans, wired devices keep the LIVE evaluator (it is the   ||
    || same look) and the scene worker asks here for the scene ||
    || time — the fans' loop position (validated clock when    ||
    || Healthy, else the local timeline since activation)      ||
    || times the cycle. nullopt = use the worker's own clock.  ||
    \*---------------------------------------------------------*/
    std::optional<double> CompiledSceneTime(TimePoint now) const;
    bool                  CompiledActive() const;

    /* Test introspection. */
    size_t                   PersistedScenes() const;

private:
    /* What a mode request must get the backend to report. */
    struct Expect
    {
        std::string           mode_name;
        uint32_t              speed      = 0;
        bool                  check_direction = false;
        uint32_t              direction  = 0;
        bool                  check_color = false;
        uint32_t              color      = 0;
    };

    /* Per-scene persisted selection (core SceneDocument has
       no playback field — the engine keeps it). Bounded to
       the most-recent kMaxScenes scenes — an unbounded map
       would let scene churn grow engine memory forever. */
    static constexpr size_t kMaxScenes = 32;
    struct PerScene
    {
        PlaybackMode   mode = PlaybackMode::LiveEffects;
        PlaybackParams params;
    };

    Result RequestImpl(PlaybackMode mode, PlaybackControl control,
                       const PlaybackParams& params,
                       const std::shared_ptr<const studio::SceneDocument>& doc,
                       bool force_restore = false);
    bool   FindWireless(DeviceSnapshot& out) const;
    bool   BackendReports(const Expect& exp, const DeviceKey& key);
    void   MarkFailedLocked(const std::string& detail);
    void   PersistLocked();
    /* Snapshots the dirty per-scene store and hands it to
       deps_.save_modes WITHOUT the mutex held (file I/O must
       never run under mutex_). No-op when nothing changed or
       no sink is wired; a failed save lands in status_detail_. */
    void   FlushPersisted();
    void   DoControl(PlaybackControl control, std::string& err);
    void   Changed();

    static std::string SceneKey(const studio::SceneDocument& doc);
    void   TouchSceneLocked(const std::string& key);
    static uint32_t    PackColor(RgbColor c);   /* 0x00BBGGRR */
    PlaybackModePatch  BuildPatch(
        LianLiWireless::PlaybackPreset preset,
        const PlaybackParams& params) const;
    Expect             BuildExpect(
        const char* mode_name,
        LianLiWireless::PlaybackPreset preset,
        const PlaybackParams& params) const;

    Deps               deps_;
    Config             cfg_;
    PlaybackFrameSampler sampler_;

    mutable std::mutex mutex_;

    /* Applied state (only moves on backend acknowledgement). */
    PlaybackMode       applied_mode_    = PlaybackMode::LiveEffects;
    PlaybackControl    control_         = PlaybackControl::Playing;
    UploadState        upload_          = UploadState::None;
    std::string        status_detail_;

    /* Requested/pending state. */
    PlaybackMode       requested_mode_   = PlaybackMode::LiveEffects;
    PlaybackControl    requested_control_= PlaybackControl::Playing;
    bool               transition_       = false;  /* serialized  */
    bool               power_gate_       = false;  /* suspending  */
    bool               output_hold_      = false;  /* calibrating */
    /* Task 5.4 gate-window bookkeeping: a request validated
       while power_gate_ held is parked here (never written);
       Poll() replays it the first ungated tick. */
    bool               deferred_request_ = false;
    /* A USER request asserted requested_control_ since the
       last lifecycle-imposed hold — the wake un-hold must not
       revert it (Task 5.4). */
    bool               hold_overridden_  = false;
    uint64_t           epoch_            = 0;      /* request gen */
    /* R-1 user override (SetUserOverride): the requested flags,
       the control to restore on release, the control the
       override last asked for, and a busy-retry latch. */
    bool               ovr_hold_         = false;
    bool               ovr_blackout_     = false;
    bool               ovr_engaged_      = false;
    PlaybackControl    ovr_prior_        = PlaybackControl::Playing;
    PlaybackControl    ovr_applied_      = PlaybackControl::Playing;
    bool               ovr_applied_valid_= false;
    bool               ovr_retry_        = false;
    /* The scene's persisted Animation selection could not be
       restored because no wireless group was connected yet
       (engine start: the fans are detected after the scene is
       applied). Poll() re-runs the restore once the group
       appears; an explicit Request() or a new scene apply
       cancels it. */
    bool               restore_pending_  = false;
    TimePoint          next_restore_check_{};

    /* The owned wireless group + its upload geometry. */
    bool               has_wireless_    = false;
    bool               suppressed_      = false;  /* lane owned */
    DeviceKey          wireless_key_;
    uint64_t           wireless_gen_    = 0;
    uint32_t           wireless_leds_   = 0;
    LianLiWireless::PlaybackPreset preset_ =
        LianLiWireless::PlaybackPreset::SpectrumCycle;
    /* R-11: the owned upload is a compiled look, identified by
       a hash of the document parts that shape the loop; the
       loop itself stays for resume (re-upload) and the pause
       hold frame. */
    bool               compiled_        = false;
    uint64_t           compiled_hash_   = 0;
    /* The look's own cycle T the frames were rendered over
       (geometry_.cycle_s is the firmware's quantized cycle). */
    double             compiled_look_cycle_s_ = 0.0;
    std::shared_ptr<const LianLiWireless::PlaybackLoop> compiled_loop_;
    PlaybackParams     params_;
    PlaybackLoopGeometry geometry_;

    /* Revision acknowledgement. */
    uint64_t           next_rev_          = 0;
    uint64_t           applied_preset_rev_= 0;
    uint64_t           applied_param_rev_ = 0;
    uint64_t           pending_preset_rev_= 0;
    uint64_t           pending_param_rev_ = 0;
    uint64_t           requested_rev_     = 0;
    bool               ack_pending_       = false;
    Expect             expect_;
    TimePoint          ack_deadline_{};
    TimePoint          next_refresh_{};

    /* Validated wireless clock + wired timeline. */
    PlaybackClockSync  clock_;
    TimePoint          last_clock_poll_{};
    TimePoint          active_since_{};
    TimePoint          last_wired_send_{};
    uint64_t           wired_seq_       = 0;

    /* Per-scene persistence (bounded LRU — scene churn can't
       grow the engine's memory without limit). modes_dirty_
       marks a change FlushPersisted must hand to the profile
       store (Task 3.8 durability). */
    std::map<std::string, PerScene> per_scene_;
    std::deque<std::string>      scene_lru_; /* front=oldest */
    std::string        scene_key_;
    bool               modes_dirty_    = false;

    /* The last OnSceneApplied Result — the scene-apply path
       shares RequestImpl's rejection surface, so its outcome
       is retained here for LastApplyResult(). */
    Result             last_apply_result_;
};

} /* namespace openrgb2 */

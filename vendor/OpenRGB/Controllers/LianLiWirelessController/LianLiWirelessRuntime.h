/*---------------------------------------------------------*\
| LianLiWirelessRuntime.h                                   |
|                                                           |
|   Transport-independent wireless runtime core. Owns the   |
|   desired/observed/confirmed state model, discovery       |
|   merging, send-until-ack convergence, keep-alive         |
|   scheduling, channel/slot refresh and foreign-master     |
|   debounce — all driven by injected clock + link so the   |
|   logic is testable without USB hardware.                 |
|                                                           |
|   This file is part of the OpenRGB project                |
|   SPDX-License-Identifier: GPL-2.0-or-later               |
\*---------------------------------------------------------*/

#pragma once

#include "LianLiWirelessProtocol.h"
#include <array>
#include <memory>
#include <string>

namespace LianLiWireless
{
    struct IWirelessClock
    {
        virtual uint64_t NowMs() = 0;

        /*---------------------------------------------------------*\
        | Optional local wall-clock time carried by keep-alive      |
        | packets. Default false -> runtime sends a fixed           |
        | timestamp (used by tests).                                |
        \*---------------------------------------------------------*/
        virtual bool WallClock(uint16_t& /*year*/, uint8_t& /*month*/,
                               uint8_t& /*day*/, uint8_t& /*hour*/,
                               uint8_t& /*minute*/, uint8_t& /*second*/)
        {
            return false;
        }

        virtual ~IWirelessClock() = default;
    };

    /*---------------------------------------------------------*\
    | One transport operation slice. Tests fake this; the real  |
    | implementation wraps libusb on the TX/RX pair.            |
    | Read* return false on transport failure — distinct from   |
    | "response arrived but target absent", which is success    |
    | with an empty/unmatching record list.                     |
    \*---------------------------------------------------------*/
    struct IWirelessLink
    {
        virtual bool ReadMasterMac(Mac& out)                                   = 0;
        virtual bool PollDiscovery(std::vector<uint8_t>& out)                  = 0;
        virtual bool SendChunks(const std::array<UsbChunk, USB_CHUNKS_PER_PACKET>& chunks) = 0;
        virtual bool ReadRgbClock(const Mac&, uint8_t, uint32_t&) { return false; }
        /* Changes whenever a shared link drops/reopens its USB handles.
           Access is serialized by the service worker with all link I/O. */
        virtual uint64_t ConnectionGeneration() const { return 0; }
        virtual ~IWirelessLink() = default;
    };

    enum class WirelessState
    {
        Boot,           /* reading local master MAC            */
        Searching,      /* waiting for target sighting         */
        Uploading,      /* sending/resending desired upload    */
        Holding,        /* confirmed; watching for drift       */
        Lost,           /* sustained absence past deadline     */
        ForeignMaster,  /* target re-bound to another master   */
        Failed,         /* transport backoff or terminal upload failure */
        Cancelled,
    };

    struct RgbClockSnapshot
    {
        bool valid = false;
        uint32_t ticks = 0;
        uint64_t sampled_at_ms = 0;
        uint64_t age_ms = 0;
    };

    struct WirelessRuntimeConfig
    {
        uint64_t poll_ms          = 300;
        uint64_t max_discovery_defer_ms = 1000; /* continuous frames cannot hide stale routes */
        /* P-12: floor on the gap between two discovery polls that a live
           frame (SetDesired) can schedule. Without it a group unseen past
           max_discovery_defer_ms made every frame a poll. 0 = poll_ms. */
        uint64_t min_poll_gap_ms  = 0;
        /* P-12: the service's shared link answers a discovery poll from
           the last successful reply when it is younger than this and on
           the same USB connection generation (one read serves every
           group due in the same step). 0 disables sharing. */
        uint64_t share_window_ms  = 50;
        uint64_t stream_ms        = 25;     /* minimum gap between RGB uploads */
        uint64_t resend_ms        = 1500;
        uint64_t keepalive_ms     = 750;
        uint64_t lost_ms          = 8000;
        uint64_t hold_drift_ms    = 400;    /* poll cadence while holding   */
        uint32_t master_debounce  = 3;      /* consecutive foreign sightings */
        uint32_t layout_debounce  = 3;      /* consecutive incompatible layouts */
        uint32_t drift_debounce   = 3;      /* consecutive mismatches -> resend */
        uint32_t max_send_failures = 5;     /* transport failures -> Failed  */
        uint32_t max_resends      = 8;      /* per-upload resend budget      */
        /* Pause before a new budget when the budget ran out on an
           upload the fans never fully received (see SendDesired). */
        uint64_t loss_backoff_ms  = 3000;
        uint64_t reconnect_ms     = 3000;   /* delay between transport retry batches */
        uint64_t rearm_ms         = 30000;  /* first timed re-arm of a terminal wedge */
        uint64_t rearm_max_ms     = 240000; /* timed re-arm backoff ceiling          */
        uint64_t rearm_stable_ms  = 30000;  /* Holding this long resets the backoff  */
    };

    /*---------------------------------------------------------*\
    | Why a runtime is in a terminal wedge. Only the            |
    | observation-only causes (GroupMaster, Layout) re-arm on a |
    | timer: a re-armed runtime never writes until discovery    |
    | shows the group bound to our master with the expected     |
    | layout again. UploadBudget (another owner keeps           |
    | overriding the effect) and TransmitterIdentity are        |
    | report-only and re-arm only on new intent.                |
    \*---------------------------------------------------------*/
    enum class WedgeCause
    {
        None,
        GroupMaster,            /* group reports a different master       */
        Layout,                 /* fan count / motherboard RGB sync       */
        UploadBudget,           /* upload never confirmed: the group shows
                                   an effect we did not send (other owner) */
        TransmitterIdentity,    /* local transmitter MAC changed          */
    };

    class WirelessRuntime
    {
    public:
        WirelessRuntime(IWirelessLink& link, IWirelessClock& clock,
                        WirelessRuntimeConfig cfg = {});

        /* A changed fan count on an existing target re-arms a Layout
           wedge (e.g. a layout failure caused by a wrong count frozen
           at detection). It never re-arms other wedge causes. */
        void SetTarget(const Mac& mac, uint8_t expected_fans);
        uint8_t ExpectedFans() const { return expected_fans; }
        /* newest-frame-wins: replaces any pending desired upload */
        void SetDesired(std::shared_ptr<const RgbUpload> upload);
        void ClearDesired();
        void Cancel();

        /*---------------------------------------------------------*\
        | Drive one iteration: keep-alive if due, one discovery     |
        | poll+merge, then send/resend scheduling. Cheap to call    |
        | in a loop with a real clock; deterministic in tests.      |
        \*---------------------------------------------------------*/
        void Tick();

        WirelessState   State()        const { return state; }
        const Sighting* Latest()       const { return have_sighting ? &latest : nullptr; }
        bool            Confirmed()    const;
        size_t          ResendCount()  const { return resends; }
        size_t          SendFailures() const { return send_failures + keepalive_failures; }
        const char*     LastError()    const { return last_error.c_str(); }
        RgbClockSnapshot ClockSnapshot() const;
        uint64_t NextDeadlineMs() const;
        const RgbUpload* DesiredUpload() const { return desired.get(); }

        /* true when a desired upload is set but not yet confirmed on the
           device — used by the service to count replaced-pending frames */
        bool HasUnconfirmedDesired() const { return desired && !Confirmed(); }

        WedgeCause Wedge() const { return IsTerminalWedge() ? wedge_cause : WedgeCause::None; }

        /*---------------------------------------------------------*\
        | True once after new intent re-armed a transmitter-        |
        | identity wedge and Boot adopted the transmitter now       |
        | present (out = its MAC). The service forwards it so the   |
        | detector's rescan filter follows the operator's choice.   |
        \*---------------------------------------------------------*/
        bool TakeAdoptedMaster(Mac& out);

    private:
        bool PollAndMerge(uint64_t now);
        bool SendDesired(uint64_t now);
        bool SendKeepAlive(uint64_t now, bool initial);
        void Enter(WirelessState s, const char* err = "");
        void TransportFailed(const char* err);
        void RevalidateTransport(const char* err);
        void RetryTransport();
        /* N01: new intent re-arms a terminal wedge (Failed budget /
           layout exhaustion, ForeignMaster). See implementation.
           from_intent=false is the timed re-arm (observation-only
           causes only). */
        void RearmTerminal(bool from_intent = true);
        bool IsTerminalWedge() const;
        static bool TimedRearmAllowed(WedgeCause c)
        {
            return c == WedgeCause::GroupMaster || c == WedgeCause::Layout;
        }

        IWirelessLink&       link;
        IWirelessClock&      clock;
        WirelessRuntimeConfig cfg;

        WirelessState        state = WirelessState::Boot;
        Mac                  target_mac{};
        uint8_t              expected_fans = 0;
        Mac                  master{};
        bool                 master_known = false;
        uint32_t             master_read_tries = 0;

        Sighting             latest{};
        bool                 have_sighting = false;
        uint64_t             last_seen_ms = 0;

        std::shared_ptr<const RgbUpload> desired;
        uint64_t             next_stream_ms = 0;
        uint64_t             next_resend_ms = 0;
        uint32_t             resends = 0;
        uint32_t             send_failures = 0;
        uint32_t             keepalive_failures = 0;
        uint32_t             poll_failures = 0;
        uint32_t             master_mismatch = 0;
        uint32_t             layout_mismatch = 0;
        uint32_t             drift_mismatch = 0;

        uint64_t             next_keepalive_ms = 0;
        bool                 keepalive_initial = true;
        bool                 keepalive_ok = true;
        bool                 keepalive_completed = false;
        uint64_t             last_keepalive_ms = 0;
        uint64_t             next_poll_ms = 0;
        uint64_t             last_poll_ms = 0;  /* last PollDiscovery call */

        std::string          last_error;
        bool                 cancelled = false;
        bool                 retry_transport = false;
        uint64_t             next_reconnect_ms = 0;
        uint64_t             connection_generation = 0;
        uint64_t             next_rgb_clock_ms = 0;
        RgbClockSnapshot     rgb_clock;

        /* "target never sighted" grace: measured from the first poll
           after entering Boot/Searching, not from clock epoch. */
        uint64_t             search_started_ms = 0;
        bool                 search_armed = false;

        /* Timed re-arm of observation-only wedges (uploaded playback
           sends no new intent). Backoff doubles per re-arm up to
           rearm_max_ms and resets only after the group has been
           Holding for rearm_stable_ms. */
        bool                 rearm_scheduled = false;
        uint64_t             next_rearm_ms = 0;
        uint64_t             rearm_delay_ms = 0;
        uint64_t             holding_since_ms = 0;
        WedgeCause           wedge_cause = WedgeCause::None;
        /* New intent re-armed a TransmitterIdentity wedge: the next
           Boot adopts the transmitter present then. */
        bool                 adopt_on_boot = false;
        bool                 adopted_pending = false;

        /* Effect ids this runtime sent most recently. A sighting that
           shows one of them, or no effect at all, means our upload was
           lost on the way, not that another owner replaced it. */
        std::array<std::array<uint8_t, 4>, 16> sent_ids{};
        size_t               sent_ids_next = 0;
        void RememberSent(const std::array<uint8_t, 4>& id);
        bool SightingIsOurs() const;
    };
}

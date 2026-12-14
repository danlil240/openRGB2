// SPDX-License-Identifier: GPL-2.0-or-later
//
// WORKSPACE_COMMAND tests (studio-import Task 3, plan section
// 3.3): the real EngineService + WorkspaceService over real
// IpcServer sessions on in-process channels.
//
// Covers the brief's acceptance list:
//   - capability negotiation ("studio_workspace_v1" in
//     WELCOME) + missing-capability fallback (no workspace
//     service -> no capability, WORKSPACE_COMMAND -> unavailable;
//     old verbs keep working on a new server)
//   - staged-candidate commit with base/resource revision
//     checks; stale -> "revision_conflict"; two-client and
//     out-of-order writers never overwrite newer work
//   - session-bound bounded transfers: ordered chunks, hash +
//     length verification, per-session and aggregate caps,
//     idle expiry, no client-chosen paths
//   - one bounded job worker: queued jobs + staging cancelled
//     on disconnect; a commit past the durable marker is
//     reconciled by revision/content hash after reconnect —
//     never rolled back, never blindly resubmitted
//   - bounded staging under load never stalls basic controls:
//     PING answers alongside a slow workspace job
//   - diagnostics channel stays read-only (WORKSPACE_COMMAND
//     -> read_only)
//   - managed-workspace gate: SET_SCENE and layout mutations
//     are refused with "workspace_required" once a workspace
//     is active; GET_SCENE, identify, telemetry stay
//   - preview verbs (Task 7 wired them for real) answer with
//     honest pre-session errors — the full bounded-preview
//     surface lives in preview_session_test

#include "IpcProtocol.h"
#include "IpcServer.h"
#include "EngineService.h"
#include "WorkspaceTransfer.h"

#include "Engine.h"
#include "WorkspaceService.h"

#include "config/StudioConfig.h"
#include "presets/PresetRegistry.h"
#include "presets/EffectRegistry.h"

#include "fake_ipc_channel.h"
#include "ipc_poll_pace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace openrgb2;
using namespace openrgb2::ipc;
using namespace ipc_test;
using nlohmann::json;

static int checks   = 0;
static int failures = 0;
#define CHECK(x) do { ++checks; if(!(x)) { ++failures; \
    std::printf("FAIL line %d: %s\n", __LINE__, #x); } } while(0)

namespace fs = std::filesystem;

static fs::path g_tmp;

/*---------------------------------------------------------*\
||| Fixtures                                                 ||
\*---------------------------------------------------------*/

/* One device type on disk so compact documents resolve. */
static void WriteTestType(const fs::path& dir, int leds)
{
    fs::create_directories(dir);
    const json ent = json::object({
        { "geometry", "fan_body" },
        { "zone",     "ring"     },
    });
    const json doc = json::object({
        { "schema_version", 1          },
        { "id",             "test-fan" },
        { "name",           "Test Fan" },
        { "category",       "fan"      },
        { "entities", json::object({{ "body", ent }}) },
        { "zones", json::array({ json::object({
              { "id",        "ring" },
              { "entity",    "body" },
              { "led_count", leds   },
              { "layout", json::object({
                    { "type",     "ring" },
                    { "radius_m", 0.05  } }) } }) }) },
    });
    std::ofstream(dir / "test-fan.device.json") << doc.dump(2);
}

/* A minimal compact v3 workspace document. `pad` lands in the
   verbatim-retained extensions section so byte-size tests can
   grow the document without changing its meaning. */
static json WorkspaceDoc(const std::string& name,
                         size_t pad = 0)
{
    json doc = json::object({
        { "schema_version", 3    },
        { "name",           name },
        { "devices", json::object({
              { "fan", json::object({
                    { "type", "test-fan" },
                    { "x", 0.1 }, { "y", 0.05 }, { "z", -0.02 },
                    { "rx", 0.0 }, { "ry", 30.0 }, { "rz", 0.0 } }) } }) },
        { "bindings", json::object({
              { "b1", json::object({
                    { "controller_name", "Test Controller" },
                    { "zone_name",       "ring"            },
                    { "zone_leds",       8                 } }) } }) },
        { "device_settings", json::object({
              { "fan", json::object({
                    { "zones", json::object({
                          { "ring", json::object({
                                { "binding",   "b1"   },
                                { "addr_base", 0      },
                                { "verified",  true   } }) } }) } }) } }) },
    });
    if(pad)
    {
        doc["extensions"] = json::object(
            {{ "pad", std::string(pad, 'p') }});
    }
    return doc;
}

struct Rig
{
    openrgb2::Engine                 engine;
    studio::PresetRegistry           devices;
    WorkspaceService::Deps           wdeps;
    EngineService::Deps              edeps;
    EngineServiceOptions             eopts;
    IpcServerOptions                 sopts;
    std::unique_ptr<WorkspaceService> ws;
    std::unique_ptr<EngineService>    svc;
    std::unique_ptr<IpcServer>        server;

    Rig(const fs::path& root)
    {
        std::vector<std::string> errs;
        devices.LoadDirectory((g_tmp / "types").string(), &errs);
        CHECK(errs.empty());
        wdeps.devices = devices;
        /* The workspace publish seam is the SAME scene-apply
           path as SET_SCENE — wired lazily because the service
           object is constructed after the workspace service. */
        wdeps.apply_scene =
            [this](std::shared_ptr<const WorkspaceCandidate> cand,
                   std::string& err) -> bool
            {
                return svc && cand &&
                       svc->ApplyWorkspaceCandidate(*cand, err);
            };
        ws = std::make_unique<WorkspaceService>(root.string(),
                                                wdeps);
        edeps.workspace = ws.get();
    }

    void Start()
    {
        svc    = std::make_unique<EngineService>(engine, edeps,
                                                 eopts);
        server = std::make_unique<IpcServer>(*svc, sopts);
        svc->SetEventSink(
            [this](const IpcEvent& ev) { server->Emit(ev); });
    }
};

static json Welcome(TestClient& c, IpcServer& server,
                    ChannelKind kind = ChannelKind::Command)
{
    CHECK(server.Serve(c.MakeChannel(), kind));
    c.Hello();
    Message m;
    CHECK(c.RecvMsg(m, 5000));
    CHECK(m.type == MsgType::Welcome);
    return m.Body();
}

/* Send a WORKSPACE_COMMAND; seq carries the request id. */
static void WsSend(TestClient& c, uint32_t& seq, const json& body)
{
    c.SendMsg(MsgType::WorkspaceCommand, ++seq, body);
}

/* Read until the reply for `id` arrives; EVENTs are collected
   in `events` when given. Returns the reply message. Gives up
   early once the server closed the session and everything it
   wrote has been read. */
static bool RecvReply(TestClient& c, uint32_t id, Message& out,
                      std::vector<json>* events = nullptr,
                      uint32_t timeout_ms = 8000)
{
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms);
    while(std::chrono::steady_clock::now() < deadline)
    {
        Message m;
        if(!c.RecvMsg(m, 1000))
        {
            bool closed = false;
            {
                std::lock_guard<std::mutex> lock(c.State()->m);
                closed = c.State()->server_closed;
            }
            if(closed)
            {
                std::printf("  (request %u: session closed by the "
                            "server)\n", id);
                return false;
            }
            continue;
        }
        if(m.type == MsgType::Event)
        {
            if(events)
            {
                events->push_back(m.Body());
            }
            continue;
        }
        if(m.request_id == id)
        {
            out = m;
            return true;
        }
    }
    return false;
}

static json WsCall(TestClient& c, uint32_t& seq, const json& body,
                   std::vector<json>* events = nullptr)
{
    WsSend(c, seq, body);
    Message m;
    CHECK(RecvReply(c, seq, m, events));
    return m.Body();
}

static bool IsErr(const Message& m, ErrCode code,
                  const char* detail = nullptr)
{
    if(m.type != MsgType::Error)
    {
        return false;
    }
    const json b = m.Body();
    if(b.is_discarded())
    {
        return false;
    }
    if(b.value("code", (uint32_t)0xFFFFFFFF) != (uint32_t)code)
    {
        return false;
    }
    if(detail && b.value("detail", std::string()) != detail)
    {
        return false;
    }
    return true;
}

static json WsCallErr(TestClient& c, uint32_t& seq,
                      const json& body, ErrCode code,
                      const char* detail = nullptr)
{
    WsSend(c, seq, body);
    Message m;
    CHECK(RecvReply(c, seq, m));
    CHECK(IsErr(m, code, detail));
    return m.Body();
}

/* Poll job_status until the job reaches a terminal state;
   returns the last status body. EVENTs arriving mid-poll are
   collected into `events` when given — never dropped, so the
   completion event can't be lost to polling. A lost or refused
   poll (rate_limited, closed session) ends the wait at once:
   no later poll can succeed. */
static json WaitJob(TestClient& c, uint32_t& seq, uint64_t job_id,
                    uint32_t timeout_ms = 10000,
                    std::vector<json>* events = nullptr)
{
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms);
    json last;
    while(std::chrono::steady_clock::now() < deadline)
    {
        const json r = WsCall(c, seq, json::object(
            {{ "verb",   "job_status" },
             { "job_id", job_id       }}), events);
        last = r;
        const std::string st = r.value("state", std::string());
        if(st == "succeeded" || st == "failed" ||
           st == "cancelled")
        {
            return r;
        }
        if(st.empty())
        {
            std::printf("FAIL: job %llu poll failed: %s\n",
                        (unsigned long long)job_id,
                        r.dump().c_str());
            ++checks; ++failures;
            return r;
        }
        std::this_thread::sleep_for(kIpcPollPace);
    }
    std::printf("FAIL: job %llu never reached a terminal state\n",
                (unsigned long long)job_id);
    ++checks; ++failures;
    return last;
}

/* Full upload: begin -> ordered chunks -> finish. Returns the
   staged token ("" on any step failure). */
static std::string Upload(TestClient& c, uint32_t& seq,
                          const std::string& kind,
                          const std::string& bytes)
{
    const json r = WsCall(c, seq, json::object({
        { "verb",      "transfer_begin"              },
        { "direction", "upload"                      },
        { "kind",      kind                          },
        { "length",    (uint64_t)bytes.size()        },
        { "sha256",    Sha256Hex(bytes)              },
    }));
    if(!r.value("transfer_id", std::string()).size())
    {
        return "";
    }
    const std::string tid = r["transfer_id"].get<std::string>();
    size_t off = 0;
    while(off < bytes.size())
    {
        const size_t n = std::min<size_t>(bytes.size() - off,
                                          120 * 1024);
        const json cr = WsCall(c, seq, json::object({
            { "verb",        "transfer_chunk" },
            { "transfer_id", tid              },
            { "offset",      (uint64_t)off    },
            { "data",        Base64Encode(
                                 bytes.data() + off, n) },
        }));
        CHECK(cr.value("received", 0ull) == off + n);
        off += n;
    }
    const json f = WsCall(c, seq, json::object({
        { "verb",        "transfer_finish" },
        { "transfer_id", tid               },
    }));
    return f.value("staged", std::string());
}

static bool HasCaps(const json& welcome)
{
    const json caps = welcome.value("capabilities",
                                    nlohmann::json::array());
    for(const json& cap : caps)
    {
        if(cap.is_string() &&
           cap.get<std::string>() == "studio_workspace_v1")
        {
            return true;
        }
    }
    return false;
}

/*---------------------------------------------------------*\
||| main                                                     ||
\*---------------------------------------------------------*/
int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    g_tmp = fs::temp_directory_path() /
            ("o2-ipcws-" + std::to_string((uint64_t)
                 std::chrono::steady_clock::now()
                     .time_since_epoch().count()));
    fs::create_directories(g_tmp);
    WriteTestType(g_tmp / "types", 8);

    uint32_t seq = 0;

    /*---- capability negotiation ----------------------------*/
    {
        Rig rig(g_tmp / "cap");
        rig.Start();
        TestClient c;
        const json w = Welcome(c, *rig.server);
        CHECK(HasCaps(w));
        /* An unmanaged service still answers metadata. */
        const json g = WsCall(c, seq, json::object(
            {{ "verb", "get" }}));
        CHECK(g.value("managed", true) == false);
    }

    /*---- missing-capability fallback ------------------------*/
    {
        Rig rig(g_tmp / "nocap");
        rig.edeps.workspace = nullptr;    /* unwired: no surface */
        rig.Start();
        TestClient c;
        const json w = Welcome(c, *rig.server);
        CHECK(!HasCaps(w));
        WsCallErr(c, seq, json::object({{ "verb", "get" }}),
                  ErrCode::Unavailable);
        /* Old verbs keep working unchanged on the same server. */
        c.SendMsg(MsgType::Ping, ++seq, json::object());
        Message m;
        CHECK(RecvReply(c, seq, m));
        CHECK(m.type == MsgType::Pong);
    }

    /*---- subscribe "workspace" + initial snapshot -----------*/
    {
        Rig rig(g_tmp / "sub");
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        c.SendMsg(MsgType::Subscribe, ++seq,
                  json::object(
                      {{ "events", json::array({"workspace"}) }}));
        Message m;
        CHECK(RecvReply(c, seq, m));
        CHECK(m.type == MsgType::Ok);
        /* the initial snapshot EVENT for the kind arrives */
        bool got = false;
        for(int i = 0; i < 4 && !got; ++i)
        {
            Message ev;
            if(!c.RecvMsg(ev, 3000)) continue;
            if(ev.type == MsgType::Event &&
               ev.Body().value("kind", std::string()) == "workspace")
            {
                got = true;
                CHECK(ev.Body()["data"].value("managed", true)
                      == false);
            }
        }
        CHECK(got);
    }

    /*---- adoption pushes a fresh snapshot EVENT -------------
       A session whose initial snapshot predates adoption (the
       boot re-adopt race: listeners accept before Open runs)
       must be pushed the `get`-shaped snapshot on the publish
       — otherwise it latches managed:false and every save hits
       the workspace_required refusal on the legacy path. */
    {
        const fs::path root = g_tmp / "adopt";
        {
            Rig rig1(root);
            rig1.Start();
            const WorkspaceService::Result sr = rig1.ws->Save(
                "w1", WorkspaceDoc("managed-a"), 0);
            CHECK(sr.ok);
        }
        Rig rig(root);
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        c.SendMsg(MsgType::Subscribe, ++seq,
                  json::object({{ "events",
                                  json::array({"workspace"}) }}));
        Message m;
        CHECK(RecvReply(c, seq, m));
        CHECK(m.type == MsgType::Ok);
        bool saw_unmanaged = false;
        for(int i = 0; i < 4 && !saw_unmanaged; ++i)
        {
            Message ev;
            if(!c.RecvMsg(ev, 3000)) continue;
            const json b = ev.Body();
            if(ev.type == MsgType::Event &&
               b.value("kind", std::string()) == "workspace" &&
               b["data"].is_object() &&
               b["data"].contains("managed"))
            {
                saw_unmanaged = true;
                CHECK(b["data"].value("managed", true) == false);
            }
        }
        CHECK(saw_unmanaged);

        /* Boot-style direct adoption — EngineHost's re-adopt
           calls Open() the same way. */
        const WorkspaceService::Result or_ = rig.ws->Open("w1");
        CHECK(or_.ok);
        bool saw_managed = false;
        for(int i = 0; i < 12 && !saw_managed; ++i)
        {
            Message ev;
            if(!c.RecvMsg(ev, 2000)) continue;
            const json b = ev.Body();
            if(ev.type == MsgType::Event &&
               b.value("kind", std::string()) == "workspace" &&
               b["data"].is_object() &&
               b["data"].value("managed", false) &&
               b["data"].value("id", std::string()) == "w1")
            {
                saw_managed = true;
            }
        }
        CHECK(saw_managed);
    }

    /*---- diagnostics channel stays read-only ----------------*/
    {
        Rig rig(g_tmp / "diag");
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server, ChannelKind::Diagnostics);
        c.SendMsg(MsgType::WorkspaceCommand, ++seq,
                  json::object({{ "verb", "get" }}));
        Message m;
        CHECK(RecvReply(c, seq, m));
        CHECK(IsErr(m, ErrCode::ReadOnly));
    }

    /*---- 1 MiB envelope boundary ----------------------------*/
    {
        Rig rig(g_tmp / "envelope");
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);

        /* Exactly at the cap: an ignored "pad" field makes a
           valid request whose serialized body is 1 MiB. */
        json base = json::object(
            {{ "verb", "get" }, { "pad", "" }});
        const size_t over = base.dump().size();
        base["pad"] = std::string(kMaxBodyBytes - over, 'x');
        CHECK(base.dump().size() == kMaxBodyBytes);
        WsSend(c, seq, base);
        Message m;
        CHECK(RecvReply(c, seq, m));
        CHECK(m.type == MsgType::Ok);

        /* Past the cap: too_large, then the connection stays
           alive (PING still answers). */
        std::vector<uint8_t> big;
        auto put = [&](uint32_t v, int bytes)
        { for(int i = 0; i < bytes; ++i)
              big.push_back((uint8_t)(v >> (8 * i))); };
        put(kMagic, 4); put(kProtocolVersion, 2);
        put((uint16_t)MsgType::WorkspaceCommand, 2);
        put(++seq, 4); put(kMaxBodyBytes + 1, 4);
        c.SendBytes(big);
        /* The whole declared body: it is discarded by length. */
        c.SendBytes(std::vector<uint8_t>((size_t)kMaxBodyBytes + 1,
                                         '#'));
        c.SendMsg(MsgType::Ping, ++seq, json::object());
        CHECK(RecvReply(c, seq - 1, m));
        CHECK(IsErr(m, ErrCode::TooLarge));
        CHECK(RecvReply(c, seq, m));
        CHECK(m.type == MsgType::Pong);
    }

    /*---- commit a staged candidate -> managed + applied -----*/
    Rig* mainrig = nullptr;
    {
            Rig* rig = new Rig(g_tmp / "main");
        /* Many sequential test sessions share this server — a
           TestClient's session dies only when its reader sees
           the close, so the connection cap must outlast the
           whole suite, not just live clients. */
        rig->sopts.max_connections = 64;
        rig->Start();
        mainrig = rig;
        TestClient c;
        Welcome(c, *rig->server);
        std::vector<json> events;
        c.SendMsg(MsgType::Subscribe, ++seq,
                  json::object({{ "events", "all" }}));
        Message m;
        CHECK(RecvReply(c, seq, m, &events));

        const std::string bytes = WorkspaceDoc("managed-a").dump(2);
        const std::string tok =
            Upload(c, seq, "document", bytes);
        CHECK(!tok.empty());

        const json r = WsCall(c, seq, json::object({
            { "verb",              "commit" },
            { "id",                "w1"     },
            { "base_revision",     0        },
            { "resource_revision", 0        },
            { "staged",            tok      },
        }), &events);
        CHECK(r.value("accepted", false));
        const uint64_t job = r.value("job_id", 0ull);
        CHECK(job != 0);
        const json st = WaitJob(c, seq, job, 10000, &events);
        CHECK(st.value("state", "") == "succeeded");
        CHECK(st.value("committed", false));
        CHECK(st.value("applied", false) == true);
        CHECK(st.value("workspace_revision", 0ull) == 1);

        /* The completion EVENT carries job id + revision +
           success — the documented reconcile surface. It may
           have arrived while WaitJob was polling, so the
           collected events are scanned first. */
        auto ev_match = [&](const json& b)
        {
            return b.value("kind", std::string()) == "workspace" &&
                   b.contains("data") && b["data"].is_object() &&
                   b["data"].value("job_id", 0ull) == job;
        };
        bool ev_ok = false;
        for(const json& b : events)
        {
            if(ev_match(b))
            {
                ev_ok = true;
                CHECK(b["data"].value("state", "") == "succeeded");
                CHECK(b["data"].value("workspace_revision", 0ull)
                      == 1);
            }
        }
        for(int i = 0; i < 8 && !ev_ok; ++i)
        {
            Message ev;
            if(!c.RecvMsg(ev, 2000)) continue;
            const json b = ev.Body();
            if(ev.type == MsgType::Event && ev_match(b))
            {
                ev_ok = true;
                CHECK(b["data"].value("state", "") == "succeeded");
                CHECK(b["data"].value("workspace_revision", 0ull)
                      == 1);
            }
        }
        CHECK(ev_ok);

        /* The publish ALSO rebroadcasts the `get`-shaped
           snapshot — distinct from the job record (managed/id
           keys vs job_id/state) — so non-initiating sessions
           converge on managed:true without polling. */
        auto snap_match = [&](const json& b)
        {
            return b.value("kind", std::string()) == "workspace" &&
                   b.contains("data") && b["data"].is_object() &&
                   b["data"].value("managed", false) &&
                   b["data"].value("id", std::string()) == "w1";
        };
        bool snap_ev = false;
        for(const json& b : events)
        {
            if(snap_match(b))
            {
                snap_ev = true;
            }
        }
        for(int i = 0; i < 8 && !snap_ev; ++i)
        {
            Message ev;
            if(!c.RecvMsg(ev, 2000)) continue;
            const json b = ev.Body();
            if(ev.type == MsgType::Event && snap_match(b))
            {
                snap_ev = true;
            }
        }
        CHECK(snap_ev);

        const json g = WsCall(c, seq, json::object(
            {{ "verb", "get" }}));
        CHECK(g.value("managed", false));
        CHECK(g.value("id", "") == "w1");
        CHECK(g.value("workspace_revision", 0ull) == 1);
        CHECK(g.value("content_sha256", "").size() == 64);
        /* applied through the shared scene-apply path */
        CHECK(rig->svc->SceneRevision() == 1);
        CHECK(rig->svc->Scene()->name == "managed-a");
        }

    /*---- managed workspace gates lossy legacy mutations ----*/
    {
        Rig& rig = *mainrig;
        TestClient c;
        Welcome(c, *rig.server);
        const json doc = json::object({
            { "version", 2 },
            { "name",    "legacy" },
            { "objects", json::array() },
        });
        c.SendMsg(MsgType::SetScene, ++seq,
                  json::object({{ "document", doc }}));
        Message m;
        CHECK(RecvReply(c, seq, m));
        CHECK(IsErr(m, ErrCode::BadRequest, "workspace_required"));

        c.SendMsg(MsgType::LayoutCommand, ++seq, json::object({
            { "verb",      "set_position"              },
            { "object_id", "o1"                        },
            { "position", json::object(
                {{ "x", 1 }, { "y", 2 }, { "z", 3 }}) },
        }));
        CHECK(RecvReply(c, seq, m));
        CHECK(IsErr(m, ErrCode::BadRequest, "workspace_required"));

        /* identify is NOT a document mutation — it must not be
           workspace-gated (no mapper wired -> honest
           unavailable, not workspace_required). */
        c.SendMsg(MsgType::LayoutCommand, ++seq, json::object({
            { "verb",       "identify" },
            { "controller", json::object(
                {{ "device", "x" }, { "serial", "y" },
                 { "location", "z" }, { "zone", "" }}) },
        }));
        CHECK(RecvReply(c, seq, m));
        CHECK(IsErr(m, ErrCode::Unavailable));

        /* GET_SCENE and telemetry stay available. */
        c.SendMsg(MsgType::GetScene, ++seq, json::object());
        CHECK(RecvReply(c, seq, m));
        CHECK(m.type == MsgType::Scene);
        CHECK(m.Body().value("workspace", json::object())
                  .value("managed", false));
        c.SendMsg(MsgType::GetState, ++seq, json::object());
        CHECK(RecvReply(c, seq, m));
        CHECK(m.type == MsgType::State);
    }

    /*---- two-client conflict: stale writer never wins -------*/
    {
        Rig& rig = *mainrig;
        TestClient a, b;
        Welcome(a, *rig.server);
        Welcome(b, *rig.server);

        const json ga = WsCall(a, seq, json::object(
            {{ "verb", "get" }}));
        const uint64_t rev_a = ga["workspace_revision"].get<uint64_t>();
        const uint64_t res_a = ga["resource_revision"].get<uint64_t>();
        CHECK(rev_a == 1);

        /* Client B commits first (revision 2). */
        const json rb = WsCall(b, seq, json::object({
            { "verb",              "commit"                    },
            { "id",                "w1"                        },
            { "base_revision",     rev_a                       },
            { "resource_revision", res_a                       },
            { "document",          WorkspaceDoc("managed-b")   },
        }));
        const json stb = WaitJob(b, seq, rb["job_id"].get<uint64_t>());
        CHECK(stb.value("state", "") == "succeeded");
        CHECK(stb.value("workspace_revision", 0ull) == 2);

        /* Client A replays a stale base — out-of-order reply
           must NOT overwrite B's newer work. */
        const json ra = WsCall(a, seq, json::object({
            { "verb",              "commit"                    },
            { "id",                "w1"                        },
            { "base_revision",     rev_a                       },
            { "resource_revision", res_a                       },
            { "document",          WorkspaceDoc("stale-a")     },
        }));
        CHECK(ra.value("accepted", false));
        const json sta = WaitJob(a, seq, ra["job_id"].get<uint64_t>());
        CHECK(sta.value("state", "") == "failed");
        CHECK(sta.value("detail", "") == "revision_conflict");

        const json g = WsCall(a, seq, json::object(
            {{ "verb", "get" }}));
        CHECK(g.value("workspace_revision", 0ull) == 2);
        CHECK(g.value("name", "") == "managed-b");
    }

    /*---- stale resource revision ----------------------------*/
    {
        Rig& rig = *mainrig;
        TestClient c;
        Welcome(c, *rig.server);
        const json g = WsCall(c, seq, json::object(
            {{ "verb", "get" }}));
        const json r = WsCall(c, seq, json::object({
            { "verb",              "commit"                          },
            { "id",                "w1"                              },
            { "base_revision",     g["workspace_revision"]           },
            { "resource_revision",
              g["resource_revision"].get<uint64_t>() + 7             },
            { "document",          WorkspaceDoc("res-stale")         },
        }));
        const json st = WaitJob(c, seq, r["job_id"].get<uint64_t>());
        CHECK(st.value("state", "") == "failed");
        CHECK(st.value("detail", "") == "revision_conflict");
    }

    /*---- generation recovery keeps the workspace writable ---*/
    {
        /* Task 12 qualification found a durable wedge: a
           corrupted ACTIVE generation makes Open() adopt the
           marker-backup generation, so the published revision
           steps BACK while the durable marker keeps pointing at
           the corrupt one. Every subsequent commit then failed
           revision_conflict forever — the marker gate saw the
           corrupt revision, the client only knew the recovered
           one. The service now translates the gate for the
           owner of the recovered state; this test pins it. */
        Rig rig(g_tmp / "wreck");
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);

        /* Two commits -> gen-000001 (rev1) + gen-000002
           (rev2); the marker backup now points at gen1. */
        json r1 = WsCall(c, seq, json::object({
            { "verb",              "commit"             },
            { "id",                "wrec"               },
            { "base_revision",     0                    },
            { "resource_revision", 0                    },
            { "document",          WorkspaceDoc("r1")   },
        }));
        json s1 = WaitJob(c, seq, r1["job_id"].get<uint64_t>());
        CHECK(s1.value("state", "") == "succeeded");
        const json g1 = WsCall(c, seq, json::object(
            {{ "verb", "get" }}));
        const uint64_t res1 =
            g1.value("resource_revision", 0ull);
        json r2 = WsCall(c, seq, json::object({
            { "verb",              "commit"             },
            { "id",                "wrec"               },
            { "base_revision",     1                    },
            { "resource_revision", res1                 },
            { "document",          WorkspaceDoc("r2")   },
        }));
        json s2 = WaitJob(c, seq, r2["job_id"].get<uint64_t>());
        CHECK(s2.value("state", "") == "succeeded");

        /* Corrupt the ACTIVE generation on disk — the marker
           still names gen-000002 but its manifest hash no
           longer verifies. */
        const fs::path wsdir =
            (g_tmp / "wreck") / "wrec";
        const fs::path gdoc = wsdir / "generations" /
                              "gen-000002" / "document.json";
        std::ofstream(gdoc, std::ios::binary | std::ios::trunc)
            << "{ tampered }";

        /* reload -> Recovered: the published revision steps
           back to the last-valid generation's (rev 1). */
        json rr = WsCall(c, seq, json::object({
            { "verb", "reload" }, { "id", "wrec" },
        }));
        const json srr = WaitJob(c, seq,
                                 rr["job_id"].get<uint64_t>());
        CHECK(srr.value("state", "") == "succeeded");
        const json gr = WsCall(c, seq, json::object(
            {{ "verb", "get" }}));
        CHECK(gr.value("managed", false) == true);
        CHECK(gr.value("workspace_revision", 0ull) == 1);
        CHECK(gr.value("name", "") == "r1");

        /* THE REGRESSION: a commit by a client holding the
           recovered revision must land — before the fix this
           failed revision_conflict forever because the marker
           still carried revision 2. */
        json r3 = WsCall(c, seq, json::object({
            { "verb",              "commit"             },
            { "id",                "wrec"               },
            { "base_revision",     gr["workspace_revision"] },
            { "resource_revision", gr["resource_revision"] },
            { "document",          WorkspaceDoc("r3")   },
        }));
        CHECK(r3.value("accepted", true) ||
              r3.contains("job_id"));
        const json s3 = WaitJob(c, seq, r3["job_id"].get<uint64_t>());
        CHECK(s3.value("state", "") == "succeeded");
        CHECK(s3.value("committed", false));
        const json g3 = WsCall(c, seq, json::object(
            {{ "verb", "get" }}));
        CHECK(g3.value("workspace_revision", 0ull) == 3);
        CHECK(g3.value("name", "") == "r3");
    }

    /*---- path traversal / absolute ids ----------------------*/
    {
        Rig rig(g_tmp / "paths");
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        WsCallErr(c, seq, json::object({
            { "verb", "commit" }, { "id", "../escape" },
            { "base_revision", 0 }, { "resource_revision", 0 },
            { "document", WorkspaceDoc("x") },
        }), ErrCode::BadRequest);
        WsCallErr(c, seq, json::object({
            { "verb", "commit" }, { "id", "C:/abs" },
            { "base_revision", 0 }, { "resource_revision", 0 },
            { "document", WorkspaceDoc("x") },
        }), ErrCode::BadRequest);
        /* a staged token is an opaque id — traversal never
           reaches the filesystem */
        WsCallErr(c, seq, json::object({
            { "verb", "commit" }, { "id", "w1" },
            { "base_revision", 0 }, { "resource_revision", 0 },
            { "staged", "../../secret" },
        }), ErrCode::BadRequest);
        /* client-chosen paths are never accepted */
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "document" }, { "length", 10 },
            { "sha256", std::string(64, '0') },
            { "path", "C:/evil.json" },
        }), ErrCode::BadRequest);
    }

    /*---- transfer bounds: order/hash/length/chunk -----------*/
    {
        Rig rig(g_tmp / "tbounds");
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);

        const std::string bytes = WorkspaceDoc("x").dump(2);
        const json r = WsCall(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "document" },
            { "length", (uint64_t)bytes.size() },
            { "sha256", Sha256Hex(bytes) },
        }));
        const std::string tid = r["transfer_id"].get<std::string>();
        CHECK(!tid.empty());

        /* out-of-order offset -> chunk_order */
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_chunk" }, { "transfer_id", tid },
            { "offset", 5 },
            { "data", Base64Encode(bytes.data(), 16) },
        }), ErrCode::BadRequest, "chunk_order");

        /* chunk past the decoded bound -> too_large */
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_chunk" }, { "transfer_id", tid },
            { "offset", 0 },
            { "data", Base64Encode(
                          std::string(200 * 1024, 'z').data(),
                          200 * 1024) },
        }), ErrCode::BadRequest, "too_large");

        /* finish before the declared length -> length_mismatch */
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_finish" }, { "transfer_id", tid },
        }), ErrCode::BadRequest, "length_mismatch");

        /* correct bytes but wrong declared hash -> hash_mismatch */
        const json r2 = WsCall(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "document" },
            { "length", (uint64_t)bytes.size() },
            { "sha256", Sha256Hex("different content") },
        }));
        const std::string tid2 = r2["transfer_id"].get<std::string>();
        WsCall(c, seq, json::object({
            { "verb", "transfer_chunk" }, { "transfer_id", tid2 },
            { "offset", 0 }, { "data", Base64Encode(bytes.data(),
                                                    bytes.size()) },
        }));
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_finish" }, { "transfer_id", tid2 },
        }), ErrCode::BadRequest, "hash_mismatch");

        /* third open transfer on the session -> transfer_limit */
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "document" }, { "length", 4 },
            { "sha256", Sha256Hex("1234") },
        }), ErrCode::BadRequest, "transfer_limit");

        /* a second session is independent */
        TestClient c2;
        Welcome(c2, *rig.server);
        const json r3 = WsCall(c2, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "document" }, { "length", 4 },
            { "sha256", Sha256Hex("1234") },
        }));
        CHECK(!r3.value("transfer_id", "").empty());
        /* ... but foreign-session tokens don't cross */
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_finish" },
            { "transfer_id", r3["transfer_id"] },
        }), ErrCode::BadRequest, "unknown_transfer");
    }

    /*---- aggregate staging cap -------------------------------*/
    {
        Rig rig(g_tmp / "aggcap");
        rig.eopts.transfers.max_staged_total_bytes = 300 * 1024;
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        const json r1 = WsCall(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "bundle" }, { "length", 200 * 1024 },
            { "sha256", std::string(64, 'a') },
        }));
        CHECK(!r1.value("transfer_id", "").empty());
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "bundle" }, { "length", 200 * 1024 },
            { "sha256", std::string(64, 'b') },
        }), ErrCode::BadRequest, "aggregate_cap");
    }

    /*---- expired transfer ------------------------------------*/
    {
        Rig rig(g_tmp / "expiry");
        rig.eopts.transfers.idle_expiry_ms = 80;
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        const json r = WsCall(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "document" }, { "length", 4 },
            { "sha256", Sha256Hex("1234") },
        }));
        const std::string tid = r["transfer_id"].get<std::string>();
        CHECK(!tid.empty());
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        /* any command lazily sweeps; the dead transfer is gone —
           and says so with the documented token (audit I-5), not
           as an id the server never issued */
        WsCall(c, seq, json::object({{ "verb", "list" }}));
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_chunk" }, { "transfer_id", tid },
            { "offset", 0 }, { "data", Base64Encode("1234", 4) },
        }), ErrCode::BadRequest, "transfer_expired");
        /* a never-issued id stays unknown_transfer */
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_finish" },
            { "transfer_id", "tr-999-0000000000000000" },
        }), ErrCode::BadRequest, "unknown_transfer");
    }

    /*---- finished upload token lifetime (audit I-5) ----------*/
    {
        /* A finish-verified token is what an import dialog holds
           between import_inspect and import_commit while the user
           reviews conflicts — it must outlive the 60 s OPEN-stream
           idle bound, stay alive while it is being used, and say
           transfer_expired when it finally lapses. */
        Rig rig(g_tmp / "staged-expiry");
        rig.eopts.transfers.idle_expiry_ms   = 80;
        rig.eopts.transfers.staged_expiry_ms = 1500;
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        const std::string tok = Upload(c, seq, "document",
            WorkspaceDoc("staged-life").dump(2));
        CHECK(!tok.empty());
        auto run = [&](const char* verb, uint64_t base) -> json
        {
            const json r = WsCall(c, seq, json::object({
                { "verb",              verb   },
                { "id",                "sl1"  },
                { "base_revision",     base   },
                { "resource_revision", 0      },
                { "staged",            tok    },
            }));
            if(!r.value("accepted", false))
            {
                return r;
            }
            return WaitJob(c, seq, r["job_id"].get<uint64_t>());
        };
        /* well past the open-stream idle bound */
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        WsCall(c, seq, json::object({{ "verb", "list" }}));
        CHECK(run("validate", 0).value("state", "") == "succeeded");
        /* ~1.2 s after finish, but only ~0.9 s after the last
           use: refresh-on-use keeps it alive */
        std::this_thread::sleep_for(std::chrono::milliseconds(900));
        WsCall(c, seq, json::object({{ "verb", "list" }}));
        CHECK(run("commit", 0).value("state", "") == "succeeded");
        /* idle past the staged bound -> transfer_expired */
        std::this_thread::sleep_for(std::chrono::milliseconds(1800));
        WsCall(c, seq, json::object({{ "verb", "list" }}));
        WsCallErr(c, seq, json::object({
            { "verb",              "commit" },
            { "id",                "sl1"    },
            { "base_revision",     1        },
            { "resource_revision", 0        },
            { "staged",            tok      },
        }), ErrCode::BadRequest, "transfer_expired");
        WsCallErr(c, seq, json::object({
            { "verb",   "preview_begin" },
            { "staged", tok             },
        }), ErrCode::BadRequest, "transfer_expired");
    }

    /*---- a queued job pins its staged token (audit I-5) -------*/
    {
        Rig rig(g_tmp / "staged-pin");
        rig.eopts.transfers.idle_expiry_ms   = 80;
        rig.eopts.transfers.staged_expiry_ms = 300;
        std::atomic<bool> release{ false };
        rig.ws->SetPreJobHookForTesting(
            [&release](const std::string& verb)
            {
                if(verb != "validate")
                {
                    return;
                }
                for(int i = 0; i < 500 && !release.load(); ++i)
                {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(10));
                }
            });
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        const std::string tok = Upload(c, seq, "document",
            WorkspaceDoc("pinned").dump(2));
        CHECK(!tok.empty());
        /* a blocker holds the single worker ... */
        const json b = WsCall(c, seq, json::object({
            { "verb",              "validate" },
            { "id",                "pin1"     },
            { "base_revision",     0          },
            { "resource_revision", 0          },
            { "document",          WorkspaceDoc("blocker") },
        }));
        CHECK(b.value("accepted", false));
        /* ... so the commit referencing `tok` sits queued */
        const json q = WsCall(c, seq, json::object({
            { "verb",              "commit" },
            { "id",                "pin1"   },
            { "base_revision",     0        },
            { "resource_revision", 0        },
            { "staged",            tok      },
        }));
        CHECK(q.value("accepted", false));
        /* queued longer than the staged bound, sweeps running */
        for(int i = 0; i < 7; ++i)
        {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(100));
            WsCall(c, seq, json::object({{ "verb", "list" }}));
        }
        release.store(true);
        const json st = WaitJob(c, seq, q["job_id"].get<uint64_t>());
        CHECK(st.value("state", "") == "succeeded");
        if(st.value("state", "") != "succeeded")
        {
            std::printf("  (pinned commit: %s / %s)\n",
                        st.value("error", "").c_str(),
                        st.value("detail", "").c_str());
        }
        /* the terminal job released the pin: the token lapses */
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        WsCall(c, seq, json::object({{ "verb", "list" }}));
        WsCallErr(c, seq, json::object({
            { "verb",              "validate" },
            { "id",                "pin1"     },
            { "base_revision",     1          },
            { "resource_revision", 0          },
            { "staged",            tok        },
        }), ErrCode::BadRequest, "transfer_expired");
    }

    /*---- >1 MiB document through chunked transfer -----------*/
    {
        Rig rig(g_tmp / "bigdoc");
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        const std::string bytes =
            WorkspaceDoc("big", /*pad*/ (size_t)(1.4 * 1024 * 1024))
                .dump(2);
        CHECK(bytes.size() > kMaxBodyBytes);
        CHECK(bytes.size() < 4ull * 1024 * 1024);
        const std::string tok = Upload(c, seq, "document", bytes);
        CHECK(!tok.empty());
        const json r = WsCall(c, seq, json::object({
            { "verb", "commit" }, { "id", "big1" },
            { "base_revision", 0 }, { "resource_revision", 0 },
            { "staged", tok },
        }));
        const json st = WaitJob(c, seq, r["job_id"].get<uint64_t>());
        CHECK(st.value("state", "") == "succeeded");

        /* a declared upload past the document cap refuses up
           front — the 1 MiB envelope is never stretched */
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "document" }, { "length", 5ull * 1024 * 1024 },
            { "sha256", std::string(64, 'c') },
        }), ErrCode::BadRequest, "too_large");
    }

    /*---- bounded document download ---------------------------*/
    {
        Rig& rig = *mainrig;
        TestClient c;
        Welcome(c, *rig.server);
        const json r = WsCall(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "download" },
            { "kind", "document" }, { "id", "w1" },
        }));
        const std::string tid = r["transfer_id"].get<std::string>();
        CHECK(!tid.empty());
        CHECK(r.value("length", 0ull) > 0);
        CHECK(r.value("sha256", "").size() == 64);
        std::string got;
        uint64_t off = 0;
        bool eof = false;
        for(int i = 0; i < 64 && !eof; ++i)
        {
            const json cr = WsCall(c, seq, json::object({
                { "verb", "transfer_chunk" }, { "transfer_id", tid },
                { "offset", off },
            }));
            std::vector<uint8_t> dec;
            CHECK(Base64Decode(cr.value("data", ""), dec,
                               200 * 1024));
            got.append((const char*)dec.data(), dec.size());
            CHECK(cr.value("offset", 0ull) == off);
            off += dec.size();
            eof = cr.value("eof", false);
        }
        CHECK(eof);
        CHECK(Sha256Hex(got) == r["sha256"].get<std::string>());
        const json doc = json::parse(got, nullptr, false);
        CHECK(doc.is_object());
        CHECK(doc.value("name", "") == "managed-b");
        WsCall(c, seq, json::object({
            { "verb", "transfer_finish" }, { "transfer_id", tid },
        }));
    }

    /*---- download kind must match the content (audit I-12) --*/
    {
        /* The download path only ever serves a workspace
           DOCUMENT: a declared kind of bundle/asset/... would
           stage it under the wrong cap and label. */
        Rig& rig = *mainrig;
        TestClient c;
        Welcome(c, *rig.server);
        for(const char* k : { "bundle", "asset", "type", "export" })
        {
            WsCallErr(c, seq, json::object({
                { "verb", "transfer_begin" }, { "direction", "download" },
                { "kind", k }, { "id", "w1" },
            }), ErrCode::BadRequest, "bad_request");
        }
        /* kind omitted still means document */
        const json r = WsCall(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "download" },
            { "id", "w1" },
        }));
        CHECK(!r.value("transfer_id", "").empty());
        if(!r.value("transfer_id", "").empty())
        {
            WsCall(c, seq, json::object({
                { "verb", "transfer_finish" },
                { "transfer_id", r["transfer_id"] },
            }));
        }
    }

    /*---- resource_get never inlines past the cap (I-12) ------*/
    {
        /* A library type whose serialized document exceeds the
           reply budget is served through a staged download
           (document_omitted + transfer fields) instead of an
           over-cap reply that fails as a generic too_large. */
        Rig rig(g_tmp / "resget");
        const fs::path lib = g_tmp / "resget" / "library" / "devices";
        fs::create_directories(lib);
        std::stringstream tss;
        tss << std::ifstream(g_tmp / "types" /
                             "test-fan.device.json").rdbuf();
        json big = json::parse(tss.str(), nullptr, false);
        CHECK(big.is_object());
        big["id"]   = "big-fan";
        big["name"] = std::string(1200 * 1024, 'n');
        std::ofstream(lib / "big-fan.device.json") << big.dump();
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        const json small = WsCall(c, seq, json::object({
            { "verb", "resource_get" }, { "kind", "device_type" },
            { "id", "test-fan" },
        }));
        CHECK(small["document"].is_object());
        CHECK(!small.value("document_omitted", false));

        const json r = WsCall(c, seq, json::object({
            { "verb", "resource_get" }, { "kind", "device_type" },
            { "id", "big-fan" },
        }));
        CHECK(r.value("id", "") == "big-fan");
        CHECK(!r.contains("document"));
        CHECK(r.value("document_omitted", false));
        const std::string tid = r.value("transfer_id", std::string());
        CHECK(!tid.empty());
        std::string got;
        uint64_t off = 0;
        bool eof = tid.empty();
        for(int i = 0; i < 64 && !eof; ++i)
        {
            const json cr = WsCall(c, seq, json::object({
                { "verb", "transfer_chunk" }, { "transfer_id", tid },
                { "offset", off },
            }));
            std::vector<uint8_t> dec;
            CHECK(Base64Decode(cr.value("data", ""), dec,
                               200 * 1024));
            got.append((const char*)dec.data(), dec.size());
            off += dec.size();
            eof = cr.value("eof", false);
        }
        CHECK(got.size() == r.value("length", 0ull));
        CHECK(Sha256Hex(got) == r.value("sha256", std::string()));
        const json doc = json::parse(got, nullptr, false);
        CHECK(doc.is_object() &&
              doc.value("name", "").size() == 1200 * 1024);
        if(!tid.empty())
        {
            WsCall(c, seq, json::object({
                { "verb", "transfer_finish" }, { "transfer_id", tid },
            }));
        }
    }

    /*---- lost completion event: reconcile by job_status -----*/
    {
        Rig& rig = *mainrig;
        TestClient c;   /* never subscribes — event is "lost" */
        Welcome(c, *rig.server);
        const json g = WsCall(c, seq, json::object(
            {{ "verb", "get" }}));
        const json r = WsCall(c, seq, json::object({
            { "verb", "commit" }, { "id", "w1" },
            { "base_revision",     g["workspace_revision"] },
            { "resource_revision", g["resource_revision"]  },
            { "document", WorkspaceDoc("managed-c") },
        }));
        const json st = WaitJob(c, seq, r["job_id"].get<uint64_t>());
        CHECK(st.value("state", "") == "succeeded");
        CHECK(st.value("workspace_revision", 0ull) == 3);
    }

    /*---- disconnect during commit + reconnect reconcile -----*/
    {
        Rig rig(g_tmp / "disco");
        rig.Start();
        std::atomic<bool> release{ false };
        std::atomic<int>  hook_hits{ 0 };
        rig.ws->SetPreJobHookForTesting(
            [&](const std::string&) {
                ++hook_hits;
                while(!release.load())
                {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(1));
                }
            });
        TestClient c1;
        Welcome(c1, *rig.server);
        const json r1 = WsCall(c1, seq, json::object({
            { "verb", "commit" }, { "id", "w1" },
            { "base_revision", 0 }, { "resource_revision", 0 },
            { "document", WorkspaceDoc("disco-a") },
        }));
        const uint64_t job1 = r1["job_id"].get<uint64_t>();
        CHECK(WaitFor([&] { return hook_hits.load() >= 1; }));
        /* queue a second job on the same session */
        const json r2 = WsCall(c1, seq, json::object({
            { "verb", "commit" }, { "id", "w1" },
            { "base_revision", 1 }, { "resource_revision", 0 },
            { "document", WorkspaceDoc("disco-b") },
        }));
        CHECK(r2.value("accepted", false));

        /* client vanishes mid-commit; the running job's commit
           may still land durably — never rolled back — while
           the QUEUED job is cancelled with the session. */
        c1.CloseInbound();
        CHECK(WaitFor([&] {
            return rig.server->Stats().sessions_active == 0;
        }));
        release.store(true);

        TestClient c2;
        Welcome(c2, *rig.server);
        /* reconcile by revision: poll `get` until the accepted
           commit is visible — the dead session's job id is
           meaningless on the new session. */
        json g;
        CHECK(WaitFor([&] {
            g = WsCall(c2, seq, json::object({{ "verb", "get" }}));
            return g.value("managed", false) &&
                   g.value("name", "") == "disco-a";
        }, 8000));
        CHECK(g.value("workspace_revision", 0ull) == 1);
        /* the queued second commit never ran — the revision
           never advanced past the accepted one */
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        g = WsCall(c2, seq, json::object({{ "verb", "get" }}));
        CHECK(g.value("workspace_revision", 0ull) == 1);
        /* the dead session's job ids are not visible to the
           reconnecting session — reconcile is by revision */
        const json st2 = WsCall(c2, seq, json::object({
            { "verb", "job_status" }, { "job_id", job1 },
        }));
        CHECK(st2.value("found", true) == false);
    }

    /*---- PING stays responsive beside a slow workspace job --*/
    {
        Rig rig(g_tmp / "slowjob");
        rig.Start();
        std::atomic<bool> release{ false };
        rig.ws->SetPreJobHookForTesting(
            [&](const std::string&) {
                while(!release.load())
                {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(1));
                }
            });
        TestClient c1, c2;
        Welcome(c1, *rig.server);
        Welcome(c2, *rig.server);
        const json r = WsCall(c1, seq, json::object({
            { "verb", "commit" }, { "id", "w1" },
            { "base_revision", 0 }, { "resource_revision", 0 },
            { "document", WorkspaceDoc("slow") },
        }));
        CHECK(r.value("accepted", false));
        /* same session + foreign session both answer PING while
           the worker sits in the job */
        Message m;
        c1.SendMsg(MsgType::Ping, ++seq, json::object());
        CHECK(RecvReply(c1, seq, m, nullptr, 3000));
        CHECK(m.type == MsgType::Pong);
        c2.SendMsg(MsgType::Ping, ++seq, json::object());
        CHECK(RecvReply(c2, seq, m, nullptr, 3000));
        CHECK(m.type == MsgType::Pong);
        release.store(true);
        WaitJob(c1, seq, r["job_id"].get<uint64_t>());
    }

    /*---- pending-job bound (8) + job_cancel ------------------*/
    {
        Rig rig(g_tmp / "jobcap");
        rig.Start();
        std::atomic<bool> release{ false };
        std::atomic<int>  hits{ 0 };
        rig.ws->SetPreJobHookForTesting(
            [&](const std::string&) {
                ++hits;
                while(!release.load())
                {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(1));
                }
            });
        TestClient c;
        Welcome(c, *rig.server);
        auto commit = [&](uint64_t base)
        {
            return WsCall(c, seq, json::object({
                { "verb", "commit" }, { "id", "w1" },
                { "base_revision", base },
                { "resource_revision", 0 },
                { "document", WorkspaceDoc("q") },
            }));
        };
        json first = commit(0);
        CHECK(first.value("accepted", false));
        CHECK(WaitFor([&] { return hits.load() >= 1; }));
        /* 1 running + 8 pending is the bound — the 10th job is
           refused, never queued unboundedly */
        std::vector<uint64_t> queued;
        for(int i = 0; i < 8; ++i)
        {
            const json r = commit(0);
            CHECK(r.value("accepted", false));
            queued.push_back(r["job_id"].get<uint64_t>());
        }
        const json over = commit(0);
        CHECK(!over.value("accepted", true));
        CHECK(over.value("detail", "") == "busy");

        /* cancel a queued job; the running one cannot be
           cancelled */
        const json cancel = WsCall(c, seq, json::object({
            { "verb", "job_cancel" }, { "job_id", queued.back() },
        }));
        CHECK(cancel.value("cancelled", false) == true);
        const json busy_cancel = WsCallErr(c, seq, json::object({
            { "verb", "job_cancel" },
            { "job_id", first["job_id"] },
        }), ErrCode::BadRequest);
        (void)busy_cancel;
        WsCallErr(c, seq, json::object({
            { "verb", "job_cancel" }, { "job_id", 9999 },
        }), ErrCode::BadRequest);
        release.store(true);
        WaitJob(c, seq, first["job_id"].get<uint64_t>());
        /* the cancelled job reports cancelled when polled */
        const json cs = WsCall(c, seq, json::object({
            { "verb", "job_status" },
            { "job_id", queued.back() },
        }));
        CHECK(cs.value("state", "") == "cancelled");
    }

    /*---- preview verbs: honest errors before any session ---*/
    {
        /* Task 7 replaced the Unavailable stubs with the real
           bounded draft preview (preview_session_test covers
           the full surface). Here we only pin the honest
           pre-session failures: begin needs a document or a
           staged token, update needs an existing session, end
           is idempotent {active:false}. */
        Rig rig(g_tmp / "preview");
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);
        WsCallErr(c, seq, json::object({{ "verb",
            "preview_begin" }}), ErrCode::BadRequest);
        WsCallErr(c, seq, json::object({{ "verb",
            "preview_update" }}), ErrCode::BadRequest,
            "no_preview");
        const json end = WsCall(c, seq, json::object({
            { "verb", "preview_end" } }));
        CHECK(end.value("active", true) == false);
    }

    /*---- validate verb ----------------------------------------*/
    {
        Rig& rig = *mainrig;
        TestClient c;
        Welcome(c, *rig.server);
        json g = WsCall(c, seq, json::object({{ "verb", "get" }}));
        const json r = WsCall(c, seq, json::object({
            { "verb", "validate" }, { "id", "w1" },
            { "base_revision",     g["workspace_revision"] },
            { "resource_revision", g["resource_revision"]  },
            { "document", WorkspaceDoc("validated") },
        }));
        const json st = WaitJob(c, seq, r["job_id"].get<uint64_t>());
        CHECK(st.value("state", "") == "succeeded");
        CHECK(st["result"].value("valid", false) == true);
        /* validate never commits */
        g = WsCall(c, seq, json::object({{ "verb", "get" }}));
        CHECK(g.value("name", "") == "managed-c");
        CHECK(g.value("workspace_revision", 0ull) == 3);
    }

    /*---- save_copy commits another workspace w/o adopting ----*/
    {
        Rig& rig = *mainrig;
        TestClient c;
        Welcome(c, *rig.server);
        const json r = WsCall(c, seq, json::object({
            { "verb", "save_copy" }, { "id", "w2" },
            { "base_revision", 0 }, { "resource_revision", 0 },
            { "document", WorkspaceDoc("copy") },
        }));
        const json st = WaitJob(c, seq, r["job_id"].get<uint64_t>());
        CHECK(st.value("state", "") == "succeeded");
        CHECK(st.value("committed", false));
        const json g = WsCall(c, seq, json::object(
            {{ "verb", "get" }}));
        /* current workspace unchanged */
        CHECK(g.value("id", "") == "w1");
        CHECK(g.value("name", "") == "managed-c");
        const json l = WsCall(c, seq, json::object(
            {{ "verb", "list" }}));
        bool seen_w2 = false;
        for(const json& e : l["workspaces"])
        {
            seen_w2 |= e.get<std::string>() == "w2";
        }
        CHECK(seen_w2);
    }

    /*---- catalog + bounded page ------------------------------*/
    {
        Rig& rig = *mainrig;
        TestClient c;
        Welcome(c, *rig.server);
        const json cat = WsCall(c, seq, json::object({
            { "verb", "catalog" }, { "kind", "devices" },
            { "offset", 0 }, { "limit", 8 },
        }));
        CHECK(cat.value("kind", "") == "devices");
        CHECK(cat["entries"].is_array());
        bool found_fan = false;
        for(const json& e : cat["entries"])
        {
            found_fan |= e.value("id", "") == "test-fan";
        }
        CHECK(found_fan);
        WsCallErr(c, seq, json::object({
            { "verb", "catalog" }, { "kind", "bogus" },
        }), ErrCode::BadRequest);
    }

    /*---- effects catalog: byte-budgeted pages ---------------*/
    {
        /* A look library whose inlined document_texts would
           overflow the 1 MiB body cap must page instead of
           tearing the session down (fix round 2 — the round-1
           document inline made the reply byte-unbounded). */
        Rig& rig = *mainrig;
        const fs::path elib = rig.ws->Store().LibraryEffectsDir();
        fs::create_directories(elib);
        auto write_look = [&elib](const std::string& id,
                                  size_t desc_bytes)
        {
            nlohmann::ordered_json d;
            d["schema_version"] = studio::EFFECT_SCHEMA_VERSION;
            d["id"]   = id;
            d["name"] = id;
            d["description"] = std::string(desc_bytes, 'x');
            d["needs"] = "";
            d["layers"] = nlohmann::ordered_json::array({
                nlohmann::ordered_json::object(
                    {{ "primitive", "static" }}),
            });
            std::ofstream(elib / (id + ".effect.json"))
                << d.dump();
        };
        /* ~100 KiB descriptions ride the metadata AND the
           document_text (~200 KiB per entry) → ~3 per 768 KiB
           page → pages. */
        for(int i = 0; i < 6; ++i)
        {
            write_look("cat_fat_" + std::to_string(i),
                       100 * 1024);
        }
        /* One look whose doc AND whose metadata both exceed the
           budget — it degrades twice (document flag, then a
           bounded description) but must still emit a row: an
           empty page with next_offset == offset would stall
           the walk forever. */
        write_look("cat_huge", 900 * 1024);

        TestClient c;
        Welcome(c, *rig.server);
        std::set<std::string> seen;
        bool omitted = false;
        uint64_t off = 0, last = 0;
        for(int page = 0; page < 16; ++page)
        {
            const json r = WsCall(c, seq, json::object({
                { "verb", "catalog" }, { "kind", "effects" },
                { "offset", off },
            }));
            /* Every page fits the wire envelope — the reply
               itself is the bound that was missing. */
            CHECK(r.dump().size() < kMaxBodyBytes);
            CHECK(r.value("total", 0ull) == 7);
            /* No empty progress-free page: a truncated page
               must advance the offset or the walk stalls. */
            if(r.value("more", false))
            {
                CHECK(!r["entries"].empty());
                CHECK(r.value("next_offset", 0ull) > off);
            }
            for(const json& e : r["entries"])
            {
                seen.insert(e.value("id", ""));
                if(e.value("document_omitted", false))
                {
                    omitted = true;
                    CHECK(e.value("id", "") == "cat_huge");
                    CHECK(!e.contains("document_text"));
                }
            }
            if(!r.value("more", false))
            {
                break;
            }
            last = off;
            off = r.value("next_offset", off);
            CHECK(off > last);
        }
        /* Every look is reachable across the page walk. */
        for(int i = 0; i < 6; ++i)
        {
            CHECK(seen.count("cat_fat_" + std::to_string(i)) == 1);
        }
        CHECK(seen.count("cat_huge") == 1);
        CHECK(omitted);
        /* Session is alive — the catalog loop never tore it
           down (WsCall itself fails if no reply arrives). */
        WsCallErr(c, seq, json::object({
            { "verb", "catalog" }, { "kind", "bogus" },
        }), ErrCode::BadRequest);
    }

    /*---- export -> staged download; import inspect/commit ----*/
    {
        Rig& rig = *mainrig;
        TestClient c;
        Welcome(c, *rig.server);
        const json r = WsCall(c, seq, json::object({
            { "verb", "export" },
        }));
        const json st = WaitJob(c, seq, r["job_id"].get<uint64_t>());
        CHECK(st.value("state", "") == "succeeded");
        const std::string tid =
            st["result"].value("transfer_id", "");
        CHECK(!tid.empty());
        CHECK(st["result"].value("bytes", 0ull) > 0);
        CHECK(st["result"].value("sha256", "").size() == 64);

        std::string bundle;
        uint64_t off = 0; bool eof = false;
        for(int i = 0; i < 64 && !eof; ++i)
        {
            const json cr = WsCall(c, seq, json::object({
                { "verb", "transfer_chunk" },
                { "transfer_id", tid }, { "offset", off },
            }));
            std::vector<uint8_t> dec;
            CHECK(Base64Decode(cr.value("data", ""), dec,
                               200 * 1024));
            bundle.append((const char*)dec.data(), dec.size());
            off += dec.size();
            eof = cr.value("eof", false);
        }
        CHECK(eof);
        const json bj = json::parse(bundle, nullptr, false);
        CHECK(bj.is_object());
        /* Task 9: export packs the bundle directory into the
           wire `files` map so presets/assets travel with the
           workspace — decode studio.json for the hygiene check. */
        CHECK(bj.value("format", "") == "openrgb2-bundle-files");
        CHECK(bj.value("files", json()).is_object());
        const json sjf = bj["files"].value("studio.json", json());
        CHECK(sjf.value("encoding", "") == "utf8");
        const json sj = json::parse(sjf.value("data", ""),
                                    nullptr, false);
        CHECK(sj.is_object());
        /* export hygiene: the portable form strips verified
           ownership (SanitizeForExport) — the key is absent or
           false, never true */
        CHECK(sj["device_settings"]["fan"]["zones"]
              ["ring"].value("verified", false) == false);
        /* the type the workspace uses travels in the bundle */
        CHECK(bj["files"].contains(
            "presets/devices/test-fan.device.json"));

        /* inspect the exported bundle via a fresh upload */
        Rig rig2(g_tmp / "imported");
        rig2.Start();
        TestClient c2;
        Welcome(c2, *rig2.server);
        const std::string tok =
            Upload(c2, seq, "bundle", bundle);
        CHECK(!tok.empty());
        const json ri = WsCall(c2, seq, json::object({
            { "verb", "import_inspect" }, { "staged", tok },
        }));
        const json sti = WaitJob(c2, seq, ri["job_id"].get<uint64_t>());
        CHECK(sti.value("state", "") == "succeeded");
        CHECK(sti["result"].value("valid", false) == true);
        CHECK(sti["result"].value("conflicts", json()).is_array());

        const json rc = WsCall(c2, seq, json::object({
            { "verb", "import_commit" }, { "id", "imp1" },
            { "staged", tok },
        }));
        const json stc = WaitJob(c2, seq, rc["job_id"].get<uint64_t>());
        CHECK(stc.value("state", "") == "succeeded");
        CHECK(stc.value("committed", false));
        /* imports never auto-apply */
        CHECK(stc.value("applied", true) == false);
        const json g2 = WsCall(c2, seq, json::object(
            {{ "verb", "get" }}));
        CHECK(g2.value("id", "") == "imp1");

        /* reload re-reads the durable state — revision survives */
        const json rr = WsCall(c2, seq, json::object({
            { "verb", "reload" }, { "id", "imp1" },
        }));
        const json str_ = WaitJob(c2, seq, rr["job_id"].get<uint64_t>());
        CHECK(str_.value("state", "") == "succeeded");
    }

    /*---- N03: a finish-verified upload is a staged token, not
           an open transfer — the serial profile->workspace
           import queue stages MORE than the per-session live
           bound without ever answering transfer_limit --------*/
    {
        Rig rig(g_tmp / "n03seq");
        rig.Start();
        TestClient c;
        Welcome(c, *rig.server);

        /* The QA failure: two finished (staged) uploads pinned
           both live slots, so the third profile's
           transfer_begin answered "too many open transfers".
           Three sequential upload -> import_commit cycles must
           all land. */
        const std::string names[3] = {
            "ice-aurora", "qa-renamed", "qa-profile-20261001" };
        for(const std::string& nm : names)
        {
            const std::string tok =
                Upload(c, seq, "bundle", WorkspaceDoc(nm).dump(2));
            CHECK(!tok.empty());
            if(tok.empty())
            {
                break;
            }
            const json r = WsCall(c, seq, json::object({
                { "verb",   "import_commit" },
                { "id",     nm              },
                { "name",   nm              },
                { "staged", tok             },
            }));
            CHECK(r.value("accepted", false));
            const json st =
                WaitJob(c, seq, r["job_id"].get<uint64_t>());
            CHECK(st.value("state", "") == "succeeded");
            CHECK(st.value("committed", false));
        }
        /* all three workspaces landed; the last import is the
           adopted active one */
        const json ls = WsCall(c, seq, json::object(
            {{ "verb", "list" }}));
        {
            bool seen[3] = { false, false, false };
            for(const json& w :
                ls.value("workspaces", json::array()))
            {
                for(int i = 0; i < 3; ++i)
                {
                    if(w == names[i])
                    {
                        seen[i] = true;
                    }
                }
            }
            CHECK(seen[0] && seen[1] && seen[2]);
        }
        const json g = WsCall(c, seq, json::object(
            {{ "verb", "get" }}));
        CHECK(g.value("id", "") == "qa-profile-20261001");

        /* the document download the UI runs to adopt the new
           active workspace is a live transfer too — the
           consumed upload tokens must never block it */
        const json dl = WsCall(c, seq, json::object({
            { "verb", "transfer_begin" },
            { "direction", "download"  },
            { "kind",      "document"  },
            { "id",        names[2]    },
        }));
        CHECK(!dl.value("transfer_id", "").empty());
        if(!dl.value("transfer_id", "").empty())
        {
            WsCall(c, seq, json::object({
                { "verb",        "transfer_finish" },
                { "transfer_id", dl["transfer_id"] },
            }));
        }

        /* the bound still guards OPEN streams: one live upload
           + one live download + a third stream refuses */
        const std::string bytes = WorkspaceDoc("x").dump(2);
        const json o1 = WsCall(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "document" },
            { "length", (uint64_t)bytes.size() },
            { "sha256", Sha256Hex(bytes) },
        }));
        CHECK(!o1.value("transfer_id", "").empty());
        const json o2 = WsCall(c, seq, json::object({
            { "verb", "transfer_begin" },
            { "direction", "download"  },
            { "kind",      "document"  },
            { "id",        names[0]    },
        }));
        CHECK(!o2.value("transfer_id", "").empty());
        WsCallErr(c, seq, json::object({
            { "verb", "transfer_begin" }, { "direction", "upload" },
            { "kind", "document" }, { "length", 4 },
            { "sha256", Sha256Hex("1234") },
        }), ErrCode::BadRequest, "transfer_limit");
        /* release the two open streams before the next leg */
        WsCall(c, seq, json::object({
            { "verb",        "transfer_cancel"  },
            { "transfer_id", o1["transfer_id"]  },
        }));
        WsCall(c, seq, json::object({
            { "verb",        "transfer_cancel"  },
            { "transfer_id", o2["transfer_id"]  },
        }));

        /* a staged token stays consumable across a SECOND job
           of the same session — the inspect->confirm flow
           imports through one upload */
        const std::string tok =
            Upload(c, seq, "bundle", WorkspaceDoc("twice").dump(2));
        CHECK(!tok.empty());
        const json ri = WsCall(c, seq, json::object({
            { "verb", "import_inspect" }, { "staged", tok },
        }));
        const json sti =
            WaitJob(c, seq, ri["job_id"].get<uint64_t>());
        CHECK(sti.value("state", "") == "succeeded");
        const json rc = WsCall(c, seq, json::object({
            { "verb", "import_commit" }, { "id", "twice" },
            { "staged", tok },
        }));
        const json stc =
            WaitJob(c, seq, rc["job_id"].get<uint64_t>());
        CHECK(stc.value("state", "") == "succeeded");
    }

    /*---- Task 11: calibration_* session verbs ---------------*/
    {
        Rig rig(g_tmp / "cal");

        /* The engine session on injected fakes (the same
           shape calibration_session_test uses): one wired
           controller, a captured submit list, a fake lane
           flag. Wired -> no playback hold needed. */
        DeviceSnapshot snap;
        snap.key   = DeviceKey{ "ASUSTek: Aura MB", "",
                                "usb:1-4", "" };
        snap.name  = "Aura MB";
        snap.topology_generation = 3;
        snap.zones = { { "Header", 6 } };
        snap.modes = { "Direct" };
        snap.connection = ConnectionState::Connected;
        bool suppressed = false;
        std::vector<RgbFrame> submits;
        CalibrationSession::Deps cd;
        cd.snapshots =
            [&snap]
            { return std::vector<DeviceSnapshot>{ snap }; };
        cd.set_suppressed =
            [&suppressed](const DeviceKey&, bool s,
                          const std::string&)
            { suppressed = s; };
        cd.is_suppressed =
            [&suppressed](const DeviceKey&)
            { return suppressed; };
        cd.direct_submit =
            [&submits](const RgbFrame& f)
            {
                submits.push_back(f);
                return SubmitResult::Accept();
            };
        cd.changed = [&rig]
        {
            if(rig.svc)
            {
                rig.svc->EmitCalibrationStatus();
            }
        };
        CalibrationSession cal(cd);
        rig.edeps.calibration = &cal;
        rig.Start();
        /* Session-targeted status pushes ride EmitTo — the
           same sink preview frames use. */
        rig.svc->SetSessionEventSink(
            [&rig](uint64_t sid, const IpcEvent& ev,
                   const std::string& key)
            { rig.server->EmitTo(sid, ev, key); });

        TestClient c, other;
        Welcome(c, *rig.server);
        Welcome(other, *rig.server);

        /* Honest idle status before any session — owner:
           false, never a fabricated token. */
        const json st0 = WsCall(c, seq, json::object(
            {{ "verb", "calibration_status" }}));
        CHECK(st0.value("active", true) == false);
        CHECK(st0.value("owner", true) == false);
        CHECK(!st0.contains("token"));

        /* Malformed requests refuse with honest codes. */
        WsCallErr(c, seq, json::object(
            {{ "verb", "calibration_begin" }}),
            ErrCode::BadRequest);
        WsCallErr(c, seq, json::object({
            { "verb", "calibration_begin" },
            { "controller", json::object({{ "device", "x" }}) },
        }), ErrCode::BadRequest);          /* zone missing    */
        WsCallErr(c, seq, json::object({
            { "verb", "calibration_begin" },
            { "controller", json::object(
                {{ "device", "nope" }, { "location", "loc" }}) },
            { "zone", "Header" },
        }), ErrCode::Unavailable, "device_gone");
        WsCallErr(c, seq, json::object({
            { "verb", "calibration_begin" },
            { "controller", json::object(
                {{ "device", "ASUSTek: Aura MB" },
                 { "location", "usb:1-4" }}) },
            { "zone", "NoSuch" },
        }), ErrCode::BadRequest, "invalid_zone");

        /* Owner subscribes to the session-bound event. */
        c.SendMsg(MsgType::Subscribe, ++seq,
                  json::object(
                      {{ "events", json::array({"calibration"}) }}));
        Message sm;
        std::vector<json> evs;
        CHECK(RecvReply(c, seq, sm, &evs));
        /* The subscribe reply is followed by the kind's
           initial snapshot EVENT. */

        /* Begin: the pending reply carries the opaque token;
           the lane claim lands synchronously. */
        const json key_j = json::object(
            {{ "device",   "ASUSTek: Aura MB" },
             { "serial",   ""                 },
             { "location", "usb:1-4"          },
             { "zone",     ""                 }});
        const json b = WsCall(c, seq, json::object({
            { "verb",       "calibration_begin" },
            { "controller", key_j               },
            { "zone",       "Header"            },
        }), &evs);
        CHECK(b.value("pending", false));
        const std::string tok = b.value("token", "");
        CHECK(!tok.empty());
        CHECK(cal.Busy());
        CHECK(suppressed);

        /* Poll status until the worker activates. */
        bool active = false;
        for(int i = 0; i < 400 && !active; ++i)
        {
            const json s = WsCall(c, seq, json::object(
                {{ "verb", "calibration_status" }}), &evs);
            active = s.value("active", false);
            if(active)
            {
                CHECK(s.value("led_count", 0) == 6);
                CHECK(s.value("zone", "") == "Header");
                CHECK(s.value("token", "") == tok);
            }
            else
            {
                std::this_thread::sleep_for(kIpcPollPace);
            }
        }
        CHECK(active);

        /* Show: wrong session, wrong token, and out-of-range
           all refuse — and write NOTHING to the hardware. */
        WsCallErr(other, seq, json::object({
            { "verb", "calibration_show" },
            { "token", tok }, { "led", 0 },
        }), ErrCode::Unavailable);
        WsCallErr(c, seq, json::object({
            { "verb", "calibration_show" },
            { "token", "bogus" }, { "led", 0 },
        }), ErrCode::Unavailable);
        WsCallErr(c, seq, json::object({
            { "verb", "calibration_show" },
            { "token", tok }, { "led", 6 },
        }), ErrCode::Unavailable, "out_of_range");
        /* Audit I-13: a 64-bit led must not narrow into range —
           2^32 + 2 truncated to int is 2, a valid LED; -2^32 + 1
           truncates to 1. Both are out of range, not a show. */
        WsCallErr(c, seq, json::object({
            { "verb", "calibration_show" },
            { "token", tok }, { "led", 4294967298ll },
        }), ErrCode::Unavailable, "out_of_range");
        WsCallErr(c, seq, json::object({
            { "verb", "calibration_show" },
            { "token", tok }, { "led", -4294967295ll },
        }), ErrCode::Unavailable, "out_of_range");
        const size_t writes = submits.size();
        std::this_thread::sleep_for(
            std::chrono::milliseconds(30));
        CHECK(submits.size() == writes);

        /* A valid show returns the status body; last_shown
           lands on the worker asynchronously. */
        const json sh = WsCall(c, seq, json::object({
            { "verb", "calibration_show" },
            { "token", tok }, { "led", 2 },
        }), &evs);
        CHECK(sh.value("active", false));
        bool shown = false;
        for(int i = 0; i < 400 && !shown; ++i)
        {
            const json s = WsCall(c, seq, json::object(
                {{ "verb", "calibration_status" }}), &evs);
            shown = s.value("last_shown", -2) == 2;
            if(!shown)
            {
                std::this_thread::sleep_for(kIpcPollPace);
            }
        }
        CHECK(shown);

        /* A non-owner sees owner:true and NO token — the
           lease material never leaves the owning session. */
        const json st_o = WsCall(other, seq, json::object(
            {{ "verb", "calibration_status" }}));
        CHECK(st_o.value("owner", false));
        CHECK(!st_o.contains("token"));

        /* The second client cannot begin while the session
           is held. */
        WsCallErr(other, seq, json::object({
            { "verb", "calibration_begin" },
            { "controller", key_j }, { "zone", "Header" },
        }), ErrCode::Unavailable, "busy");

        /* A "calibration" status EVENT reached the subscribed
           owner (begin/activate/show pushes). */
        bool ev_seen = false;
        for(const json& e : evs)
        {
            if(e.value("kind", "") == "calibration")
            {
                ev_seen = true;
            }
        }
        CHECK(ev_seen);

        /* End: claims release asynchronously; idempotent. */
        const json en = WsCall(c, seq, json::object({
            { "verb", "calibration_end" }, { "token", tok },
        }), &evs);
        CHECK(en.contains("active"));
        for(int i = 0; i < 400 && cal.Busy(); ++i)
        {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(2));
        }
        CHECK(!cal.Busy());
        CHECK(!suppressed);

        /* Disconnect mid-session ends the lease — the dead
           client's session teardown reaches EndForSession. */
        {
            TestClient dead;
            Welcome(dead, *rig.server);
            const json b2 = WsCall(dead, seq, json::object({
                { "verb",       "calibration_begin" },
                { "controller", key_j               },
                { "zone",       "Header"            },
            }));
            CHECK(b2.value("pending", false));
            CHECK(cal.Busy());
            dead.CloseInbound();
            for(int i = 0; i < 1000 && cal.Busy(); ++i)
            {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(2));
            }
            CHECK(!cal.Busy());
            CHECK(!suppressed);
        }
    }

    std::printf("\n%d checks, %d failures\n", checks, failures);
    std::error_code ec;
    fs::remove_all(g_tmp, ec);
    delete mainrig;
    return failures == 0 ? 0 : 1;
}

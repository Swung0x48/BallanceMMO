#pragma once

// The simulation thread (design section 8.3): owns every physics_world, takes
// commands from the network thread through a queue, paces each running
// session with a tick_scheduler and hands snapshots back through callbacks.
//
// Thread model: every public method is thread-safe and returns immediately;
// the callbacks run on the simulation thread and must not block (the server
// sends the snapshot straight through GameNetworkingSockets, which is
// thread-safe).  Worlds are created on the simulation thread too, so a boot
// (about ten seconds) stalls the other sessions for that long; M3 runs one
// physics room at a time.

#include <atomic>
#include <session/resync_state_codec.hpp>
#include <session/start_handshake.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <entity/session.hpp>
#include <session/input_relay.hpp>
#include <session/journal.hpp>
#include <session/lateness.hpp>
#include <session/lead.hpp>
#include <session/lifecycle.hpp>
#include <session/session_clock.hpp>
#include <session/timeline.hpp>
#include <session/trafo_input.hpp>

#include "physics_world.hpp"
#include "stall_policy.hpp"
#include "world_watch.hpp"

namespace bmmo::sim {
    struct runner_config {
        bool trace = false;                 // world_options::trace
        std::filesystem::path game_root;
        uint32_t input_delay = 6;           // floor; each session sizes its own from ping
        uint32_t snapshot_interval = 2;
        uint32_t full_snapshot_interval = bmmo::session::TICK_RATE;
        int seed = 1;
        // Every clock read of the runner that decides something (step K1); null:
        // the real clock.  The step-cost timers read the real clock themselves.
        bmmo::session::session_clock* clock = nullptr;
        // The session black box (design 9.15): every input the world consumed
        // goes to <journal_dir>/session_<id>_level<N>_<UTC>.bmjs, so a bug that
        // only happens in a live room can be replayed offline bit for bit.
        // Empty = record nothing.
        std::filesystem::path journal_dir;
        uint64_t journal_max_bytes = 256ull << 20;   // per session file; 0 = no limit
        // Step SIO (session I/O off the tick thread): a new strand of the
        // server's I/O pool for one journal (session/io_pool.hpp); the
        // runner thread only appends the records, the strand writes them and
        // flushes as journal_flush says (step IOF; config.yml
        // session_io.journal, batch by default).  Empty: the journal is
        // written on the runner thread with its old flush points.
        std::function<bmmo::session::io_poster()> io_strand;
        bmmo::session::io_flush journal_flush = bmmo::session::io_flush::batch;
        uint32_t journal_checkpoint_ticks = 10 * bmmo::session::TICK_RATE;     // full body checkpoint cadence; 0 = none
        // Late-player design 2.6: the session stops waiting for one player at
        // that player's patience instead of the deadline, with the streak
        // waiver.  Off, the step test and the sleep are exactly what they were
        // before patience existed.  Stays off in deployments until the lead
        // adjustment (plan step 11) can lift a player patience cuts off.
        bool patience = false;
        bool arrival_trace = false;
        // Late-player design 2.2-2.3, plan step 10: a lateness decision for a
        // client that declared CAP_LEAD becomes a SessionLead (on_lead), a
        // raise resets that player's input buffer over [N, E), and an
        // acknowledged delta moves its offset.  Without CAP_LEAD the decision
        // is logged and nothing is sent.  Off, the runner does exactly what it
        // did before: the decisions are observed and logged, nothing else.
        bool lead_adjust = false;
        // Protocol 37 (session/input_relay.hpp, the hints): on_inputs also
        // gets every member's frames queued past the tick just stepped.
        bool input_hints = false;
        // Fork detection 15.3 (step FD3a): physics.fork_heal with snapshots
        // off (snapshot_interval >= 255).  Nothing reads it yet (FD3b's heal).
        bool fork_heal = false;
        // FULL step SAXH (protocol 24, session/start_handshake.hpp): the
        // members present at the start confirm one scheduled start instant
        // first, so a session does not start ticking when its last member is
        // ready but when start_at names that instant (and every member is
        // ready).  Off (the SimTool, the tests): the start on the last ready
        // member, as before.
        bool scheduled_start = false;
        bmmo::session::test_clock_skew test_clock_skew;
        // (The lifecycle barrier is gone, plan step 20: a tick whose input
        // shows a ball the world does not have is stepped without it, and
        // the S4 line says so - session/lifecycle.hpp, bodiless_tracker.)
    };

    // One lifecycle event the runner accepted (late-player design 3.1), for
    // the server to relay.  `applied` = max(origin, the session's next tick
    // at acceptance): the tick the world applies it at and every receiver
    // must too.  A superseded birth is never applied; it is handed over for
    // its owner's SUPERSEDED echo only.  `token` is the server's handle on
    // the message it submitted (0 = produced by the runner itself: the
    // leaver's Unphysicalize, or a server-stamped Trafo reset), and `intake`
    // when submit_event was called, for the S5 intake-to-send line.
    struct accepted_event {
        uint32_t session = 0;
        uint32_t player = 0;
        uint32_t origin = 0;
        uint32_t applied = 0;
        bmmo::session::event_type type = bmmo::session::event_type::Physicalize;
        bool superseded = false;
        // Protocol 11 (trafo-replication design 2.2): a Trafo event's
        // payload, for the events the runner makes itself (token 0: the
        // reset before a re-explosion, the deadline's, a leaver's final
        // ones - TRAFO_SERVER, origin = applied); a submitted one keeps the
        // message the server parked.  `rejected`: refused at acceptance (the
        // world option is off), REJECTED to its owner only, never applied.
        uint8_t ball_type = 0, flags = 0;
        float position[3] = {};
        // Protocol 39: the join order of (player, life) in the world - the
        // explosion seed's member term the server relays (255: none).
        uint8_t join_order = 255;
        bool rejected = false;
        // Not accepted at all: the session or the player was gone when the
        // event reached the runner.  Nothing is sent; the server only lets go
        // of the message it parked under `token`.
        bool dropped = false;
        uint64_t token = 0;
        std::chrono::steady_clock::time_point intake{};
        // Protocol 18 (world-agreement-gaps-design.md 2.7, step M1): the
        // life of `player` the event belongs to - the one the runner held
        // when it accepted it (a leaver's Unphysicalize and final resets:
        // the leaving life's).  The server relays it in the message.
        uint16_t life = 0;
        // Step F3 (the lifecycle-event arrival margin, LCM; diagnostic only,
        // the S5 log line): for a member's event taken by submit_event,
        // `margin` = origin - the session's next tick when the runner took
        // it (>= 0: in time; < 0: re-stamped that much late), and `slack` =
        // (deadline(origin) - arrival) in ticks, the input meter's measure
        // (lateness.hpp) applied to the event's stamp.  `timed` false: not
        // measured (the server's own events, a dropped one, a stamp before
        // the scheduler's first tick).
        bool timed = false;
        int32_t margin = 0;
        double slack = 0.0;
    };

    // Step M1 (world-agreement-gaps-design.md 2.7): a life of a player
    // entered or left the runner's world.  `tick`: an add's J (the tick of
    // its PLAYER record, world->tick_index() at the add), a removal's R
    // (finish_leave's).  `join_order` the life's, read before the runner
    // forgets it.  `in_world`: false for a life whose add never reached the
    // world (a failed add, or a deferred rejoin cancelled by a second
    // leave) - no member was told of it, the server only lets go of its
    // join order.
    struct member_change {
        uint32_t session = 0;
        uint32_t player = 0;
        uint16_t life = 0;
        uint8_t join_order = 0;
        uint32_t tick = 0;
        bool in_world = true;
    };

    // One SessionLead for the server to send (late-player design 2.2).
    struct lead_notice {
        uint32_t session = 0;
        uint32_t player = 0;
        uint32_t id = 0;                 // the meter's decision id: the message's seq
        int k = 0;                       // the delta
        uint32_t held_from = 0, effective = 0;
        bmmo::session::input_frame held{};
        uint32_t held_source = bmmo::session::INPUT_SOURCE_DEFAULT;
        uint32_t epoch = 0;              // the base of the assignment it was decided under
    };

    struct session_snapshot {
        uint32_t session = 0;
        uint32_t tick = 0;
        bool full = false;
        bool body_set = false;   // full only because the body set changed (snapshot_cadence 3)
        std::vector<bmmo::session::body_state> bodies;
        // per player: the last tick whose input was actually applied
        std::vector<std::pair<uint32_t, uint32_t>> acked_inputs;
    };

    // The resync state of tick base - 1 for one player (resync design 2.3,
    // step A3; physics_world::resync_state), emitted by the simulation thread
    // after the step of that tick, for the server to send to that member
    // alone.  `emit_us`: what capturing it cost the step.
    struct resync_state_out {
        uint32_t session = 0, player = 0, tick = 0, base = 0;
        // Step FD3b: a fork heal's state of X (`tick`), applied in place
        // (session_resync_state_msg::FLAG_IN_PLACE), and its episode.
        uint8_t flags = 0;
        uint32_t episode = 0;
        physics_world::resync_state state;   // the sections, raw (the log line's sizes)
        uint64_t emit_us = 0;
        // Protocol 34: the body as one zstd frame (session_resync_state_msg),
        // plain or against the body last sent this player (ref_kind 1).
        uint8_t ref_kind = 0;
        uint32_t ref_tick = 0, ref_check = 0, raw_size = 0;
        std::vector<uint8_t> frame;
        uint64_t encode_us = 0;
    };

    // Outcome of a world boot.  On success anchor_hash/surfaces are what
    // SessionReady must match and spawn_* is the level's retail spawn pose.
    struct world_ready_info {
        uint32_t session = 0;
        bool ok = false;
        // The instant the boot ended (the runner's clock, read at the end of
        // the boot): the start barrier counts from it.  The runner's logical
        // instant cannot: the boot blocks the runner, so it is still the boot
        // request's, and the passes queued meanwhile carry their own earlier
        // stamps.
        std::chrono::steady_clock::time_point ready_at{};
        uint64_t anchor_hash = 0, anchor_surfaces = 0;
        float spawn_position[3] = {};
        float spawn_rotation[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        // Every resetpoint of the level (physics_world::resetpoints): a
        // respawn after a checkpoint is at one of the later ones.
        std::vector<VxVector> resetpoints;
        // The level's Physicalize_GameBall rows: the reference the event
        // validation compares a reported ball recipe with (design 9.4).
        std::vector<physics_world::ball_row> ball_rows;
        // Every P_Trafo_* of the level (a world with trafo inputs): what a
        // client's Trafo explosion is validated against (protocol 11,
        // session/trafo_input.hpp trafo_validate).
        std::vector<bmmo::session::trafo_point> trafo_points;
        // The world's placement signature at its anchor (protocol 12, sector
        // placement design 2.4): what a SessionReady with CAP_PLACEMENT must
        // carry, late joiners included.
        uint64_t anchor_placement = 0;
        // Protocol 16 (world-agreement-gaps-design.md 2.3, 5; step G3): the
        // world's mechanism-class probe signature, what a SessionReady's
        // anchor_probes must carry (every session, since step UOFF).
        uint64_t anchor_probes = 0;
        std::string error;
    };

    // Start barrier (design 8.3; the value is session/start_handshake.hpp's,
    // which the client's anchor hold is checked against).  The server checks
    // the deadline from its own main loop rather than from a tick: a session
    // whose members never answered has no ticks at all.
    inline constexpr std::chrono::seconds kStartBarrierTimeout = bmmo::session::kStartBarrierTimeout;

    // A stalled member: sim/stall_policy.hpp (3 s keys released, 20 s out).

    struct session_callbacks {
        std::function<void(const world_ready_info&)> on_world_ready;
        // Runner thread (protocol 32, step SPL): a boot phase of a session's
        // world has begun (before its on_world_ready).
        std::function<void(uint32_t session, bmmo::session::boot_phase phase)> on_boot_progress;
        std::function<void(const session_snapshot&)> on_snapshot;
        // Simulation thread (step A3): a requested resync state, after the
        // step of its tick; and a request whose base - 1 the world had
        // already stepped when the command ran (the server answers the
        // member again with a newer base).
        std::function<void(const resync_state_out&)> on_resync_state;
        std::function<void(uint32_t session, uint32_t player, uint32_t base)> on_resync_base_missed;
        // Every simulated tick, a solo session's too: the input frame the
        // world applied for each player, fresh or substituted, and for a
        // substitute the tick it came from.  The server relays them to the
        // other members so clients predict remote balls with the same input
        // (design 9.1), and the substituted ones back to their owner
        // (late-player design 1.2), whose client is otherwise never told.
        // `queued` (protocol 37, runner_config::input_hints; empty when off):
        // per member, what its frames already here hold for the ticks after
        // `tick`, judged by arrival against the step instant like the take.
        std::function<void(uint32_t session, uint32_t tick,
                           const std::vector<bmmo::session::applied_input>& applied,
                           std::vector<bmmo::session::hint_entry> queued)> on_inputs;
        // Simulation thread: a lead decision to send (runner_config::lead_adjust,
        // a client that declared CAP_LEAD).  The server sends it reliably with
        // repeats until the client acknowledges it (acknowledge_lead).
        std::function<void(const lead_notice&)> on_lead;
        // Simulation thread, from the command that accepted the event: every
        // accepted lifecycle event, re-stamped (late-player design 3.1).  The
        // server relays it from here to every member, the owner included.
        std::function<void(const accepted_event&)> on_event_accepted;
        // Step M1 (world-agreement-gaps-design.md 2.7), simulation thread:
        // the end of every add that reached the world (a posted add, or a
        // rejoin deferred to its old life's removal); an add the world
        // refused (`error`); the end of every finish_leave of a life the
        // world held, and a life dropped before it got there (in_world
        // false).  The server sends SessionMember from the first and the
        // last, a late joiner's SessionStart from the first.
        std::function<void(const member_change&)> on_player_added;
        std::function<void(const member_change&, const std::string& error)> on_player_add_failed;
        std::function<void(const member_change&)> on_player_removed;
        // Fork detection step FD1, simulation thread: a SessionWorldFork to
        // send (`send`, to `player`) and/or a world-check log line to print
        // at the default level (sim/world_watch.hpp).
        std::function<void(uint32_t session, const world_watch::notice&)> on_world_fork;
        // Step FD3b, simulation thread: the fallback heal's re-assign of
        // `player` (world_watch's sink.reassign): the base, or 0 when 7.2's
        // guard holds it back.
        std::function<uint32_t(uint32_t session, uint32_t player, uint32_t episode, uint32_t last_full, bool guard)>
                on_fork_reassign;
        // A tick failed or the world died; the server ends the session.
        std::function<void(uint32_t session, const std::string& reason)> on_failed;
        // Step K4b: the runner needs the handover mark (session_runner::mark)
        // past an instant it is due to step at and asks the network thread
        // for a receive pass now.  Empty (the tests, the SimTool): no network
        // thread feeds the runner, and its own clock is the mark.
        std::function<void()> request_poll;
        std::function<void(const std::string&)> log;
        // Step SLQ: an internal failure's line (a journal, a boot, an add, an
        // event or a tick that failed); log when unset (the tests, SimTool).
        std::function<void(const std::string&)> warn;
    };

    class session_runner {
    public:
        session_runner(runner_config config, session_callbacks callbacks);
        ~session_runner();
        session_runner(const session_runner&) = delete;
        session_runner& operator=(const session_runner&) = delete;

        // Step K4b (the user's rule, 2026-11-05: the server's results never
        // depend on how its threads overlap).  Every command carries a stamp
        // on the session clock - the receive time of the input it came from -
        // and the runner applies the commands in stamp order on a logical
        // timeline, between its ticks' step instants: what a step takes and
        // the tick a command counts for follow from the stamps alone, never
        // from when the runner thread got to them.  The network thread holds
        // an input_stamp while it handles a message, a status change or a
        // pass's timers; a post with none (the console, the tests) is stamped
        // when it is posted.
        class input_stamp {
        public:
            explicit input_stamp(std::chrono::steady_clock::time_point at);
            ~input_stamp();
            input_stamp(const input_stamp&) = delete;
            input_stamp& operator=(const input_stamp&) = delete;

        private:
            std::optional<std::chrono::steady_clock::time_point> outer_;
        };
        // The handover mark: every command stamped at or before `at` has been
        // posted (the network thread, after each receive pass).
        void mark(std::chrono::steady_clock::time_point at);
        // Step K4b-iii: the server's handlers run on the runner thread, inside
        // stamped commands; there a post runs right after the command (at the
        // same logical instant, as a post from the network thread used to run
        // after its handler) and logical_now() is the instant they act at.
        bool on_thread() const { return std::this_thread::get_id() == thread_.get_id(); }
        // An input of the server's own (its handlers, step K4b-iii), applied in
        // stamp order with the ticks like every runner command.
        void post_input(std::function<void()> handle) { post(std::move(handle)); }
        std::chrono::steady_clock::time_point logical_now() const { return logical_; }
        // Step K4b-ii (a server replay's end): returns once every command and
        // every step up to `at` is done.
        void settle(std::chrono::steady_clock::time_point at);

        // Boots a world for the level; on_world_ready follows.  Each player is
        // paired with its join order (design 9.10): the world's per-player
        // slot and the spawn direction table both key off it.
        // `input_delay` is this session's, sized by the caller from the
        // members' round trips; 0 falls back to the runner's configured floor.
        // `spawn_impulse` is this session's kick speed in metres per second -
        // the same number session_start_msg carries to every member, so the
        // world is built with what the clients were told.  The runner has no
        // copy of its own: there is nowhere else for the world to get it.
        // `start_base` is the tick number the members present at the start are
        // numbered from (server.cpp start_tick_base, sim/late_tick.hpp): the
        // world's FIRST simulated tick carries it, so the world and every
        // member take their first step from their anchor under one number
        // (design 9.25 phase alignment).  0 keeps the old numbering from tick
        // 0.  It is passed here rather than set later because everything a
        // session derives from tick_index() - the input buffers, the journal
        // header, the cross-thread views - is fixed at the world's boot.
        // `note` goes into the journal as `start: <note>` (the room and its
        // members: what a human needs to recognise the recording later) and
        // `names` are the players' display names, parallel to `players` -
        // either the same length or empty.
        // `sector_lead` is the session's (SessionStart's): the lead the
        // trafo deadline is queued within (trafo-replication design 2.2).
        // `map_file` (step CMAP): the custom map the world loads into `level`'s slot, empty for the slot's own file.
        // `world_options` the session's session::WORLD_* bits (SessionStart
        // carries the same), fixed for the session's life: the world is
        // built with them and the journal's header records them.
        void create_session(uint32_t session, int level, const std::vector<std::pair<uint32_t, uint8_t>>& players,
                            uint32_t input_delay, uint32_t start_base, float spawn_impulse,
                            const std::string& note = {}, std::vector<std::string> names = {},
                            uint32_t sector_lead = 0, uint32_t world_options = 0, uint8_t mechanism_slots = 0,
                            std::filesystem::path map_file = {}, uint64_t journal_utc_ms = 0);
        // `reason` goes into the journal as `end: <reason>` before it closes.
        void destroy_session(uint32_t session, const std::string& reason = {});
        // `name` is the player's display name for the journal's PLAYER record.
        // `life` (step M1): which of the player's lives in this session this
        // add starts - the server numbers them (its count of adds of the id,
        // from 1; the members present at create_session are life 1), so the
        // SessionStart it sends before the add can already list it.  An add
        // of a player whose old life is still leaving waits for that life's
        // removal and runs right after it, at the same tick (J-f): no event
        // of the old life is erased.
        void add_player(uint32_t session, uint32_t player, uint8_t join_order, uint16_t life,
                        const std::string& name = {});
        // A player that leaves with a ball gets its Unphysicalize from here
        // (late-player design 3.2), at the runner's own tick, through
        // on_event_accepted (token 0).  One with events accepted and relayed
        // but not applied yet stays in the world until they and that
        // Unphysicalize are applied (session_state::leaving).
        void remove_player(uint32_t session, uint32_t player);
        // The player anchored at first_tick; ticking starts when every player
        // of a not-yet-running session is ready.  A late join or a resync calls
        // this again on a running session with the base the server assigned:
        // input_buffer::reset() keeps the frames already queued at or after it
        // and never moves the cursor back, so the client's first batch after
        // the re-anchor is not lost and the last frame applied stays the
        // fallback for the ticks in between.
        // Samples restart; the baseline and acknowledged offset survive.
        void player_ready(uint32_t session, uint32_t player, uint32_t first_tick, uint32_t assigned_lead);
        void player_start_settled(uint32_t session, uint32_t player, uint32_t epoch);
        // FULL step SAXH (runner_config::scheduled_start): the start handshake
        // is through - the session's schedule starts at `origin` (its tick 0
        // is due there, the start base start_base periods later, exactly as
        // when start_ticking took the moment of the last ready member), as
        // soon as every member is ready.
        void start_at(uint32_t session, std::chrono::steady_clock::time_point origin);
        // Late-player design 2.2, 2.5: what the player's SessionReady
        // declared (session::CAP_*) and the lead of its first assignment (the
        // start base, or a late joiner's lead), against which the total lead
        // cap is measured.  Called once per player, before its first
        // player_ready; a resync keeps both.
        void set_player_lead(uint32_t session, uint32_t player, uint32_t caps, uint32_t assigned_lead);
        // The player's current round trip (the connection's ping, not the
        // peak), which E is sized with (design 2.3).  The server posts it
        // once a second, with lead_adjust on only.
        void set_player_rtt(uint32_t session, uint32_t player, uint32_t rtt_ms);
        // Fork detection step FD1 (sim/world_watch.hpp): what the member's
        // SessionReady declared (posted before its first player_ready, every
        // deployment), and one of its SessionWorldReports.  Report only: no
        // world, schedule or snapshot reads either.
        void world_check_member(uint32_t session, uint32_t player, uint32_t caps, const std::string& name);
        void world_report(uint32_t session, world_report_in report);
        // The player's client acknowledged SessionLead `id`, having applied
        // `applied` ticks of it.  An ack of anything but the outstanding
        // decision is ignored.
        void acknowledge_lead(uint32_t session, uint32_t player, uint32_t id, int applied);
        // `arrival` is when the datagram reached the server, taken on the
        // network thread: the command runs on the simulation thread later, and
        // the lateness meter (design 2.1) measures the path and the client's
        // schedule, not this queue.
        void submit_input(uint32_t session, uint32_t player, uint32_t first_tick,
                          std::vector<bmmo::session::input_frame> frames,
                          std::chrono::steady_clock::time_point arrival);
        // Events due in the same tick are applied in the members' JOIN ORDER,
        // never in arrival order: the order is part of the determinism
        // contract (design 9.15), because it is the only one a client can
        // reproduce offline - its own journal cannot know which of two players
        // reached the server first, but every member knows every join order.
        // Within one player, by ORIGIN (`tick`, the stamp), then type rank.
        // The event is accepted on the simulation thread and re-stamped there
        // (late-player design 3.1): it is applied at max(tick, the session's
        // next tick), and on_event_accepted hands it back with `token`.
        void submit_event(uint32_t session, uint32_t player, uint32_t tick, lifecycle_event event,
                          uint64_t token = 0);
        void request_full_snapshot(uint32_t session);
        // Step A3 (resync design 2.3): the state of tick base - 1 for
        // `player`, emitted after that tick's step (on_resync_state).  A
        // newer request for the same player replaces it.  When the world has
        // stepped base - 1 already by the time the command runs (the base is
        // computed on the network thread from the published tick), nothing is
        // emitted and on_resync_base_missed says so.
        // `claim`: the state the member's SessionResync says it decoded last
        // (protocol 34); the state is coded against it when it is the one
        // this runner sent that member last, plain otherwise.
        // `last_full` / `counted_through` / `why` (step JNL): the server's
        // view of the request (the last full snapshot the member had, the
        // newest tick its old epoch's held_total counted, and what asked:
        // "resync", "start", "again" or "join" - a string literal), for the
        // journal's resync_request record.
        void request_resync_state(uint32_t session, uint32_t player, uint32_t base,
                                  bmmo::session::resync_ref_id claim = {}, uint32_t last_full = 0,
                                  uint32_t counted_through = 0, const char* why = "join", std::string reason = {});
        // Diagnostics through `out` (from the runner's thread; the log
        // callback when unset): the server's sessions command.
        void describe(uint32_t session, std::function<void(const std::string&)> out = {});
        // A NOTE record in the session's journal at the tick it will simulate
        // next (from any thread; posted).  Step G5: the first BodyRevived a
        // member sent, dropped (the union, always on since step UOFF).
        void journal_note(uint32_t session, const std::string& text);
        // Step JNL: a CLOCK record (a clock or link kind) of the session at
        // the tick the runner simulates next: written now on the runner's
        // thread (a callback's - s5: a clock site's value at a point a
        // capture replays), posted like journal_note from another thread
        // (its tick then set by thread timing - which is why no logical kind
        // comes this way).
        void journal_clock(uint32_t session, bmmo::session::stat_kind kind,
                           std::vector<bmmo::session::journal_stat_value> values);

        // Readable from any thread: the tick the session will simulate next
        // (0 when unknown) and whether it is ticking.
        uint32_t current_tick(uint32_t session) const;
        bool running(uint32_t session) const;
        // Step RL1: the base of a re-anchor (a resync, a late join) taken
        // from the session's fixed deadline schedule - the tick it names for
        // now, plus lead (sim/late_tick.hpp reanchor_tick_on_schedule; signed
        // before the schedule's start, step RL1b), so deadline(base) - now is
        // lead + input_delay periods whatever the server's pace - floored at
        // current_tick + 2 (+ 3 when `resync_state` is false: a member
        // without CAP_RESYNC_STATE has no base-missed re-answer) so it is
        // never in the runner's past.  A session not yet started (no
        // schedule; unreachable from the server, which re-anchors only a
        // running session): current_tick + lead, the rule it replaced.
        // Step DX9: logs one line with the rule's parts (the time from the
        // schedule's start, the signed schedule tick, the floor, the base),
        // naming `who` (the member and the path) when given.
        uint32_t reanchor_tick(uint32_t session, uint32_t lead, bool resync_state, const std::string& who = "", uint32_t* assigned_lead = nullptr) const;
        // Step FD3a (fork detection 15.3): the same base with no log line, so
        // a caller can read it before it decides (FD3b's RSO guard).
        uint32_t reanchor_base(uint32_t session, uint32_t lead, bool resync_state, uint32_t* assigned_lead = nullptr) const;
        // Step M1 (J4): the largest removal tick of the session's leaving
        // lives, 0 when none.  A late joiner's base is not before it, so a
        // life the joiner is never told of has ended in the server's world
        // by its first tick.  A view value, like current_tick.
        uint32_t leaving_horizon(uint32_t session) const;
        size_t session_count() const;
        // The session's journal file, empty when it is not recording.
        std::string journal_path(uint32_t session) const;

    private:
        struct pending_event {
            uint32_t player;
            // The tick the sender stamped it for, which every side orders
            // and guards a player's events by (late-player design 3.1).
            uint32_t origin;
            // max(origin, the session's next tick at acceptance): the tick
            // the world applies it at.  Never behind the session.
            uint32_t applied;
            lifecycle_event event;
            // When submit_event was called: only to tell, for the S1
            // patience line, an event patience made late from one that was
            // late anyway.
            std::chrono::steady_clock::time_point arrival{};
            // Step TRL (review 3): a Trafo event's life as the runner decided
            // it (trafo_decision::life; 0 for every other type).  The world
            // runs it on the set of the id's newest life (physics_world::
            // apply_trafo: the EVENT record carries no life, so a replay
            // could not route by this); the apply checks the two agree.
            uint16_t life = 0;
        };
        struct session_state {
            uint32_t id = 0;
            int level = 0;
            std::unique_ptr<physics_world> world;
            std::set<uint32_t> players;
            // Join order per player: the rank step() sorts a tick's due events
            // by (the world keeps its own copy, but only for players it could
            // add, and the order is needed for every member).
            std::map<uint32_t, uint8_t> join_orders;
            std::set<uint32_t> ready;
            std::map<uint32_t, bmmo::session::input_buffer> inputs;
            struct arrival_entry {
                bmmo::session::arrival_ring ring;
                bmmo::session::lateness_baseline baseline;
                int lead = 0;
                bool waived = false;
                bool sampled = false;
                uint32_t newest = 0;
                std::vector<double> n, slack;
            };
            std::map<uint32_t, arrival_entry> arrivals;
            struct quorum_tick {
                uint32_t tick = 0;
                std::vector<bmmo::session::quorum_member> members;
            };
            std::deque<quorum_tick> quorum_history;
            uint64_t quorum_ticks = 0, quorum_member_ticks = 0, quorum_last = 0, quorum_wide = 0, quorum_waived = 0;
            // Step K4b-ii: the journal header's utc_ms, read by the caller of
            // create_session (0: by the runner when it opens the journal).
            uint64_t journal_utc_ms = 0;
            // Diagnostics (step K4b): `arrival_queue` the real time from a
            // frame's arrival to the runner thread applying it (ticks);
            // `step_lag_ms` the real time a step ran after its step instant;
            // `after_deadline_ms` the fresh frames a step took that arrived
            // after the tick's deadline (the grace's).
            std::vector<double> quorum_gap, arrival_queue, step_lag_ms, after_deadline_ms;
            struct lateness_entry {
                bmmo::session::relative_meter meter;
            };
            std::map<uint32_t, lateness_entry> lateness;
            // Late-player design 2.6, behind runner_config::patience: each
            // player's streak waiver and what patience cost it.  Keyed like
            // `inputs` (not `lateness`), so a member added but not ready yet
            // can be waived too.  `cut` holds the ticks stepped early without
            // the player's frame (true = it was waived, false = past its
            // patience) until their deadline passes; a frame that arrives for
            // one of them before its deadline is one the deadline would have
            // taken, which is what the S1 patience line reports.  Members not
            // ready yet are left out of the cut counts: their ticks were never
            // going to get a frame, so they are not lateness.
            //
            // `late_events` counts this player's lifecycle and Sector events
            // that patience made late at the server: applied after their
            // stamp tick, which was stepped early with a member unsettled,
            // although they arrived before that tick's deadline.  The server
            // applies a late event at the current tick and the clients at the
            // stamp - the silent divergence of design 0 that only the re-stamp
            // (plan step 16) removes - so the flag-on arms must read it.
            struct patience_entry {
                bmmo::session::patience_waiver waiver;
                std::deque<std::pair<uint32_t, bool>> cut;
                uint64_t cut_patience = 0, cut_waiver = 0;       // ticks substituted by an early step
                uint64_t cut_last = 0, cut_wide = 0;
                const char* timer = "none";
                uint64_t taken_patience = 0, taken_waiver = 0;   // of those, frames that beat the deadline
                uint64_t late_events = 0;
            };
            std::map<uint32_t, patience_entry> patience;
            // Late-player design 2.2-2.3, behind runner_config::lead_adjust:
            // each player's caps, assigned lead, round trip, newest uplink
            // tick, Sector margin and the decision outstanding.  Kept apart
            // from `lateness`, whose presence patience reads as "assigned".
            std::map<uint32_t, bmmo::session::lead_player> leads;
            uint64_t early_steps = 0;   // ticks stepped before the deadline with a member unsettled
            // Wall time of each step() since the last "step time" line (step
            // T3's H6: the server's tick cost against its 15.15 ms budget).
            std::vector<uint32_t> step_us;
            // The last such ticks, for the late-event attribution above.
            std::deque<uint32_t> early_ticks;
            std::map<uint32_t, uint32_t> acked;
            // Step GAP (protocol 44): each member's ball after every tick,
            // the last kMaxOwnPath of them (NaN without a body); own_first is
            // the tick of the front.  A resync state takes the ticks after
            // the member's last own input (acked) from it.
            struct own_path_ring {
                uint32_t first = 0;
                std::deque<bmmo::session::own_place> places;
            };
            std::map<uint32_t, own_path_ring> own_paths;
            // The ORIGIN of each player's last applied Physicalize: an
            // Unphysicalize stamped at or before it is a copy that lost its
            // place (protocol 6) and would take the newer ball out.  Origins,
            // not applied ticks (late-player design 3.1): a death stamped
            // after a re-stamped birth must still be applied.
            std::map<uint32_t, uint32_t> last_physicalize_tick;
            uint64_t superseded_events = 0;
            // The frame the world applied for each player at the last step:
            // what the members' mirrors of a leaver go on with (the relay's
            // last frame of it), so what the server drives a leaver with
            // until it takes it out.
            std::map<uint32_t, bmmo::session::input_frame> last_frames;
            // Each member's stall whose keys are released (kStallReleaseTicks):
            // the first released tick, so the log says it once a stall.
            std::map<uint32_t, uint32_t> stall_released;
            // Late-player design 3.2 (review of step 16): a player who left
            // with events accepted and relayed but not applied yet stays in
            // the world - out of every member structure, so nothing waits for
            // it - until `remove_at`, before whose step it is taken out
            // (lifecycle_leaver_removal_tick): its queued events, its
            // Unphysicalize among them, are applied here at the ticks every
            // receiver applies them at, and it is driven with `frame` until
            // then.
            struct leaving_player {
                uint32_t remove_at = 0;
                bmmo::session::input_frame frame{};
                // Step M1 (J-f): an add of the same id that came while this
                // life was leaving, run right after its finish_leave.
                bool rejoin = false;
                uint8_t rejoin_order = 0;
                uint16_t rejoin_life = 0;
                std::string rejoin_name;
            };
            std::map<uint32_t, leaving_player> leaving;
            // Step M1: each player's current life (the number its last add
            // carried); kept after its removal, for the events the leaving
            // life still has queued.
            std::map<uint32_t, uint16_t> lives;
            // The re-stamp and the superseded-birth rule (design 3.1), per
            // player, decided when an event is accepted.
            bmmo::session::lifecycle_acceptance acceptance;
            // Protocol 11 (trafo-replication design 2.2): the session's world
            // options, its Sector lead and the trafo ledger per (player, piece
            // type) - the applied tick of every accepted Trafo event, the
            // server's own resets (before a re-explosion, at the deadline, for
            // a leaver), the superseded resets.  Kept for a leaver too (its
            // final resets are in it): a rejoin's first explosion keeps the
            // span after them.
            uint32_t world_options = 0;
            // Step Q7: SessionStart's K under WORLD_PLAYER_MECHANISMS (0
            // without the bit): the world copies its units K times, the
            // journal's header records it.
            uint8_t mechanism_slots = 0;
            uint32_t sector_lead = 0;
            bmmo::session::trafo_acceptance trafo;
            uint64_t trafo_server_resets = 0, trafo_superseded = 0, trafo_rejected = 0;
            uint64_t trafo_life_mismatches = 0;   // step TRL: a Trafo event applied while the id's newest life is another
            bool trafo_on() const { return (world_options & bmmo::session::WORLD_TRAFO_INPUTS) != 0; }
            // Step G2 (world-agreement-gaps-design.md §2.2, §2.4): the
            // candidate set (player ids) after the last step, and the guard:
            // a step whose candidates at its top differ from it (a ball
            // holder removed between two steps - J-e, step M1's) counts one
            // in probe_set_drift (required 0).
            std::vector<uint32_t> probe_set;
            bool have_probe_set = false;
            uint64_t probe_set_drift = 0;
            uint64_t superseded_births = 0, restamped_events = 0;
            std::vector<pending_event> events;   // sorted by applied tick on insertion
            // The sector union's progress (step LB5): the sectors requested
            // so far, a Sector event due at the next tick included, and
            // whether that is every Sector_NN group of the level.
            size_t requested_sector_count() const {
                auto requested = world->sectors().requested();
                for (const auto& pending: events)
                    if (pending.event.type == bmmo::session::event_type::Sector && pending.applied <= world->tick_index())
                        requested.insert(pending.event.sector);
                return requested.size();
            }
            bool union_complete() const {
                return world->level_sector_count() > 0 && requested_sector_count() == world->level_sector_count();
            }
            uint32_t input_delay = 0;   // ticks of grace this session gives inputs
            uint32_t late_events = 0;   // applied after the tick they were stamped for (logged, capped)
            // Design 9.26: the start base B the members are numbered from.  The
            // world's first step is numbered B, and it is DUE B tick periods
            // after the assignment goes out - where a world counting from 0
            // used to reach B - so the members keep the wall-clock lead the
            // base gives them (their first frame happens half a round trip
            // after the assignment; stepping B at once made every input late
            // by the round trip and the starvation detector resynced everyone
            // two seconds into a real-network session).
            uint32_t start_base = 0;
            // FULL step SAXH: the start instant start_at named (scheduled_start).
            bool start_scheduled = false;
            std::chrono::steady_clock::time_point start_origin{};
            bmmo::session::tick_scheduler scheduler;
            std::chrono::steady_clock::time_point skew_started{};
            bool skew_began = false, skew_peaked = false, skew_ended = false;
            bmmo::session::snapshot_cadence cadence;
            // Step R12 (protocol 13, lateness.hpp server_wait_ticks): each
            // member's wait at the step about to run, set by run() from the
            // step test's view right before step() (in `inputs` order; empty
            // = no wait known, 0), the meter of the last 4 windows' largest,
            // which the relay header carries (applied_input::wait), and the
            // value last journalled (a WAIT record when it changes).
            std::vector<double> step_waits;
            std::map<uint32_t, bmmo::session::server_wait_meter> waits;
            std::map<uint32_t, uint8_t> waits_journalled;
            // Step A3: the resync states owed, player -> base and the
            // member's claim (emitted after the step of base - 1).
            struct resync_request {
                uint32_t base = 0;
                bmmo::session::resync_ref_id claim;
                uint32_t last_full = 0, counted_through = 0;   // step JNL: the request as the server saw it
            };
            std::map<uint32_t, resync_request> resync_requests;
            // Protocol 34: the body of the last state sent to each player and
            // its id - what a later state is coded against when the member
            // claims it (dropped with the player).
            struct sent_state {
                bmmo::session::resync_ref_id id;
                std::string body;
            };
            std::map<uint32_t, sent_state> resync_sent;
            bool running = false;
            bool failed = false;
            // S4 (late-player design 3.2): the runs of ticks a member's frame
            // claimed a ball the world did not have.  The session steps them
            // (nothing waits for a Physicalize any more); the runs are logged
            // (capped by bodiless_logs) and noted in the box.
            bmmo::session::bodiless_tracker bodiless;
            uint32_t bodiless_logs = 0;
            // Runs no longer than input_delay + 1 ticks (every birth makes
            // one): counted, not logged.
            uint64_t bodiless_short = 0;
            // The black box (design 9.15).  Touched on the simulation thread
            // only; `journal_start` is the instant its header was written, the
            // origin every TICK record's `ms` is measured from.
            bmmo::session::journal_writer journal;
            std::chrono::steady_clock::time_point journal_start{};
            // Fork detection step FD1: the samples, the compares and each
            // member's episode (its sink is bound in create_session).
            world_watch watch;
        };
        // S4: every applied frame of `tick` that claims a ball the world
        // has none of, after the tick's events (step()).
        void note_bodiless(session_state& s, uint32_t tick, const std::vector<bmmo::session::applied_input>& applied,
                           bool recording);
        // Takes a leaver out of the world before the step of `tick`, with
        // the journal's PLAYER record at that tick.
        void finish_leave(session_state& s, uint32_t player, uint32_t tick);
        // Step M1: the add itself (the posted one, or a deferred rejoin's
        // after finish_leave), with on_player_added / on_player_add_failed.
        void add_now(session_state& s, uint32_t player, uint8_t join_order, uint16_t life, const std::string& name);
        // The player's current life (0: never added).
        static uint16_t life_of(const session_state& s, uint32_t player) {
            const auto it = s.lives.find(player);
            return it == s.lives.end() ? 0 : it->second;
        }
        // A Trafo decision of the ledger queued as a pending event (the
        // server's own resets and the accepted client events alike), and
        // for a runner-made one (token 0) the relay through
        // on_event_accepted.  `why` names a server reset in the log and box.
        void queue_trafo(session_state& s, const bmmo::session::trafo_decision& d, const float position[3],
                         std::chrono::steady_clock::time_point arrival, uint64_t token, const char* why);
        static bool shared_absolute(const session_state& s);
        void observe_lateness(session_state& s, uint32_t tick);
        void observe_relative(session_state& s, uint32_t tick, std::chrono::steady_clock::time_point now);
        std::vector<bmmo::session::quorum_member> quorum_members(const session_state& s, uint32_t tick) const;
        void observe_quorum(session_state& s, uint32_t tick,
                            const std::vector<bmmo::session::quorum_member>& members,
                            std::chrono::steady_clock::time_point at);
        void observe_quorum_arrival(session_state& s, uint32_t player, uint32_t tick);
        // What a decision does with lead_adjust on (design 2.3): the plan,
        // the buffer reset, the S1 lead line, the journal note and on_lead.
        void apply_lead_decision(session_state& s, uint32_t player, const bmmo::session::lateness_decision& d,
                                 const std::string& text);
        // Every member's view for patience_step_test at `tick`, in `inputs`
        // order, leads assigned (design 2.6).
        std::vector<bmmo::session::patience_member> patience_members(const session_state& s, uint32_t tick) const;
        // The S1 patience lines: every 660 ticks from the run loop, and once
        // more (`final_reason` set) for a player that leaves and for every
        // player when its session ends, so no count after the last 660-tick
        // line is lost.  `only` limits it to one player.
        void report_patience(session_state& s, uint32_t tick, const char* final_reason = nullptr,
                             const uint32_t* only = nullptr);
        void log_patience_on(const session_state& s);
        void open_journal(session_state& s, float spawn_impulse, uint64_t anchor_hash,
                          uint64_t anchor_surfaces, uint32_t first_tick, uint64_t anchor_placement = 0);

        void run();
        // ONE FIFO queue for every command, run in posting order (stamps are
        // nondecreasing in it).  Relied on (step EVI, protocol 25): the
        // server's handle_session_input posts a datagram's piggybacked events
        // (submit_event) before its frames (submit_input), so a frame never
        // reaches the simulation thread ahead of an event stamped at it; a
        // second queue or any reordering here would make piggybacked events
        // late again.
        void post(std::function<void()> command);
        // Step K4b: the earliest instant at or after logical_ at which the
        // session's next tick may be stepped, from its state as of logical_:
        // logical_ itself when the step test passes there, a member's
        // patience threshold, or the deadline plus kStepGrace.  None when the
        // session is not ticking.
        std::optional<std::chrono::steady_clock::time_point> step_instant(const session_state& s) const;
        // The step test of `tick` at `at` (patience_step_test), the rule's
        // instants - the deadline, a member's patience - honoured kStepGrace
        // late.
        bmmo::session::patience_verdict step_verdict(const session_state& s,
                                                     const std::vector<bmmo::session::patience_member>& members,
                                                     uint32_t tick, std::chrono::steady_clock::time_point at) const;
        // One tick of `s` at logical_ (its step instant).
        void step_session(session_state& s);
        void step(session_state& s);
        void emit_snapshot(session_state& s, bool full, bool body_set = false);
        // True when a state went out at this tick.
        bool emit_resync_states(session_state& s, uint32_t tick, bool recording);
        // Step FD3b (fork detection 7.1, 7.3): after the step of `tick`, the
        // state of tick X = `tick` for the first member due a fork heal, to it
        // alone, applied in place - at most one a tick.
        void emit_fork_heal(session_state& s, uint32_t tick, bool other_state, bool recording);
        void log(const std::string& text);
        void warn(const std::string& text);   // step SLQ: callbacks_.warn, else log
        void encode_resync_state(session_state& s, const bmmo::session::resync_ref_id& claim, resync_state_out& out);
        void take_own_path(session_state& s, uint32_t player, uint32_t tick, physics_world::resync_state& state);
        // Step JNL: an S1 line of the lateness meter ("[session N] S1 kind
        // key=value ...", every one goes through log()) as a CLOCK s1 record
        // of that session: its kind and the rest of the line (CLOCK: the
        // quorum and lateness quantiles are clock-derived, the lead line has
        // the link's round trip).
        void s1_record(const std::string& text);
        void publish_state(const session_state& s);
        // Starts the session's deadline schedule and publishes it to the
        // cross-thread view (step RL1b: one place for both start paths).
        void start_ticking(session_state& s);
        // reanchor_tick's body (one view lock, one clock read); `log` prints
        // the DX9 line (reanchor_base passes false).
        uint32_t reanchor(uint32_t session, uint32_t lead, bool resync_state, const std::string& who, uint32_t* assigned_lead,
                          bool log) const;

        runner_config config_;
        session_callbacks callbacks_;
        bmmo::session::session_clock* clock_;   // config_.clock, or the real clock
        std::thread thread_;
        bmmo::session::resync_codec resync_codec_;   // the sim thread's (emit_resync_states)
        std::mutex mutex_;
        std::condition_variable wake_;
        struct stamped_command {
            std::chrono::steady_clock::time_point stamp;
            std::function<void()> run;
        };
        std::deque<stamped_command> commands_;   // mutex_
        // Step K4b (mutex_): the handover mark, the newest stamp posted, and
        // the step instant a receive pass was last asked for.
        std::chrono::steady_clock::time_point mark_{}, last_stamp_{}, poll_asked_{};
        // Step K4c (mutex_): one more for every post and mark from another
        // thread - what ends the runner's wait besides its time.
        uint64_t changes_ = 0;
        // Step K4b (simulation thread): the logical now - the stamp of the
        // command being applied, or the step instant of the tick being
        // stepped.  Every deciding time the runner reads is this one.
        std::chrono::steady_clock::time_point logical_{};
        // Step K4b-iii (simulation thread): the posts the command being run
        // made, run after it (run_deferred).
        std::vector<std::function<void()>> deferred_;
        void run_deferred();
        bool stopping_ = false;
        std::map<uint32_t, std::unique_ptr<session_state>> sessions_;  // simulation thread only
        // Step B2SW: the harness's server-side stall, from the environment
        // (BMMO_SESSION_STALL=TICK:MS[,TICK:MS...], unset in every deployment):
        // the step of each TICK is held MS ms after the step test passed it,
        // as a slow step would be (the trial's 646 / 595 ms, a journal write
        // to a slow file system).  Read once, before the thread starts;
        // simulation thread only after that.
        std::map<uint32_t, uint32_t> debug_stalls_;
        // Step K4b-ii: the replay test's perturbation (BMMO_RUNNER_JITTER=
        // SEED:MAX_US, unset in every deployment): a random sleep of up to
        // MAX_US before each command and each step - the results must not
        // move.  Simulation thread only.
        uint64_t jitter_state_ = 0;
        uint32_t jitter_max_us_ = 0;
        void jitter();

        // cross-thread view
        mutable std::mutex view_mutex_;
        // `schedule_start`: the session's tick_scheduler start (the first
        // tick's deadline less the input delay), with `first_tick` the whole
        // schedule reanchor_tick needs; both never move once `scheduled`
        // (start_ticking, the one place a schedule starts).
        struct view { uint32_t next_tick = 0; bool running = false; std::chrono::steady_clock::time_point start{}; uint32_t first_tick = 0;
                      std::string journal; std::chrono::steady_clock::time_point schedule_start{}; bool scheduled = false;
                      uint32_t leaving_horizon = 0; bmmo::session::scheduler_clock_fault clock_fault; };
        std::map<uint32_t, view> views_;
    };
}

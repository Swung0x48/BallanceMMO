// BallanceMMOSessionClient: a headless physics-session client (design 8.6
// item 3).  Headless engine + GameNetworkingSockets client that joins a room,
// takes part in a physics session through the real protocol, drives its own
// retail ball from a recorded keyboard (bmrc), mirrors the other players'
// balls, and reports how far its own ball drifts from the server's snapshots.
// Single-threaded: the network is polled between engine frames.
//
//   BallanceMMOSessionClient --root <game dir> --server <ip:port>
//       [--name <nick>] [--level N] [--record <file.bmrc>] [--journal <file.bmjc>]
//       [--join-first | --room <id> | --host --expect N]
//       [--seconds S] [--trace] [--no-correct]
//       [--start-sector N] [--beam X Y Z TICK]
//
// --start-sector activates a later sector at the anchor and --beam puts the own
// ball at a pose at a given session tick (design 9.25): no level has a movable
// prop at its resetpoint, so without them a recorded run never touches one.
//
// --journal writes a client-kind session journal (design 9.15): the same
// records the retail mod's black box writes - own and relayed inputs, own and
// received events, this world's per-tick fingerprint, every received snapshot,
// every correction and a checkpoint of its own bodies now and then - so the
// end-to-end test exercises the client side of the format without the retail
// game.  Read it back with BallanceMMOSimTool --replay-session or
// scripts/journal_trace.py.
//
// Exit code 0 when the own ball never needed a correction, 2 otherwise.

#include "crash_report.hpp"
#include "headless_engine.hpp"
#include "inbound_capture.hpp"
#include "process_qos.hpp"
#include "trafo_hooks.hpp"
#include "live_order_trace.hpp"

#include "CKAll.h"
#include "CKIpionManager.h"
#include "PhysicsCallback.h"

#include <entity/version.hpp>
#include <game/menu_driver.hpp>
#include <game/array_reads.hpp>
#include <game/checkpoint_phase.hpp>
#include <game/force_block_alias.hpp>
#include <game/level_intents.hpp>
#include <game/tutorial_exit.hpp>
#include <game/sector_activation.hpp>
#include <game/sector_deactivate_pin.hpp>
#include <game/depth_test.hpp>
#include <game/proximity_catchup.hpp>
#include <game/trafo_catchup.hpp>
#include <game/unique_part_names.hpp>
#include <game/hull_template.hpp>
#include <game/mirror_clones.hpp>
#include <game/sector_cell_split.hpp>
#include <game/sector_placement.hpp>
#include <game/proximity_union.hpp>
#include <game/navigation_graph.hpp>
#include <game/script_state.hpp>
#include <game/session_host_support.hpp>
#include <game/trafo_sets.hpp>
#include <message/message_all.hpp>
#include <physics/ball_navigation.hpp>
#include <physics/physics_savestate.hpp>
#include <physics/physics_direct.hpp>
#include <session/client_core.hpp>
#include <session/capture_seams.hpp>
#include <session/virtual_clock.hpp>
#include <net/remote_transport.hpp>
#include <net/gns.hpp>
#include <session/session_clock.hpp>
#include <session/event_hold.hpp>
#include <session/rollback_binding.hpp>
#include <session/rollback_binding_scripts.hpp>
#include <session/session_host_world.hpp>
#include <physics/physics_state.hpp>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <physics/tick_record.hpp>
#include <role/role.hpp>
#include <session/correction.hpp>
#include <session/input_relay.hpp>
#include <session/lifecycle.hpp>
#include <session/journal.hpp>
#include <utility/md5.hpp>
#include <session/io_pool.hpp>
#include <session/bridge_recipe.hpp>
#include <session/lead_slew.hpp>
#include <session/mechanism_tracking.hpp>
#include <session/own_correction.hpp>
#include <session/rollback.hpp>
#include <session/sector_union.hpp>
#include <game/script_replay.hpp>
#include <game/sector_reset_guard.hpp>
#include <session/spawn_impulse.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
    using clock_type = std::chrono::steady_clock;

    struct arguments {
        std::string root;
        std::string server = "127.0.0.1:26676";
        std::string name = "Headless";
        // --uuid-seed N (step K5, seam C5): the login uuid from N - a canned
        // test's run is the same bytes twice; without it, from the system
        // clock, as before (two clients on one machine get two uuids).
        std::optional<uint64_t> uuid_seed;
        int level = 1;
        // --map FILE (step CMAP): a custom map (BML+'s custom-map loading) loaded into --level's slot; the client
        // announces it as a custom map by the file's md5 instead of the slot's canonical hash.
        std::string map;
        std::string record;
        std::string journal;          // --journal <file.bmjc>: the session black box (design 9.15)
        // How often the box records this client's OWN world, in ticks.  The
        // default is one every ten seconds, which is a black box: enough to
        // show where a session ended up.  To find WHICH body first disagreed
        // with the server, it has to be dense enough to bisect - pass 2, the
        // same as the server's journal_checkpoint_ticks.
        uint32_t checkpoint_ticks = 10 * bmmo::session::TICK_RATE;
        // Also journal each checkpoint tick's FINAL state, as its rollback
        // record leaves the history (step D0; on by default since journal
        // version 10, --no-final-checkpoints turns it off; --final-checkpoints
        // stays accepted).
        bool final_checkpoints = true;
        // --non-spawn-first-birth (CBF3, GHF's deferred check): the first own
        // birth is reported as not at the spawn point (diagnostic).
        bool non_spawn_first_birth = false;
        // --force-rollback <every>:<depth>: rewind `depth` ticks every `every`
        // ticks, with no network reason to.  Isolates how faithful a replay is
        // from everything else: in a solo session the world is a pure function
        // of the recorded inputs, so a run with forced rollbacks must produce
        // the same per-tick hashes as one without.  Whatever differs is state
        // the replay does not restore - which is the question to answer before
        // trying to make the scripts replayable.
        uint32_t force_rollback_every = 0;
        uint32_t force_rollback_depth = 12;
        // --force-rollback-at T:D[,T:D...] (close-out step S3, rollback-engine
        // gaps design 7.2 L-S3): a forced rewind of depth D right after live
        // tick T, at the named ticks only (one each).  Refused together with
        // --force-rollback, and for T < D + 2 (the core's force_rewind does
        // nothing before depth + 2 played ticks: the anchor would wrap).  A
        // diagnostic: off by default.
        std::map<uint32_t, uint32_t> force_rollback_at;
        // --reset-level-at T|b+N and --activate-script NAME:T|NAME:b+N (close-out
        // step H1, FULL rows RK3R-rec and RK3F; test only, off by default):
        // once, right after live tick T (b+N: N ticks after this session's
        // first assigned tick, the tick base, so b+N runs before frame N+2),
        // send "Reset Level" to Level and All_Balls - the message a lost last
        // life or the ESC menu's restart sends, as the retail automation
        // verb `restart` does - or activate the root script NAME (reset) in
        // the current scene - what a respawn or a pause resume does to
        // Gameplay_Refresh.  A live action of this world alone: a rewind does
        // not replay it.
        int64_t reset_level_at = -1;
        bool reset_level_rel = false;
        std::string activate_script;
        int64_t activate_script_at = -1;
        bool activate_script_rel = false;
        // --replay-scripts: step a replayed tick with the WHOLE frame
        // (context_->Process(), i.e. behaviours and managers) instead of the
        // physics alone.
        //
        // The replay is faithful for a navigated body to 5 mm and ruins a
        // script-driven one on the first rewind, because a mechanism's script
        // does not run in a replay and the plates take unscripted steps and
        // fall.  Running the whole frame is the direct answer to that; what it
        // cannot fix by itself is behaviour state, which is still at its live
        // value rather than the anchor tick's, and the behaviour clock, which
        // this advances by the replay's depth on top of the live frames.  So
        // this is a measurement, not a finished feature.
        //
        // MEASURED, and it is far worse, not better.  Solo, 40 forced rewinds
        // of depth 12, mean error against the same run without them:
        //   physics-only replay   ball 0.0017 m   mechanisms  23.3 m
        //   whole-frame replay    ball 24.0   m   mechanisms 103.3 m
        // It ruins the one thing that worked.  The scripts re-run for ticks
        // they already ran so one-shot actions fire twice, the behaviour clock
        // advances by the replay's depth on top of the live frames, and the
        // retail navigation script fights the bridge's own nav_input for the
        // ball.  Kept only so the experiment is repeatable; do not turn it on
        // expecting it to help.
        bool replay_scripts = false;
        bool join_first = false;
        uint32_t room = 0;
        bool host = false;
        int expect = 2;
        double seconds = 180.0;
        // Optional harness budget after the first assigned frame. --seconds
        // remains the total wall-clock limit, including startup.
        double play_seconds = 0.0;
        std::vector<uint32_t> notify_ticks;
        bool trace = false;
        // --trace-restore: dump every IVP core field (describe_cores_exact,
        // hex floats, so the comparison is exact) on both sides of a forced
        // rewind and log only the fields that moved.  Names the state the
        // restore fails to put back, per body and per field, instead of
        // inferring it from a hash that diverged forty ticks later.
        bool trace_restore = false;
        // --trace-body NAME --trace-ticks A B: log describe_body(NAME) after
        // every live tick in [A, B], before every replayed tick in it and
        // after a rewind that ends in it - a body's collision bookkeeping,
        // for diffing a rewound run against a control.
        std::string trace_body;
        uint32_t trace_from = 0, trace_until = 0;
        // --trace-clock A B: the engine clock and the frame step after every
        // live tick in [A, B] and before every replayed tick in it (IVP
        // times, the PSI event queue, the manager's smoothed delta, the time
        // factor and the physics step) - for a rate or phase drift between a
        // rewound run and a control, which a body trace only shows as motion.
        uint32_t trace_clock_from = 0, trace_clock_until = 0;
        // --dump-savestate A B DIR: the record's savestate blob of every tick
        // in [A, B] written to DIR/<tick>.sav, after the live tick and again
        // after a rewind re-recorded it - so two clients' blobs of one tick
        // can be diffed field by field offline (BallanceMMOSimTool
        // --savestate-diff), where a journal only shows positions.
        uint32_t dump_savestate_from = 0, dump_savestate_until = 0;
        std::string dump_savestate_dir;
        // --compare-scripts DIR: at every tick for which DIR holds another
        // run's <tick>.scr (what --dump-savestate writes beside the blobs),
        // this run's mechanism scripts are captured and compared with it,
        // and every change of the first difference is logged by script, block
        // and field - the way to find where two runs' SCRIPT states part,
        // which a journal (poses) and a blob diff (IVP) both miss.
        std::string compare_scripts_dir;
        // --park-births: the bridge API v14 rule for a rewind across a sector
        // activation - the activation is not re-issued, a script inactive at
        // the anchor keeps its live state, a body born inside the window is
        // parked at its birth pose and re-posed after its birth tick.  The
        // default re-issues the activation inside the replay and lets the
        // restored module scripts make the bodies, joints and forces again
        // (plan doc 10).  The A/B.
        bool park_births = false;
        bool trafo_catchup = true;    // test knob (--no-trafo-catchup): step TSK's before arm
        // Fork detection step FD1: --no-world-check declares no
        // CAP_WORLD_CHECK and sends no SessionWorldReport (the F-leg's
        // control); --inject-fork TICK ENTITY DX[:every] moves ENTITY (a
        // level name, `own`, or p<id>: that player's mirror) DX metres along
        // x right after the step of TICK (with :every, of every tick from
        // TICK to --inject-until's, 0 the end), live and in every replay of
        // it, so this world differs from the server's from TICK on (a test
        // switch; it may repeat; the core applies it since step FD3b).
        // --heal-miss (step FD3b): every in-place heal answered HEAL_MISSED,
        // so the server's fallback re-assign heals (M2's comparison).
        bool world_check = true;
        std::vector<bmmo::session::core_config::inject_fork_spec> inject_fork;
        uint32_t inject_until = 0;
        bool heal_miss = false;
        // --insert-births: put a parked window-born body where its Physicalize
        // made it before its birth tick's step (see the hook).  An A/B.
        bool insert_births = false;
        // --no-restore-recheck: do not ask IVP to recheck contacts for a
        // body the restore moved.  Isolates the recheck's own cost to
        // replay fidelity from everything else.
        bool restore_recheck = true;
        // --no-restore-impulses: reproduce the pre-v11 restore, which dropped
        // whatever IVP had queued for the next PSI.  Here so the fix can be
        // measured against itself in ONE binary - two builds' plain runs
        // disagree by more than this effect is worth.
        bool restore_impulses = true;
        // --no-restore-quats: let write_body_state re-derive the second
        // rotation quaternion from the LIVE rotation step, as it did before
        // v11.  The other half of the same A/B.
        bool restore_quaternions = true;
        // --restore-clock: put the IVP environment's clock back to the anchor
        // before the body writes (bmmo_physics_clock_state).  OPT-IN: measured
        // on the solo probe it removed the one-tick time_of_last_psi offset of
        // every replayed step (85/85 cores) and changed the body error not at
        // all (3.823e-3 -> 3.815e-3 m), and IVP's hull manager keeps
        // time-anchored state (last_vpsi_time) a rewound clock turns into
        // negative deltas; one null dereference in the mindist minimizer
        // appeared in four clock-on networked runs against none in eight
        // without.  Not proven to be the cause, not worth the risk for no gain.
        bool restore_clock = false;
        // v13, IVP's freeze bookkeeping (scripts/sleep_divergence.py measured
        // the premise: 44 bodies asleep or awake where the plain run was not,
        // after forced rewinds).  Each half is an A/B in one binary:
        // --no-restore-calm leaves the calm references at their live values,
        // --no-restore-unit the simulation units' check countdown,
        // --no-sleep-as-recorded restores a body in its LIVE sleep state (the
        // pre-v13 "keep", and births parked awake) instead of the record's.
        bool restore_calm = true;
        bool restore_unit = true;
        bool sleep_as_recorded = true;
        // --no-restore-contacts: leave a body that lost a friction contact
        // inside the window resting on nothing after the restore (v15 A/B).
        bool restore_contacts = true;
        // --two-pass-recheck: recheck every body after all the poses are in
        // instead of each at its own write (bridge API v16).  Measured no
        // better on the prop probe; the A/B stays.
        bool two_pass_recheck = false;
        // --contact-flags N: BMMO_PHYSICS_CONTACT_* bits (1..16 = the recorded
        // fields to copy onto a re-created point, 256 = only for a body with no
        // contact left, 512 = only against static geometry, 1024 = wake a
        // sleeping movable partner as an impact would instead of leaving that
        // pair to IVP; the default is 768, the measured one).
        uint32_t contact_flags = BMMO_PHYSICS_CONTACT_DEFAULT;
        // The script replay (game/script_replay.hpp): the mechanism scripts'
        // state travels with the records and every replayed tick runs their
        // frame before its physics step.  --no-script-replay is the physics-only
        // replay, for the A/B.
        bool script_replay = true;
        // The IVP savestate (docs/ivp-savestate-design.md): every tick's record
        // carries the engine's whole collision state and a rollback rebuilds it
        // at the anchor.  --no-savestate is the per-body restore, for the A/B;
        // --savestate-strict makes the first blob/world inconsistency fail the
        // restore (the rollback otherwise skips the record and goes on).
        bool savestate = true;
        bool savestate_strict = false;
        uint32_t script_diff_logs = 8;           // --script-diff-logs N: how many "scripts re-executed ... differ" lines to log
        // --trace-plan: log which branch every body of a restore took.
        bool trace_plan = false;
        // --remote-births-parked (gap L, L-H6's control arm, step EL7): a
        // mirror born inside a rewind's window keeps the parking path.
        bool remote_births_parked = false;
        // --own-births-parked (step OWNB's control arm): an own birth the
        // scripts made inside a rewind's window keeps the parking path.
        bool own_births_parked = false;
        // --no-own-birth-move (FULL step R6S's control arm): the core's
        // own_birth_move off - with own body control, a moved / never-made
        // own birth answered as without it (resync), a superseded one resynced.
        bool own_birth_move = true;
        // Step DX6 (F2-a): --starved-resync-reports N (the core's
        // starved_resync_reports, 0 = never) and --stall-after-ready MS (a
        // test knob: the process sleeps MS ms right after it sent its
        // SessionReady - the joiner-side stall that takes a base's budget,
        // which a stall of the server's runner does not).
        uint32_t starved_resync_reports = bmmo::session::kStarvedResyncReports;
        // Step A2: --remote-cadence N (the core's remote_cadence_frames).
        uint32_t remote_cadence_frames = 0;
        // Step A6: --no-telemetry (no SessionTelemetry; the A/B control).
        bool telemetry = true;
        int stall_after_ready_ms = 0;
        bool correct = true;
        bool rollback = true;         // design 9.6; --no-rollback falls back to blending
        int boot_ticks = 400;
        int anchor_timeout = 3000;
        int64_t pause_at = -1;        // test knob: stop ticking at this tick ...
        int pause_ms = 0;             // ... for this long (design 9.2 resync path)
        // --resync-at TICK | s<K>+<D> (resync design 7.3, step A3): a resync
        // asked for while the client keeps stepping (the delta > 0 case), at
        // TICK, or D ticks after the tick this client stamped its own entry
        // into sector K for.
        int64_t resync_at = -1;
        int resync_at_sector = 0;
        uint32_t resync_at_offset = 0;
        // --record-by-tick (resync design 7.6): the record's frame of a tick
        // is its offset from the first assigned base, not the frames since
        // the last numbering - a run with a resync then plays the same keys
        // at the same ticks as one without (the server's world must be the
        // same from the same inputs).  Without a resync it is the frame
        // index exactly.
        bool record_by_tick = false;
        // --stall-ms T:MS is the same knob in the late-player harness's
        // spelling (docs/late-player-design.md 5.1 C7): a CPU stall at tick T,
        // nothing polled or stepped while it lasts.
        bool stall_named = false;
        // --hold-event TYPE:N:MS|drop (late-player design 5.1 C6): the N-th own
        // lifecycle event of TYPE (1-based) leaves this client MS ms after it
        // was made, or never.  The client applies and journals it at once, as
        // it would anyway: only the wire is gated, the reliable copy and both
        // paths of the unreliable repeats alike, so the server sees an event
        // that is late (or lost for good) and nothing else changes.
        // --window-origin T: the window: line's 60-tick grid starts at tick
        // T (a line at T - 1 closes the window before it), so an episode at T
        // begins a window instead of falling in the middle of one.
        uint32_t window_shift = 0;   // the grid's offset, (T - 1) mod 60; 0 = lines at multiples of 60
        // --reach N (late-player plan step 12): the rollback's reach pinned
        // at N ticks (clamped to 48..120; history 128 above 48) instead of
        // the per-client reach from the relay lag (0, the default): the
        // arms of open question 1's measurement.
        uint32_t reach_ticks = 0;
        // --rewind-cost R:P (step K6): the reach's cap from a fixed rewind
        // cost (R ms of restore, P ms a replayed tick), not measured.
        std::optional<bmmo::session::rewind_cost_model> rewind_cost;
        // --body-set-corrections (the control arm of step RC3): a session
        // with its snapshots off compares and rewinds on the full snapshot
        // of each body-set change, as before RC3.  The default (false,
        // step B5RX, the user's "work as if snapshots did not exist") takes
        // it for its names and rows only (core_config::body_set_corrections).
        bool body_set_corrections = false;
        // --accept-protocol N (step BALA, test only): a SessionStart of
        // protocol N is taken as well as this build's - the wire check's
        // replay of a reference set captured before a protocol bump that
        // changed nothing its inbound messages carry (core_config::
        // accept_protocol).  0: none.
        uint32_t accept_protocol = 0;
        // --capture-cache off|on|verify (RC2 (b), step RCB): the capture's
        // per-body read cache (core_config::capture_cache); on by default.
        bmmo::session::rollback_engine::capture_cache_mode capture_cache =
            bmmo::session::rollback_engine::capture_cache_mode::on;
        // --sparse-capture N / --sparse-capture-verify (step SRT4): every
        // N-th replayed tick recorded whole (core_config::sparse_capture;
        // 0 = the core's default, 1 = every tick), and the verify mode.
        uint32_t sparse_capture = 0;
        bool sparse_capture_verify = false;
        // (FULL step R6H: the spec and its parser are session/event_hold.hpp's,
        // shared with the retail 'session hold-event' verb.)
        bmmo::session::event_hold_spec hold_event;
        // --force-own-move N[:K] (FULL step R6H, a test tool): the first own
        // birth after the anchor is moved inside the history as if its echo
        // said "made at origin + N", K ticks after the birth
        // (session_client_core::force_own_move).  0: off.
        uint32_t force_own_move = 0;
        uint32_t force_own_move_after = 0;
        // Harness knobs (design 9.25): no level has a mechanism at its
        // resetpoint, so a recorded run that keeps the ball near the spawn
        // never touches one.  --start-sector activates a later sector at the
        // anchor (the automation's `sector` verb), --beam drops the own ball at
        // a pose at a given session tick (the `beam` verb) - together they put
        // a ball on a mechanism in a few seconds instead of a minute of driving.
        // A sector is an input to the whole session (session/sector_union.hpp):
        // --start-sector is stamped the server's sector lead ahead on the
        // first assigned frame, sent, and started here, on the server and on
        // every other member at that tick - like a crossed checkpoint, whose
        // own manager run the level's chain no longer makes
        // (game/sector_activation.hpp).
        int start_sector = 0;
        bool beam = false;
        double beam_position[3] = {};
        uint32_t beam_tick = 0;
        // --beam2 X Y Z TICK (step T3 harness): a second beam, e.g. a paper
        // ball onto a wood trafo for a paper explosion.
        bool beam2 = false;
        double beam2_position[3] = {};
        uint32_t beam2_tick = 0;
        // --keep-lane Z: a closed-loop steer that holds the own ball on the
        // lane z = Z while the record drives (UP or DOWN held): LEFT or RIGHT
        // from the ball's sideways error and rate, a PD rule with a deadband,
        // added to the record's keys before they are injected - so the
        // navigation replica, the SessionInput mask and the journal replay
        // all see them.  The undriven record keeps the lateral line the spawn
        // kick gave the ball, and a ball more than 6.5 off the lane centre
        // never takes a checkpoint (maps/README.md, "Checkpoints are taken on
        // the lane centre"); --drive-stop still coasts, as the steer stops
        // with the record's keys.
        bool keep_lane = false;
        double keep_lane_z = 0.0;
        // --keep-lane-dwell N (step RC1c, a measurement aid; rewind-cost
        // design, "Measurement RC1c"): the steer's key, once pressed, is held
        // at least N frames, and once released is not pressed again for N
        // frames - every state of the steer (no key, LEFT, RIGHT) lasts N
        // frames or more, like a player's holds; the deadband and damping
        // are unchanged.  0 or absent: today's steer, byte for byte.
        int keep_lane_dwell = 0;
        // --brake-tap N:P (step RC1d, a measurement aid; rewind-cost design,
        // "Measurement RC1d"): while the drive record holds UP, press DOWN
        // instead of UP for N frames in every P frames of UP - a hard stop
        // tapped while driving.  0 or absent: the record's keys, byte for byte.
        int brake_tap_n = 0;
        int brake_tap_p = 0;
        // --keep-lane-tap N:M (step RC1d, a measurement aid; rewind-cost
        // design, "Measurement RC1d"): while the steer wants a key, press it
        // N frames, then release it M frames, repeating - a rapid-trigger
        // pattern (the dwell is a minimum hold, this a maximum).  0 or
        // absent: the steer's key, byte for byte.
        int keep_lane_tap_n = 0;
        int keep_lane_tap_m = 0;
        // --capture-inbound FILE / --replay-inbound FILE (shared-core design
        // 5.2 (5), inbound_capture.hpp): record every message handled, every
        // connection state change and every wall-clock read of the session
        // flow, by loop pass; or run the loop from such a file, unpaced, with
        // no network and nothing sent.  Off by default.
        std::string capture_inbound;
        std::string replay_inbound;
        // --coordinator HOST:PORT (step T1c): a coordinated run - the
        // coordinator's network and virtual time (net/coordinator.hpp).
        std::string coordinator;
        // --replay-free-cost-clock (step B5RC, landed as harness tooling at
        // B5RX: a measurement aid for paired replays): with --replay-inbound,
        // the rewind cost's clock reads (rewind_start, rewind_replay,
        // rewind_end) read this
        // replay's own clock and the capture's reads at those sites are
        // passed over, so a build or a rule whose rewinds differ from the
        // capture's replays it to the end.  Those reads decide only the
        // reach's cap: a replay whose cap does not bind keeps the journal
        // of a strict one.  Off: every read is the capture's, in order.
        bool replay_free_cost_clock = false;
        // --pacer-restart-on-resync (step DX9): the pacer's rule before DX9 -
        // a resync's SessionAssign restarts the pacer's origin where the
        // assignment is handled - for replaying a capture taken by an older
        // build (core_ref_s12 and before): the pacer's clock decisions after
        // a resync are then the capture's.  Off: the phase is kept (as the
        // retail mod's fixed tick keeps it).
        bool pacer_restart_on_resync = false;
        // --join-cue FILE (step DX9, RL1-e's harness: a pre-booted late
        // joiner): the client loads --level right after its engine boots,
        // runs the level's load ticks up to the point a session's anchor
        // starts from, and holds it there; connected, it finds the room but
        // sends its Join only once FILE exists (the harness creates it at the
        // server's all-ready moment), and the SessionStart that follows takes
        // the level already loaded (no reboot, no load: the anchor is the
        // first load step).  So the joiner's SessionReady can reach the
        // server inside the first start_base periods after the all-ready
        // moment.  In a replay the cue counts as there (its Join is the
        // capture's next send either way).  Not with --host.
        std::string join_cue;
        // --join-at-ms MS (step T2): a pre-booted late joiner as --join-cue's,
        // its cue the session clock: MS after the run started (in a
        // coordinated run, one virtual time for every process).  Not with
        // --host or --join-cue.
        uint32_t join_at_ms = 0;
        // --link-event T:KIND=MS[:dur=MS][:dir=up|down|both][:until=T2]
        // (repeatable; step LF, the fast LBM layer): the real-time harness's
        // link event (scripts/arena_map_test.py --event, the same spelling
        // without the client) on this client's end of a coordinated run's
        // link, at its own tick T - KIND step (latency up until T2, or for
        // good), spike (up for what is sent in the next dur ms, default
        // 1000), blackout (nothing for MS), none.
        struct link_action {
            uint32_t tick = 0;
            bool dark = false;   // a blackout of ms, else the latency moved by ms (for dur ms when dur > 0)
            bool up = false, down = false;
            int ms = 0, dur = 0;
            std::string what;
        };
        std::vector<link_action> link_actions;
        // --recipe-frames FILE [--recipe-first-tick S] (step T2): the own
        // ball plays a recipe's frames (scripts/journal_recipe.py; one
        // player's stream) through the core's own-input source (K8): the
        // keys and the camera of every tick the stream covers, counted from
        // the session's first tick S (default: the recipe's source session's,
        // which the driver passes); past it, the poll's.
        std::string recipe_frames;
        int64_t recipe_first_tick = -1;
        // --ready-at-ms MS (step T2, repeatable: one per life, in order; 0: no
        // hold): the life's level load waits until MS after the run started
        // on the session clock, as a player whose machine was still loading -
        // its SessionReady (sent at the anchor) goes then.  A recipe's
        // calibration sets it so the server gives the life the recipe's base.
        std::vector<uint32_t> ready_at_ms;
        // --trace-sends FILE: one line per payload the session flow sends
        // (tick, Steam flags, size, FNV-1a 64), written in a replay too, where
        // nothing reaches the wire: the replay's check of the sends.  Off by
        // default.
        std::string trace_sends;
        // --io-flush MODE | STREAM=MODE[,...] (step IOF): when the I/O
        // strand flushes the log, the journal and the capture (none, batch,
        // record; batch each by default).  Never on the tick thread; no
        // mode changes a byte of any file.
        bmmo::session::io_flush_config io_flush;
        // Step T3 test switches (trafo-replication design 7.3).
        // --no-trafo-cap (H10): the host does not declare the trafo_inputs
        // capability (SessionReady without CAP_TRAFO_INPUTS; a session with
        // the world option refuses it).
        bool no_trafo_cap = false;
        // --ignore-snapshots: every SessionSnapshot dropped unread (snapshots
        // truly off: the server still sends a full one on every body-set
        // change of a snapshots-off session).
        bool ignore_snapshots = false;
        // --trafo-no-resets (H11): the hold's own reset reports are dropped
        // at the host (the activation is cancelled, no input is made) - the
        // owner never resets its pieces, so the server's deadline must.
        bool trafo_no_resets = false;
        // --leave-at TICK, --leave-after-unphys D, --leave-after-trafo D
        // (H8): the client ends its session (and disconnects) at TICK, D
        // ticks after its own ball's first Unphysicalize at or after the
        // --beam tick, or D ticks after it stamped its first own trafo input.
        uint32_t leave_at = 0;
        int64_t leave_after_unphys = -1;
        int64_t leave_after_trafo = -1;
        // --rejoin-at TICK (world-agreement design 7.3 J5, step M0): at TICK
        // the client leaves the room and joins it again on the same
        // connection, in the same tick (room Leave then Join, one reliable
        // lane), keeping its player id; the server late-joins it as a new
        // life.  Once per run.  The journal of the second life is written
        // beside the first, as <stem>.rejoin1<ext>.  Not for the --host
        // (its leave would hand the room over).  --rejoin-at TICK:MS (step
        // TRL): the Join goes MS milliseconds after the Leave instead, on the
        // same connection - the old life gone from the server's world first
        // when MS is long enough (a real reconnect, J > R).
        uint32_t rejoin_at = 0;
        uint32_t rejoin_delay_ms = 0;
        // Step T2 (a recipe's lives): --rejoin-at may come again - the later
        // ones, in order, each armed once the one before has fired.
        std::vector<std::pair<uint32_t, uint32_t>> later_rejoins;
        // --leave-room-at TICK (world-agreement design 7.3 J2/J4, step M0):
        // at TICK the client leaves the room (room Leave), ends its session
        // and exits once the server has taken it out of the room (2 s at
        // most).  Unlike --leave-at, whose process exit leaves the
        // connection to time out (the server holds the leaver's input for
        // seconds before it removes it), the server removes the player at
        // its next tick.
        uint32_t leave_room_at = 0;
        // --exit-level-at TICK (step INT; a test switch): the level left at
        // TICK as retail's OnPreExitLevel leaves it - the exit_level intent
        // recorded and sent (source test_flag), the core ended, the room
        // Leave, then "Exit Level" sent to the vanilla level; the run loop
        // exits once the server has taken this client out, as after
        // --leave-room-at.
        uint32_t exit_level_at = 0;
        // --placement-signature HEX (step S5, sector placement design 7.4
        // "mismatch"; a test switch): the host declares the placement
        // capability and reports HEX as its anchor's placement signature.
        // Since step S6 the host computes the world's signature itself
        // (place_sectors) and HEX replaces it in the report: HEX equal to the
        // server's is the matching control, any other value the mismatch
        // the server must end the session on.  The copies are built (or
        // not) as without it.
        bool placement_signature_given = false;
        uint64_t placement_signature = 0;
        // --sector-at SECTOR:TICK (step S6, sector placement design 7.4;
        // repeatable): this client enters SECTOR at TICK - asked for before
        // the frame that steps TICK, through the core's request_sector like
        // --start-sector, so it is stamped the sector lead ahead and sent as
        // this client's own Sector input.  A test switch: like --start-sector
        // it is not checked against the level's sector count.
        std::vector<std::pair<int, uint32_t>> sector_at;
        // A second and later --beam (step S6: --beam is repeatable): each at
        // its tick, once, after the first --beam and --beam2, one per frame.
        struct beam_spec { double position[3] = {}; uint32_t tick = 0; };
        std::vector<beam_spec> more_beams;
    };

    // The record's keys (scripts/arena_map_test.py write_drive_record) are
    // DirectInput codes, the ones the level's Key Event blocks wait for.
    constexpr int kKeyUp = 200, kKeyDown = 208;
    // The steer: push while |error + damping * rate| exceeds the deadband.
    constexpr double kLaneDamping = 0.8;    // seconds of lateral rate weighed against the error
    constexpr double kLaneDeadband = 0.3;   // metres
    constexpr int kLaneSteerOff = -2;       // keep_lane_key: the steer does not act this frame

    void usage() {
        std::puts("usage: BallanceMMOSessionClient --root <game dir> --server <ip:port> [--name N] [--uuid-seed N] [--level N] [--map FILE]\n"
                  "       [--record <file.bmrc>] [--journal <file.bmjc>] [--join-first | --room <id> | --host --expect N]\n"
                  "       [--seconds S] [--trace] [--no-correct] [--no-rollback] [--pause-at TICK --pause-ms MS | --stall-ms TICK:MS]\n"
                  "       [--play-seconds S] [--notify-tick T ...] (play budget after the first assigned frame; live milestones)\n"
                  "       [--resync-at TICK | --resync-at s<SECTOR>+<TICKS>] [--record-by-tick]\n"
                  "       [--hold-event TYPE:N:MS|TYPE:N:drop]   (the N-th own event of TYPE leaves MS ms late, or never;\n"
                  "                                            TYPE pair: the N-th unphysicalize and its same-stamp physicalize,\n"
                  "                                            MS only)\n"
                  "       [--force-own-move N[:K]]   (test: the first own birth after the anchor moved N ticks late, K ticks after it)\n"
                  "       [--window-origin TICK]   (the window: lines' 60-tick grid starts at TICK)\n"
                  "       [--no-world-check]   (no fork detection reports: CAP_WORLD_CHECK not declared)\n"
                  "       [--inject-fork TICK ENTITY DX[:every]]   (test: ENTITY - a level name, own or p<id> - moved DX m along x\n"
                  "                                        after the step of TICK - :every, of each tick from it - live and\n"
                  "                                        replayed; it may repeat)\n"
                  "       [--inject-until T]   (test: the :every injections end after the step of T; 0 the end)\n"
                  "       [--heal-miss]   (test: every in-place fork heal answered HEAL_MISSED: the server's fallback heals)\n"
                  "       [--reach N]   (the rollback's reach pinned at N ticks, 48..120; default: per client, from the relay lag)\n"
                  "       [--rewind-cost R:P]   (the reach's cap from a fixed rewind cost: R ms of restore, P ms a tick; default measured)\n"
                  "       [--starved-resync-reports N]   (N starved input reports in a row ask for a resync; 0 = never; default 330)\n"
                  "       [--no-telemetry]   (send no SessionTelemetry)\n"
                  "       [--remote-cadence N]   (a remote's correction waits up to N frames after the last input replay; 0 = only while behind)\n"
                  "       [--stall-after-ready MS]   (test: sleep MS ms right after sending SessionReady)\n"
                  "       [--body-set-corrections]   (snapshots off: a body-set change's full snapshot still corrects, as before RC3; the control arm)\n"
                  "       [--accept-protocol N]      (test only: also take a SessionStart of physics protocol N - a reference capture's replay)\n"
                  "       [--capture-cache off|on|verify]   (RC2 (b): the capture's per-body read cache; default on, verify = read anyway and count differences)\n"
                  "       [--sparse-capture N] [--sparse-capture-verify]   (SRT4: every N-th replayed tick recorded whole, default the core's; 1 = every tick; verify = capture anyway and compare each rebased rewind's anchor)\n"
                  "       [--start-sector N] [--beam X Y Z TICK] [--beam2 X Y Z TICK] [--keep-lane Z] [--keep-lane-dwell N]\n"
                  "       [--brake-tap N:P]   (while the record holds UP: DOWN instead for N frames in every P)\n"
                  "       [--keep-lane-tap N:M]   (the steer's key pressed N frames, released M, repeating)\n"
                  "       [--trace-body NAME --trace-ticks A B] [--trace-clock A B] [--trace-restore] [--dump-savestate A B DIR] [--compare-scripts DIR] [--park-births] [--insert-births]\n"
                  "       [--no-savestate] [--savestate-strict]   (the IVP savestate restore; off = the per-body restore)\n"
                  "       [--capture-inbound FILE | --replay-inbound FILE]   (record the inbound messages and clock reads; "
                  "replay them, unpaced, sending nothing)\n"
                  "       [--force-rollback EVERY:DEPTH | --force-rollback-at T:D[,T:D...]]   (diagnostic forced rewinds; -at: T >= D + 2)\n"
                  "       [--reset-level-at T|b+N] [--activate-script NAME:T|NAME:b+N]   (test: once after live tick T or tick base+N,\n"
                  "         send \"Reset Level\" / activate the root script NAME; live only)\n"
                  "       [--replay-free-cost-clock]   (with --replay-inbound: the rewind cost's clock reads are the replay's own)\n"
                  "       [--pacer-restart-on-resync]   (the pre-DX9 pacer: a resync's assignment restarts the pacer's origin;\n"
                  "         to replay a capture of an older build)\n"
                  "       [--join-cue FILE]   (a pre-booted late joiner: --level loaded and held after the boot; the Join\n"
                  "         waits until FILE exists)\n"
                  "       [--join-at-ms MS]   (the same, the Join MS after the run started on the session clock)\n"
                  "       [--ready-at-ms MS]...   (one per life: its level load, and so its SessionReady, waits until MS of the run)\n"
                  "       [--recipe-frames FILE --recipe-first-tick S]   (the own ball plays a recipe's frames, counted\n"
                  "         from the session's first tick S: scripts/journal_recipe.py)\n"
                  "       [--trace-sends FILE]   (every payload sent: tick, flags, size, FNV-1a 64; a replay writes it too)\n"
                  "       [--io-flush MODE | log=MODE,journal=MODE,capture=MODE]   (MODE none|batch|record, default batch: the\n"
                  "         I/O thread's fflush - never, once per written batch, or per log line / journal record / capture pass)\n"
                  "       [--ignore-snapshots] [--no-trafo-cap] [--trafo-no-resets] [--leave-at TICK | --leave-after-unphys D | --leave-after-trafo D]\n"
                  "       [--rejoin-at TICK[:MS]]   (leave the room at TICK and join it again on the same connection, once;\n"
                  "                                  MS: the Join MS milliseconds after the Leave)\n"
                  "       [--leave-room-at TICK]   (leave the room at TICK, end the session and exit once out of the room)\n"
                  "       [--exit-level-at TICK]   (test: leave the level at TICK as retail does - the exit intent, the\n"
                  "         session ended, the room Leave, then Exit Level)\n"
                  "       [--sector-at SECTOR:TICK]...   (enter SECTOR at TICK, an own Sector input; repeatable; --beam is too)\n"
                  "       [--placement-signature HEX]   (test: report HEX as the anchor's placement signature instead of the world's)");
    }

    // The event type names (--hold-event, the own-echo lines) are the core's
    // since E7 (session/lifecycle.hpp).
    using bmmo::session::event_type_name;

    // --link-event's spec (step LF) -> its actions: a step until T2 ends with
    // the latency moved back.
    bool parse_link_event(const std::string& spec, std::vector<arguments::link_action>& out) {
        std::vector<std::string> parts;
        for (size_t at = 0;;) {
            const auto colon = spec.find(':', at);
            parts.push_back(spec.substr(at, colon == std::string::npos ? std::string::npos : colon - at));
            if (colon == std::string::npos) break;
            at = colon + 1;
        }
        if (parts.size() < 2) return false;
        arguments::link_action a;
        a.tick = static_cast<uint32_t>(std::strtoul(parts[0].c_str(), nullptr, 10));
        const auto eq = parts[1].find('=');
        const std::string kind = parts[1].substr(0, eq);
        a.ms = eq == std::string::npos ? 0 : std::atoi(parts[1].c_str() + eq + 1);
        std::string dir = "both";
        uint32_t until = 0;
        for (size_t k = 2; k < parts.size(); ++k) {
            const auto e = parts[k].find('=');
            const std::string key = parts[k].substr(0, e), value = e == std::string::npos ? "" : parts[k].substr(e + 1);
            if (key == "dur") a.dur = std::atoi(value.c_str());
            else if (key == "dir") dir = value;
            else if (key == "until") until = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
            else return false;
        }
        if (dir != "up" && dir != "down" && dir != "both") return false;
        a.up = dir != "down";
        a.down = dir != "up";
        a.what = spec;
        if (kind == "none") return true;
        if (kind == "blackout") { a.dark = true; a.dur = 0; out.push_back(a); return a.ms > 0; }
        if (kind == "spike") { if (a.dur <= 0) a.dur = 1000; out.push_back(a); return true; }
        if (kind != "step") return false;
        a.dur = 0;
        out.push_back(a);
        if (until) {
            auto back = a;
            back.tick = until;
            back.ms = -a.ms;
            back.what = spec + " (its end)";
            out.push_back(back);
        }
        return true;
    }

    bool parse(int argc, char** argv, arguments& out) {
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
            const char* v = nullptr;
            if (arg == "--root") { if (!(v = next())) return false; out.root = v; }
            else if (arg == "--server") { if (!(v = next())) return false; out.server = v; }
            else if (arg == "--name") { if (!(v = next())) return false; out.name = v; }
            else if (arg == "--uuid-seed") { if (!(v = next())) return false; out.uuid_seed = std::strtoull(v, nullptr, 10); }
            else if (arg == "--level") { if (!(v = next())) return false; out.level = std::atoi(v); }
            else if (arg == "--map") { if (!(v = next())) return false; out.map = std::filesystem::absolute(v).string(); }   // the engine chdir's into Bin
            else if (arg == "--record") { if (!(v = next())) return false; out.record = v; }
            else if (arg == "--journal") { if (!(v = next())) return false; out.journal = v; }
            else if (arg == "--replay-scripts") out.replay_scripts = true;
            else if (arg == "--force-rollback") {
                if (!(v = next())) return false;
                const std::string spec = v;
                const size_t colon = spec.find(':');
                out.force_rollback_every = static_cast<uint32_t>(std::atoi(spec.substr(0, colon).c_str()));
                if (colon != std::string::npos)
                    out.force_rollback_depth = static_cast<uint32_t>(std::atoi(spec.substr(colon + 1).c_str()));
                // depth 0 is meaningful and is the sharpest probe there is:
                // restore the record for the CURRENT tick over a world that
                // already holds exactly that state and replay nothing.  A
                // pure capture->restore round trip, so any difference is the
                // write path and not the re-simulation.
            }
            else if (arg == "--force-rollback-at") {   // close-out step S3 (L-S3)
                if (!(v = next())) return false;
                const std::string spec = v;
                size_t at = 0;
                while (at < spec.size()) {
                    const size_t comma = spec.find(',', at);
                    const std::string item = spec.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
                    const size_t colon = item.find(':');
                    if (colon == std::string::npos) return false;
                    const long long t = std::atoll(item.substr(0, colon).c_str()), d = std::atoll(item.substr(colon + 1).c_str());
                    if (d < 0 || t < d + 2) return false;   // force_rewind's own floor
                    out.force_rollback_at[static_cast<uint32_t>(t)] = static_cast<uint32_t>(d);
                    if (comma == std::string::npos) break;
                    at = comma + 1;
                }
            }
            else if (arg == "--non-spawn-first-birth") out.non_spawn_first_birth = true;
            else if (arg == "--reset-level-at" || arg == "--activate-script") {   // close-out step H1
                if (!(v = next())) return false;
                std::string spec = v;
                std::string name;
                if (arg == "--activate-script") {
                    const size_t colon = spec.rfind(':');
                    if (colon == std::string::npos || colon == 0) return false;
                    name = spec.substr(0, colon);
                    spec = spec.substr(colon + 1);
                }
                const bool rel = spec.rfind("b+", 0) == 0;
                const long long t = std::atoll(spec.c_str() + (rel ? 2 : 0));
                if (t < 0) return false;
                if (arg == "--reset-level-at") { out.reset_level_at = t; out.reset_level_rel = rel; }
                else { out.activate_script = name; out.activate_script_at = t; out.activate_script_rel = rel; }
            }
            else if (arg == "--checkpoint-ticks") {
                if (!(v = next())) return false;
                out.checkpoint_ticks = static_cast<uint32_t>(std::max(1, std::atoi(v)));
            }
            else if (arg == "--final-checkpoints") out.final_checkpoints = true;
            else if (arg == "--no-final-checkpoints") out.final_checkpoints = false;
            else if (arg == "--join-first") out.join_first = true;
            else if (arg == "--room") { if (!(v = next())) return false; out.room = static_cast<uint32_t>(std::atoi(v)); }
            else if (arg == "--host") out.host = true;
            else if (arg == "--expect") { if (!(v = next())) return false; out.expect = std::atoi(v); }
            else if (arg == "--seconds") { if (!(v = next())) return false; out.seconds = std::atof(v); }
            else if (arg == "--play-seconds") { if (!(v = next())) return false; out.play_seconds = std::atof(v); }
            else if (arg == "--notify-tick") {
                if (!(v = next())) return false;
                char* end = nullptr;
                const auto tick = std::strtoull(v, &end, 10);
                if (*v == '-' || end == v || *end || tick > UINT32_MAX) return false;
                out.notify_ticks.push_back(static_cast<uint32_t>(tick));
            }
            else if (arg == "--keep-lane") { if (!(v = next())) return false; out.keep_lane = true; out.keep_lane_z = std::atof(v); }
            else if (arg == "--keep-lane-dwell") { if (!(v = next())) return false; out.keep_lane_dwell = std::max(0, std::atoi(v)); }
            else if (arg == "--brake-tap") {
                if (!(v = next())) return false;
                const char* colon = std::strchr(v, ':');
                if (!colon) return false;
                out.brake_tap_n = std::max(0, std::atoi(v));
                out.brake_tap_p = std::max(0, std::atoi(colon + 1));
                if (out.brake_tap_n > 0 && out.brake_tap_p <= out.brake_tap_n) return false;
            }
            else if (arg == "--placement-signature") {
                if (!(v = next())) return false;
                char* end = nullptr;
                out.placement_signature = std::strtoull(v, &end, 16);
                if (!end || end == v || *end) return false;
                out.placement_signature_given = true;
            }
            else if (arg == "--keep-lane-tap") {
                if (!(v = next())) return false;
                const char* colon = std::strchr(v, ':');
                if (!colon) return false;
                out.keep_lane_tap_n = std::max(0, std::atoi(v));
                out.keep_lane_tap_m = std::max(0, std::atoi(colon + 1));
                if (out.keep_lane_tap_n > 0 && out.keep_lane_tap_m <= 0) return false;
            }
            else if (arg == "--trace") out.trace = true;
            else if (arg == "--trace-restore") out.trace_restore = true;
            else if (arg == "--trace-body") { if (!(v = next())) return false; out.trace_body = v; }
            else if (arg == "--trace-ticks") {
                if (!(v = next())) return false;
                out.trace_from = static_cast<uint32_t>(std::atoi(v));
                if (!(v = next())) return false;
                out.trace_until = static_cast<uint32_t>(std::atoi(v));
            }
            else if (arg == "--dump-savestate") {
                if (!(v = next())) return false;
                out.dump_savestate_from = static_cast<uint32_t>(std::atoi(v));
                if (!(v = next())) return false;
                out.dump_savestate_until = static_cast<uint32_t>(std::atoi(v));
                if (!(v = next())) return false;
                out.dump_savestate_dir = v;
            }
            else if (arg == "--park-births") out.park_births = true;
            else if (arg == "--no-trafo-catchup") out.trafo_catchup = false;
            else if (arg == "--no-world-check") out.world_check = false;
            else if (arg == "--inject-fork") {
                bmmo::session::core_config::inject_fork_spec spec;
                if (!(v = next())) return false;
                const long long tick = std::atoll(v);
                if (!(v = next())) return false;
                spec.entity = v;
                if (!(v = next())) return false;
                const std::string dx = v;
                spec.dx = std::atof(dx.c_str());
                const auto colon = dx.find(':');
                if (colon != std::string::npos) {
                    if (dx.substr(colon + 1) != "every") return false;
                    spec.every = true;
                }
                if (tick < 0 || spec.entity.empty()) return false;
                spec.tick = static_cast<uint32_t>(tick);
                out.inject_fork.push_back(std::move(spec));
            }
            else if (arg == "--inject-until") { if (!(v = next())) return false; out.inject_until = static_cast<uint32_t>(std::strtoul(v, nullptr, 10)); }
            else if (arg == "--heal-miss") out.heal_miss = true;
            else if (arg == "--insert-births") out.insert_births = true;
            else if (arg == "--compare-scripts") {
                if (!(v = next())) return false;
                out.compare_scripts_dir = v;
            }
            else if (arg == "--trace-clock") {
                if (!(v = next())) return false;
                out.trace_clock_from = static_cast<uint32_t>(std::atoi(v));
                if (!(v = next())) return false;
                out.trace_clock_until = static_cast<uint32_t>(std::atoi(v));
            }
            else if (arg == "--no-restore-recheck") out.restore_recheck = false;
            else if (arg == "--no-restore-impulses") out.restore_impulses = false;
            else if (arg == "--no-restore-quats") out.restore_quaternions = false;
            else if (arg == "--restore-clock") out.restore_clock = true;
            else if (arg == "--no-restore-calm") out.restore_calm = false;
            else if (arg == "--no-restore-unit") out.restore_unit = false;
            else if (arg == "--no-restore-contacts") out.restore_contacts = false;
            else if (arg == "--two-pass-recheck") out.two_pass_recheck = true;
            else if (arg == "--contact-flags") { if (!(v = next())) return false; out.contact_flags = static_cast<uint32_t>(std::atoi(v)); }
            else if (arg == "--no-sleep-as-recorded") out.sleep_as_recorded = false;
            else if (arg == "--no-script-replay") out.script_replay = false;
            else if (arg == "--no-savestate") out.savestate = false;
            else if (arg == "--script-diff-logs") { if (!(v = next())) return false; out.script_diff_logs = static_cast<uint32_t>(std::atoi(v)); }
            else if (arg == "--savestate-strict") out.savestate_strict = true;
            else if (arg == "--trace-plan") out.trace_plan = true;
            else if (arg == "--remote-births-parked") out.remote_births_parked = true;
            else if (arg == "--own-births-parked") out.own_births_parked = true;
            else if (arg == "--no-own-birth-move") out.own_birth_move = false;
            else if (arg == "--starved-resync-reports") {
                if (!(v = next())) return false;
                out.starved_resync_reports = static_cast<uint32_t>(std::max(0, std::atoi(v)));
            }
            else if (arg == "--no-telemetry") out.telemetry = false;
            else if (arg == "--remote-cadence") {
                if (!(v = next())) return false;
                out.remote_cadence_frames = static_cast<uint32_t>(std::max(0, std::atoi(v)));
            }
            else if (arg == "--stall-after-ready") {
                if (!(v = next())) return false;
                out.stall_after_ready_ms = std::max(0, std::atoi(v));
            }
            else if (arg == "--no-correct") out.correct = false;
            else if (arg == "--no-rollback") out.rollback = false;
            else if (arg == "--boot-ticks") { if (!(v = next())) return false; out.boot_ticks = std::atoi(v); }
            else if (arg == "--pause-at") { if (!(v = next())) return false; out.pause_at = std::atoll(v); }
            else if (arg == "--pause-ms") { if (!(v = next())) return false; out.pause_ms = std::atoi(v); }
            else if (arg == "--record-by-tick") out.record_by_tick = true;
            else if (arg == "--resync-at") {
                if (!(v = next())) return false;
                const std::string spec = v;
                if (!spec.empty() && spec[0] == 's') {
                    const size_t plus = spec.find('+');
                    if (plus == std::string::npos) return false;
                    out.resync_at_sector = std::atoi(spec.substr(1, plus - 1).c_str());
                    out.resync_at_offset = static_cast<uint32_t>(std::atoi(spec.substr(plus + 1).c_str()));
                    if (out.resync_at_sector <= 0) return false;
                } else {
                    out.resync_at = std::atoll(v);
                }
            }
            else if (arg == "--stall-ms") {
                if (!(v = next())) return false;
                const std::string spec = v;
                const size_t colon = spec.find(':');
                if (colon == std::string::npos) return false;
                out.pause_at = std::atoll(spec.substr(0, colon).c_str());
                out.pause_ms = std::atoi(spec.substr(colon + 1).c_str());
                out.stall_named = true;
            }
            else if (arg == "--rewind-cost") {
                if (!(v = next())) return false;
                bmmo::session::rewind_cost_model m;
                if (std::sscanf(v, "%lf:%lf", &m.restore_ms, &m.replay_ms_per_tick) != 2 || m.restore_ms < 0.0
                        || m.replay_ms_per_tick <= 0.0)
                    return false;
                out.rewind_cost = m;
            }
            else if (arg == "--reach") {
                if (!(v = next())) return false;
                out.reach_ticks = static_cast<uint32_t>(std::max(0, std::atoi(v)));
            }
            else if (arg == "--window-origin") {
                if (!(v = next())) return false;
                const long long origin = std::atoll(v);
                out.window_shift = static_cast<uint32_t>((((origin - 1) % 60) + 60) % 60);
            }
            else if (arg == "--hold-event") {
                if (!(v = next())) return false;
                if (!bmmo::session::parse_event_hold(v, out.hold_event)) return false;
            }
            else if (arg == "--force-own-move") {
                // N[:K] (FULL step R6H)
                if (!(v = next())) return false;
                const std::string spec = v;
                const size_t colon = spec.find(':');
                const long n = std::atol(spec.c_str());
                const long k = colon == std::string::npos ? 0 : std::atol(spec.c_str() + colon + 1);
                if (n < 1 || n > 1000 || k < 0 || k > 1000) return false;
                out.force_own_move = static_cast<uint32_t>(n);
                out.force_own_move_after = static_cast<uint32_t>(k);
            }
            else if (arg == "--capture-inbound") { if (!(v = next())) return false; out.capture_inbound = v; }
            else if (arg == "--replay-inbound") { if (!(v = next())) return false; out.replay_inbound = v; }
            else if (arg == "--coordinator") { if (!(v = next())) return false; out.coordinator = v; }
            else if (arg == "--replay-free-cost-clock") out.replay_free_cost_clock = true;
            else if (arg == "--pacer-restart-on-resync") out.pacer_restart_on_resync = true;
            else if (arg == "--join-cue") { if (!(v = next())) return false; out.join_cue = v; }
            else if (arg == "--link-event") {
                if (!(v = next()) || !parse_link_event(v, out.link_actions)) return false;
            }
            else if (arg == "--join-at-ms") { if (!(v = next())) return false; out.join_at_ms = static_cast<uint32_t>(std::strtoul(v, nullptr, 10)); }
            else if (arg == "--recipe-frames") { if (!(v = next())) return false; out.recipe_frames = v; }
            else if (arg == "--recipe-first-tick") { if (!(v = next())) return false; out.recipe_first_tick = std::strtoll(v, nullptr, 10); }
            else if (arg == "--ready-at-ms") { if (!(v = next())) return false; out.ready_at_ms.push_back(static_cast<uint32_t>(std::strtoul(v, nullptr, 10))); }
            else if (arg == "--trace-sends") { if (!(v = next())) return false; out.trace_sends = v; }
            else if (arg == "--io-flush") {
                if (!(v = next()) || !bmmo::session::parse_io_flush_config(v, out.io_flush)) return false;
            }
            else if (arg == "--start-sector") { if (!(v = next())) return false; out.start_sector = std::atoi(v); }
            else if (arg == "--no-trafo-cap") out.no_trafo_cap = true;
            else if (arg == "--ignore-snapshots") out.ignore_snapshots = true;
            else if (arg == "--body-set-corrections") out.body_set_corrections = true;
            else if (arg == "--capture-cache") {
                if (!(v = next())) return false;
                using mode = bmmo::session::rollback_engine::capture_cache_mode;
                const std::string m = v;
                if (m == "off") out.capture_cache = mode::off;
                else if (m == "on") out.capture_cache = mode::on;
                else if (m == "verify") out.capture_cache = mode::verify;
                else return false;
            }
            else if (arg == "--sparse-capture") { if (!(v = next())) return false; out.sparse_capture = static_cast<uint32_t>(std::strtoul(v, nullptr, 10)); }
            else if (arg == "--sparse-capture-verify") out.sparse_capture_verify = true;
            else if (arg == "--accept-protocol") { if (!(v = next())) return false; out.accept_protocol = static_cast<uint32_t>(std::strtoul(v, nullptr, 10)); }
            else if (arg == "--trafo-no-resets") out.trafo_no_resets = true;
            else if (arg == "--leave-at") { if (!(v = next())) return false; out.leave_at = static_cast<uint32_t>(std::strtoul(v, nullptr, 10)); }
            else if (arg == "--rejoin-at") {
                if (!(v = next())) return false;
                char* end = nullptr;
                const auto at = static_cast<uint32_t>(std::strtoul(v, &end, 10));
                const uint32_t delay = end && *end == ':' ? static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 10)) : 0;
                if (out.rejoin_at == 0) { out.rejoin_at = at; out.rejoin_delay_ms = delay; }
                else out.later_rejoins.emplace_back(at, delay);
            }
            else if (arg == "--leave-room-at") { if (!(v = next())) return false; out.leave_room_at = static_cast<uint32_t>(std::strtoul(v, nullptr, 10)); }
            else if (arg == "--exit-level-at") { if (!(v = next())) return false; out.exit_level_at = static_cast<uint32_t>(std::strtoul(v, nullptr, 10)); }
            else if (arg == "--leave-after-unphys") { if (!(v = next())) return false; out.leave_after_unphys = std::atoll(v); }
            else if (arg == "--leave-after-trafo") { if (!(v = next())) return false; out.leave_after_trafo = std::atoll(v); }
            else if (arg == "--beam2") {
                for (int k = 0; k < 3; ++k) {
                    if (!(v = next())) return false;
                    out.beam2_position[k] = std::atof(v);
                }
                if (!(v = next())) return false;
                out.beam2_tick = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
                out.beam2 = true;
            }
            else if (arg == "--beam") {
                // The first --beam keeps its own fields (--leave-after-unphys
                // counts from its tick); a later one is appended (step S6).
                arguments::beam_spec b;
                for (int k = 0; k < 3; ++k) {
                    if (!(v = next())) return false;
                    b.position[k] = std::atof(v);
                }
                if (!(v = next())) return false;
                b.tick = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
                if (!out.beam) {
                    for (int k = 0; k < 3; ++k) out.beam_position[k] = b.position[k];
                    out.beam_tick = b.tick;
                    out.beam = true;
                } else {
                    out.more_beams.push_back(b);
                }
            }
            else if (arg == "--sector-at") {
                if (!(v = next())) return false;
                const char* colon = std::strchr(v, ':');
                if (!colon) return false;
                const int sector = std::atoi(v);
                if (sector < 1) return false;
                out.sector_at.emplace_back(sector, static_cast<uint32_t>(std::strtoul(colon + 1, nullptr, 10)));
            }
            else return false;
        }
        if (out.root.empty()) return false;
        if (!std::isfinite(out.seconds) || out.seconds <= 0 || !std::isfinite(out.play_seconds)
                || out.play_seconds < 0) return false;
        std::sort(out.notify_ticks.begin(), out.notify_ticks.end());
        out.notify_ticks.erase(std::unique(out.notify_ticks.begin(), out.notify_ticks.end()), out.notify_ticks.end());
        if (!out.capture_inbound.empty() && !out.replay_inbound.empty()) return false;
        if (out.force_rollback_every != 0 && !out.force_rollback_at.empty()) return false;   // one forced-rewind mode
        if (!out.join_cue.empty() && out.host) return false;   // step DX9: the host makes the room
        if (out.join_at_ms && (out.host || !out.join_cue.empty())) return false;   // step T2: one cue
        if (!out.coordinator.empty() && !out.replay_inbound.empty()) return false;   // step T3: a replay runs alone
        if (!out.link_actions.empty() && out.coordinator.empty()) return false;   // step LF: coordinated only
        std::stable_sort(out.link_actions.begin(), out.link_actions.end(),
                         [](const auto& a, const auto& b) { return a.tick < b.tick; });
        if (!out.recipe_frames.empty() && out.recipe_first_tick < 0) return false;   // step T2: the driver says S
        if (!out.host && !out.join_first && out.room == 0) out.join_first = true;
        return true;
    }

    // Step SIO (session I/O off the tick thread; world-agreement-gaps-design.md,
    // "As built (steps SIO, IOF)"): the client's one-thread I/O pool, which
    // writes the journal, the capture and this log, and the log's writer.
    // The log goes to stdout in the order it was logged, written by the
    // pool's strand, never flushed on the tick thread; the strand flushes it
    // as --io-flush log=MODE says (step IOF, the user's decision of
    // 2026-10-29: batch by default - one fflush per written batch, so a live
    // reader such as arena_map_test.py's LogWatch sees each line within one
    // batch; none = SIO's buffer-sized steps).  Before start_session_io() and
    // after the log is closed (static destruction), a line is written and
    // flushed here as before.  Static, pool first: the log is destroyed (and
    // drained) first, then the pool runs what is still queued and joins -
    // also on std::exit.
    struct session_io {
        std::unique_ptr<bmmo::session::io_pool> pool;
        std::mutex log_mutex;
        bmmo::session::io_queue log;
        uint64_t log_dropped = 0;   // bytes of lines refused by a full log queue
    };
    session_io& session_io_state() {
        static session_io instance;
        return instance;
    }
    // A stdout that takes nothing for minutes must not grow without bound.
    constexpr uint64_t kLogMaxQueued = 16ull << 20;

    void start_session_io() {
        auto& io = session_io_state();
        io.pool = std::make_unique<bmmo::session::io_pool>(1);
        std::lock_guard lk(io.log_mutex);
        io.log.open_stream(stdout, io.pool->strand(), kLogMaxQueued, bmmo::session::io_flush::batch);
    }

    // Step IOF: the log is open before the command line is read; its
    // --io-flush mode applies from the next batch.
    void set_log_flush(bmmo::session::io_flush mode) {
        auto& io = session_io_state();
        std::lock_guard lk(io.log_mutex);
        io.log.set_flush(mode);
    }

    // A new strand of the client's I/O pool for one file (empty before
    // start_session_io: that file is written on the calling thread).
    bmmo::session::io_poster session_io_strand() {
        auto& io = session_io_state();
        return io.pool ? io.pool->strand() : bmmo::session::io_poster{};
    }

    // The crash handlers' drain (crash_report.hpp set_crash_drain).
    void drain_session_io() { bmmo::session::io::drain_all(std::chrono::milliseconds(1000)); }

    void write_log_line(std::string line) {
        auto& io = session_io_state();
        std::lock_guard lk(io.log_mutex);
        if (!io.log.is_open()) {
            std::fputs(line.c_str(), stdout);
            std::fflush(stdout);
            return;
        }
        if (io.log_dropped != 0) {
            const std::string notice = "[log] " + std::to_string(io.log_dropped)
                                     + " bytes of log lines dropped: the log writer's queue was full\n";
            if (io.log.append(notice)) io.log_dropped = 0;
        }
        const size_t size = line.size();
        if (!io.log.append(std::move(line))) io.log_dropped += size;
    }

    void logf(const char* format, ...) {
        char stack[1024];
        va_list args;
        va_start(args, format);
        va_list copy;
        va_copy(copy, args);
        const int n = std::vsnprintf(stack, sizeof(stack), format, args);
        va_end(args);
        std::string line;
        if (n < 0) {
            line = format;
        } else if (static_cast<size_t>(n) < sizeof(stack)) {
            line.assign(stack, static_cast<size_t>(n));
        } else {
            line.resize(static_cast<size_t>(n) + 1);
            std::vsnprintf(line.data(), line.size(), format, copy);
            line.resize(static_cast<size_t>(n));
        }
        va_end(copy);
        line += '\n';
        write_log_line(std::move(line));
    }

    // One line written as it is, as logf writes a formatted one: the shared
    // core's log operation (it formats the text itself).
    void log_line(const std::string& text) {
        write_log_line(text + '\n');
    }

    // The wire recipe in the bridge's shape: shared with the core's journal
    // (session/bridge_recipe.hpp, moved there at step E2).
    using bmmo::session::to_bridge_recipe;

    // An entity's world matrix from a Physicalize's pose: host support
    // (game/session_host_support.hpp, moved there at step E9).
    using bmmo::game::matrix_from_pose;

    struct ball_row {
        std::string name;
        float friction = 0, elasticity = 0, mass = 0, linear_damp = 0, rot_damp = 0, force = 0;
    };

    class session_client;

    // Own-ball Physicalize capture (design 9.10): a PreSimulate callback
    // anchored to Ball Navigation, like physics_world::tick_callback - the
    // container executes it immediately (this only arms it) and again from
    // inside Simulate(), after this tick's scripts and before the PSIs, which
    // is when the retail script's Physicalize block (if it ran this tick) has
    // already created the body and nothing has moved it yet.  Execute() is
    // defined after session_client (it needs the full class).
    class own_physicalize_callback final : public PhysicsCallback {
    public:
        own_physicalize_callback(CKIpionManager* manager, CKBehavior* behavior, session_client* client,
                                 uint64_t serial, uint32_t tick)
            : PhysicsCallback(manager, behavior, 2), client_(client), serial_(serial), tick_(tick) {}
        int Execute() override;
    private:
        session_client* client_;
        uint64_t serial_;   // the live tick it was armed for (session_client::live_tick_serial_)
        uint32_t tick_;     // the session tick that live tick steps
        bool armed_ = false;
    };

    // Step OWNB (SFD (A)): the headless form of BMLPlus's OnPhysicalize, which
    // the retail mod's birth cell rides on (core_host.cpp
    // core_host_on_physicalize): every Physicalize block of the level runs
    // through this function, which lets the client move the own ball's entity
    // to its birth cell BEFORE the block makes the body from the entity's
    // matrix, as the retail host does.  Moving the body afterwards (the old
    // capture_own_physicalize) was a beam of a fresh body: IVP added the 4.2 m
    // to its hull manager and rechecked its overlap element, so every own ball
    // of join order 1-3 began with other collision bookkeeping than the
    // server's clone and every mirror, which are made at the offset pose.  The
    // original function is the prototype's (one for every block); the client
    // is the one session running in this process.
    int own_physicalize_hook(const CKBehaviorContext& context);
    CKBEHAVIORFCT g_physicalize_original = nullptr;
    session_client* g_physicalize_client = nullptr;
    const CKGUID kPhysicalizeGuid(0x7522370e, 0x37ec15ec);   // physics_RT Behaviors/Physicalize.cpp

    class session_client : public role {
        // Needs capture_own_physicalize() (design 9.10); kept private like the
        // rest of the frame-loop internals.
        friend class own_physicalize_callback;
        friend int own_physicalize_hook(const CKBehaviorContext& context);
    public:
        // GNS's transport for a client on the network; none for a coordinated
        // run (open_inbound sets the coordinator's).
        explicit session_client(arguments args) : role(network_transport(args)), args_(std::move(args)) {}
        static std::unique_ptr<bmmo::net::transport> network_transport(const arguments& args) {
#if BMMO_WITHOUT_GNS
            (void) args;
            return nullptr;
#else
            return args.coordinator.empty() ? bmmo::net::gns::make_transport() : nullptr;
#endif
        }
        // Step S6: the copies go before the engine (release_placement).
        ~session_client() {
            transport_.reset();   // step T1c: a remote transport closes the virtual clock, a member of ours
            if (g_physicalize_client == this) g_physicalize_client = nullptr;
            release_proximity("the client exits");
            release_placement("the client exits");
        }
        // make_platform() hands core_ lambdas that hold `this`: a moved (or
        // copied) client would leave them calling into the old object.
        session_client(session_client&&) = delete;
        session_client& operator=(session_client&&) = delete;

        // A fresh engine at the main menu.  Also used when a session starts
        // while the previous level is still loaded (host restart): the menu
        // driver needs the main menu, so the whole composition is rebooted.
        bool boot_engine() {
            bmmo::sim::engine_options eo;
            eo.game_root = args_.root;
            eo.map_file = args_.map;   // step CMAP: a custom map in --level's slot
            eo.log = [](const std::string& text) { logf("[engine] %s", text.c_str()); };
            std::string error;
            release_proximity("the engine reboots");
            release_placement("the engine reboots");
            mirror_clones_.clear();   // step BMX: the clones go with the old context
            engine_.reset();
            engine_ = bmmo::sim::headless_engine::create(eo, error);
            if (!engine_) { logf("engine: %s", error.c_str()); return false; }
            if (!engine_->load_composition(error)) { logf("composition: %s", error.c_str()); return false; }
            // Step FIN: Level_Finish goes to All_Gameplay; keep its last frame's messages.
            if (auto* gameplay = static_cast<CKBeObject*>(engine_->context()->GetObjectByNameAndParentClass(
                    const_cast<CKSTRING>("All_Gameplay"), CKCID_BEOBJECT, nullptr)))
                gameplay->SetAsWaitingForMessages();
            for (int i = 0; i < args_.boot_ticks; ++i)
                if (!engine_->tick(error)) { logf("boot tick: %s", error.c_str()); return false; }
            bmmo::physics::drain_event_log(engine_->physics());
            // Step DCL: the event log's diagnostic entries (birth, revived,
            // frozen, force, constraint) are read by nothing here
            // (drain_body_events takes the recipes, creations, deletions and
            // script wake-ups): recorded only under --trace.
            bmmo::physics::set_event_log_diagnostics(args_.trace);
            return true;
        }

        bool boot() {
            std::string error;
            if (!boot_engine()) return false;
            if (!args_.record.empty()) {
                if (!record_.load(args_.record, error)) { logf("record: %s", error.c_str()); return false; }
                logf("record: level=%d frames=%zu", record_.header.level, record_.frames.size());
            }
            logf("engine booted (%llu ticks)", static_cast<unsigned long long>(engine_->ticks()));
            if (cued_join() && !preload_level()) return false;
            if (!args_.recipe_frames.empty() && !load_recipe(error)) { logf("recipe: %s", error.c_str()); return false; }
            return true;
        }

        // Step T2: the recipe's frames, as the own-input source (K8).  The
        // stream (scripts/journal_recipe.py): "BMRF", u32 version 1, records
        // of u32 tick (from the session's first tick), u32 count, u8 keys,
        // u8 nav_active, f32 camera rows [3][3].
        struct recipe_run { uint32_t tick = 0, count = 0; bmmo::session::input_frame frame; };
        bool load_recipe(std::string& error) {
            std::ifstream in(args_.recipe_frames, std::ios::binary);
            char magic[4] = {};
            uint32_t version = 0;
            if (!in.read(magic, 4) || std::memcmp(magic, "BMRF", 4) != 0 || !in.read(reinterpret_cast<char*>(&version), 4)
                    || version != 1) {
                error = args_.recipe_frames + ": not a version 1 recipe frame stream";
                return false;
            }
            for (;;) {
                recipe_run r;
                uint8_t nav = 0;
                float cam[9] = {};
                if (!in.read(reinterpret_cast<char*>(&r.tick), 4)) break;
                if (!in.read(reinterpret_cast<char*>(&r.count), 4) || !in.read(reinterpret_cast<char*>(&r.frame.keys), 1)
                        || !in.read(reinterpret_cast<char*>(&nav), 1) || !in.read(reinterpret_cast<char*>(cam), sizeof(cam))
                        || r.count == 0 || (!recipe_.empty() && r.tick < recipe_.back().tick + recipe_.back().count)) {
                    error = args_.recipe_frames + ": a broken record after " + std::to_string(recipe_.size());
                    return false;
                }
                for (int k = 0; k < 3; ++k) {
                    r.frame.cam_right[k] = cam[k];
                    r.frame.cam_up[k] = cam[3 + k];
                    r.frame.cam_dir[k] = cam[6 + k];
                }
                r.frame.flags = nav ? bmmo::session::INPUT_FLAG_NAV_ACTIVE : 0;   // kept; the core takes the world's
                recipe_.push_back(r);
            }
            const auto first = static_cast<uint32_t>(args_.recipe_first_tick);
            core_.set_own_input_source([this, first](uint32_t tick, bmmo::session::input_frame& frame) {
                if (tick < first) return false;
                const uint32_t at = tick - first;
                const auto it = std::upper_bound(recipe_.begin(), recipe_.end(), at,
                                                 [](uint32_t t, const recipe_run& r) { return t < r.tick; });
                if (it == recipe_.begin()) return false;
                const auto& r = *std::prev(it);
                if (at >= r.tick + r.count) return false;
                frame = r.frame;
                return true;
            });
            logf("recipe: %zu runs from %s, ticks counted from session tick %u", recipe_.size(), args_.recipe_frames.c_str(),
                 first);
            return true;
        }

        // A pre-booted late joiner (--join-cue FILE, --join-at-ms MS).
        bool cued_join() const { return !args_.join_cue.empty() || args_.join_at_ms > 0; }

        // --join-cue (step DX9): begin_session's level request and load_step's
        // loading ticks, before any session - the level-file counters
        // recorded on first sight the same way - stopping where load_step
        // would anchor (Gameplay_Ingame active).  Nothing ticks the engine
        // while the client is idle, so the level stands there until the
        // SessionStart takes it (begin_session).  The trafo reference is the
        // anchor's capture (capture_trafo_reference("the anchor")): no tick
        // runs between.
        bool preload_level() {
            std::string error;
            engine_->clear_keys();
            engine_->request_level(args_.level);
            level_sequencers_.clear();
            level_proximities_.clear();
            int waited = 0;
            while (!bmmo::game::script_active(engine_->context(), "Gameplay_Ingame")) {
                if (!engine_->level_request().error.empty()) {
                    logf("--join-cue: level request failed: %s", engine_->level_request().error.c_str());
                    return false;
                }
                bmmo::game::capture_level_file_counters(engine_->context(), level_sequencers_, level_proximities_,
                                                        [](const std::string& line) { logf("%s", line.c_str()); });
                if (++waited > args_.anchor_timeout) { logf("--join-cue: Gameplay_Ingame never activated"); return false; }
                if (!engine_->tick(error)) { logf("--join-cue: tick failed: %s", error.c_str()); return false; }
            }
            preloaded_level_ = args_.level;
            logf("--join-cue: level %d loaded ahead (%d load ticks) and held; the Join waits for %s", args_.level, waited,
                 args_.join_at_ms ? (std::to_string(args_.join_at_ms) + " ms of the run").c_str() : args_.join_cue.c_str());
            return true;
        }

        // --join-cue (step DX9): the cue file is there (always, in a replay).
        bool join_cue_given() {
            if (inbound_.replaying()) return true;
            if (args_.join_at_ms)
                return wall_now(bmmo::sim::wall_site::run_report) - run_started_ >= std::chrono::milliseconds(args_.join_at_ms);
            std::error_code ec;
            return std::filesystem::exists(args_.join_cue, ec);
        }

        bool connect() {
            // BMMO_FAKE_LAG_MS=<one way ms>: reproduce a distant server against
            // a local one, so the server's own logs are at hand.
            if (const char* lag = std::getenv("BMMO_FAKE_LAG_MS"); lag && *lag) {
                const int32_t ms = static_cast<int32_t>(std::atoi(lag));
                transport_->set_fake_lag(bmmo::net::transport::direction::send, ms);
                transport_->set_fake_lag(bmmo::net::transport::direction::recv, ms);
                logf("fake packet lag: %d ms each way (round trip %d ms)", ms, ms * 2);
            }
            connection_ = transport_->connect(args_.server);
            if (connection_ == bmmo::net::kInvalidConnection) { logf("bad server address %s", args_.server.c_str()); return false; }
            return true;
        }

        int exit_code() const {
            if (inbound_failed_) return 3;
            if (play_limit_failed_) return 5;
            // Step F0 (review): a --rejoin-at whose Join the server refused
            // never had its next life - not a pass.
            if (rejoin_refused_) return 4;
            const auto& st = core_.own_correction_stats();
            return (st.blended + st.hard + st.unmatched) == 0 ? 0 : 2;
        }

        // ------------------------------------------------------------ role
        void run() override {
            // Step T1c: the run starts; this loop is the one participant.
            if (remote_) remote_->start(1, [this] { running_ = false; });
            sync_report_clock();
            const auto started = wall_now(bmmo::sim::wall_site::run_start);
            run_started_ = started;
            mark_running();
            const char* stopped = "the client stopped";
            while (running_) {
                if (!inbound_pass()) { stopped = "the inbound capture ended"; break; }
                update();
                release_held_events();
                // --leave-room-at (step M0): out of the room, or 2 s after the Leave.
                if (room_left_ && (!in_room_ || wall_now(bmmo::sim::wall_site::run_report) - room_left_at_
                                                    > std::chrono::seconds(2))) {
                    logf("--leave-room-at: %s; exiting", in_room_ ? "no room state within 2 s" : "out of the room");
                    ended_ = true;
                }
                // --rejoin-at TICK:MS (step TRL): the delayed Join.
                if (rejoin_join_pending_ && wall_now(bmmo::sim::wall_site::run_report) >= rejoin_join_due_) {
                    rejoin_join_pending_ = false;
                    logf("--rejoin-at: joining room %u again (%u ms after the Leave)", room_id_, rejoin_join_delay_ms_);
                    room_request(bmmo::room::action::Join, room_id_);
                }
                // --join-cue (step DX9): the pre-booted joiner's Join, on the cue.
                if (cued_join() && !cue_joined_ && cue_room_ != 0 && !in_room_ && join_cue_given()) {
                    cue_joined_ = true;
                    join_sent_ = true;
                    logf("--join-cue: the cue is there: joining room %u", cue_room_);
                    room_request(bmmo::room::action::Join, cue_room_);
                }
                if (ended_) { stopped = "the client ended the session"; break; }
                const auto limit_now = wall_now(bmmo::sim::wall_site::run_limit);
                if (play_started_ && std::chrono::duration<double>(limit_now - *play_started_).count() >= args_.play_seconds) {
                    logf("play time limit reached (%.3f s after the first assigned frame)",
                         std::chrono::duration<double>(limit_now - *play_started_).count());
                    stopped = "the client's play time limit was reached";
                    break;
                }
                if (std::chrono::duration<double>(limit_now - started).count() > args_.seconds) {
                    logf("time limit reached");
                    play_limit_failed_ = args_.play_seconds > 0;
                    stopped = "the client's time limit was reached";
                    break;
                }
                switch (core_.session_phase()) {
                case phase::idle:
                    wall_sleep(bmmo::session::clock_site::wait_idle, std::chrono::milliseconds(5));
                    break;
                case phase::loading:
                    // --ready-at-ms (step T2): this life's load waits for its time.
                    if (ready_hold_ms_ && wall_now(bmmo::sim::wall_site::run_report) - run_started_
                                              < std::chrono::milliseconds(ready_hold_ms_)) {
                        wall_sleep(bmmo::session::clock_site::wait_idle, std::chrono::milliseconds(5));
                        break;
                    }
                    ++flow_steps_;
                    load_step();
                    // (a recipe's run: when this life anchored - its SessionReady went - for the calibration)
                    if (!args_.ready_at_ms.empty() && core_.session_phase() != phase::loading)
                        logf("--ready-at-ms: life %zu anchored at %.1f ms of the run", lives_begun_,
                             std::chrono::duration<double, std::milli>(wall_now(bmmo::sim::wall_site::run_report)
                                                                       - run_started_).count());
                    break;
                case phase::running:
                    pace_and_frame();
                    break;
                }
                const auto now = wall_now(bmmo::sim::wall_site::run_report);
                if (play_frame_seen_ && !play_started_) {
                    play_started_ = now;
                    logf("play time started after %.3f s of startup; budget %.3f s",
                         std::chrono::duration<double>(now - started).count(), args_.play_seconds);
                }
                if (now - last_report_ > std::chrono::seconds(5)) {
                    last_report_ = now;
                    report();
                }
            }
            // The server sees the member go now, not after the wind-down below
            // and the engine's teardown (BW20: about 2 s in which the server
            // substituted every frame of a client that had stopped and re-sent
            // it its whole history every tick).
            if (connection_ != bmmo::net::kInvalidConnection && !inbound_.replaying()) {
                transport_->close(connection_, 0, stopped, true);
                connection_ = bmmo::net::kInvalidConnection;
            }
            // A session still running when the client goes down says so in its
            // box rather than just stopping mid-file.
            core_.retire_final_checkpoints(stopped);
            // Step JNL: the status line's counters into the box before it
            // closes (report() prints the line from the same state).
            core_.settle_script_diffs();
            core_.journal_status(counters(), true);
            core_.journal().close(stopped);
            report();
            finish_inbound();
        }

        // --capture-inbound / --replay-inbound (inbound_capture.hpp).  Opened
        // before the engine boots: the engine changes the working directory.
        bool open_inbound(const std::string& command_line) {
            std::string error;
            if (!args_.coordinator.empty()) {   // step T1c
                auto clock = std::make_unique<bmmo::session::virtual_clock>();
                auto remote = std::make_unique<bmmo::net::remote_transport>(*clock);
                if (!remote->open(args_.coordinator, 1, args_.name, error)) {
                    logf("coordinator: %s", error.c_str());
                    return false;
                }
                remote_ = remote.get();
                clock_owned_ = std::move(clock);
                clock_ = clock_owned_.get();
                transport_ = std::move(remote);
                logf("coordinator: a coordinated run through %s (process %u)", args_.coordinator.c_str(), remote_->index());
            }
            const int64_t den = static_cast<int64_t>(clock_type::period::den / clock_type::period::num);
            if (!args_.capture_inbound.empty()) {
                if (!inbound_.open_capture(args_.capture_inbound, command_line, den, error, session_io_strand(),
                                           args_.io_flush.capture)) {
                    logf("capture-inbound: %s", error.c_str());
                    return false;
                }
                // Step T3: around the clock there is (a coordinated run's: kept in inner_clock_).
                inner_clock_ = std::move(clock_owned_);
                clock_owned_ = std::make_unique<bmmo::session::recording_clock>(*clock_, inbound_);
                clock_ = clock_owned_.get();
                transport_ = std::make_unique<bmmo::session::recording_transport>(std::move(transport_), inbound_);
                logf("capture-inbound: recording to %s", args_.capture_inbound.c_str());
            } else if (!args_.replay_inbound.empty()) {
                if (!inbound_.open_replay(args_.replay_inbound, den, error)) {
                    logf("replay-inbound: %s", error.c_str());
                    return false;
                }
                const auto diverged = [this](const std::string& why) { inbound_diverged(why); };
                clock_owned_ = std::make_unique<bmmo::session::replay_clock>(inbound_, bmmo::session::real_session_clock(),
                                                                            diverged);
                clock_ = clock_owned_.get();
                transport_ = std::make_unique<bmmo::session::replay_transport>(inbound_, diverged);
                logf("replay-inbound: replaying %s (capture v%u), captured as: %s", args_.replay_inbound.c_str(),
                     inbound_.version(), inbound_.command_line().c_str());
                if (inbound_.version() < 3) inbound_.set_free(bmmo::session::clock_site::login_uuid);   // step T3
                if (args_.replay_free_cost_clock) {
                    for (const auto site: {bmmo::sim::wall_site::rewind_start, bmmo::sim::wall_site::rewind_replay,
                                           bmmo::sim::wall_site::rewind_end})
                        inbound_.set_free(site);
                    logf("replay-inbound: the rewind cost's clock reads are this replay's own (--replay-free-cost-clock)");
                }
                const std::string differ = replay_arguments_differ(inbound_.command_line(), command_line);
                if (!differ.empty())
                    logf("replay-inbound: warning: the arguments differ from the capture's (%s); a divergence may be "
                         "the command line, not the code", differ.c_str());
            }
            return open_send_trace();
        }

        // --trace-sends: every flow (live, captured, replayed, coordinated).
        bool open_send_trace() {
            if (args_.trace_sends.empty()) return true;
            send_trace_ = std::fopen(args_.trace_sends.c_str(), "wb");
            if (!send_trace_) {
                logf("trace-sends: cannot open %s", args_.trace_sends.c_str());
                return false;
            }
            return true;
        }

        // The arguments a replay must share with its capture: all but the
        // program, the network and output paths (--server, --journal, the
        // capture flags) and --record's path (a stored copy of the same
        // record).  "" when they agree; else the first difference.
        static std::string replay_arguments_differ(const std::string& captured, const std::string& current) {
            const auto words = [](const std::string& line) {
                std::vector<std::string> out;
                size_t at = 0;
                while (at < line.size()) {
                    const size_t space = line.find(' ', at);
                    const size_t end = space == std::string::npos ? line.size() : space;
                    if (end > at) out.push_back(line.substr(at, end - at));
                    at = end + 1;
                }
                std::vector<std::string> kept;
                for (size_t i = 1; i < out.size(); ++i) {
                    const std::string& w = out[i];
                    // --io-flush (step IOF): when files are flushed, not
                    // what the session does.
                    if (w == "--server" || w == "--journal" || w == "--capture-inbound" || w == "--replay-inbound" ||
                        w == "--trace-sends" || w == "--io-flush") {
                        ++i;
                        continue;
                    }
                    // A replay switch with no value (step B5RX): the
                    // harness's clock choice, not the capture's; and the
                    // FINAL rows' switches (journal v10): what the journal
                    // holds, not what the session does.
                    if (w == "--replay-free-cost-clock" || w == "--pacer-restart-on-resync"
                        || w == "--final-checkpoints" || w == "--no-final-checkpoints") continue;
                    kept.push_back(w);
                    if (w == "--record") { kept.push_back("<path>"); ++i; }
                }
                return kept;
            };
            const auto a = words(captured), b = words(current);
            for (size_t i = 0; i < a.size() || i < b.size(); ++i) {
                const std::string x = i < a.size() ? a[i] : "(none)", y = i < b.size() ? b[i] : "(none)";
                if (x != y) return "argument " + std::to_string(i + 1) + ": captured " + x + ", here " + y;
            }
            return "";
        }

        bool replaying_inbound() const { return inbound_.replaying(); }

        int poll_incoming_messages() override {
            const int count = transport_->receive([this](const bmmo::net::message& msg) { on_message(msg); },
                                                  ONCE_RECV_MSG_COUNT);
            return count <= 0 ? 0 : count;
        }

        void on_connection_status_changed(const bmmo::net::status_change& info) override {
            switch (info.state) {
            case bmmo::net::connection_state::closed_by_peer:
            case bmmo::net::connection_state::problem_detected_locally:
                logf("connection lost: %s", info.end_debug.c_str());
                transport_->close(info.conn, 0, {}, false);
                connection_ = bmmo::net::kInvalidConnection;
                running_ = false;
                break;
            case bmmo::net::connection_state::connected: {
                logf("connected, logging in as %s", args_.name.c_str());
                bmmo::login_request_v3_msg msg;
                msg.version = bmmo::current_version;
                msg.nickname = args_.name;
                msg.cheated = 0;
                // Without --uuid-seed, from the wall clock - through the session clock (step T3: in a capture).
                std::mt19937_64 rng(args_.uuid_seed ? *args_.uuid_seed
                                                    : static_cast<uint64_t>(clock_->utc_us(bmmo::session::clock_site::login_uuid)));
                for (auto& byte: msg.uuid) byte = static_cast<uint8_t>(rng());
                msg.serialize();
                send_bytes(msg.raw.str(), bmmo::net::kSendReliable);
                break;
            }
            default:
                break;
            }
        }

        void on_message(const bmmo::net::message& received) override {
            const auto* networking_msg = &received;
            if (networking_msg->size < static_cast<int>(sizeof(bmmo::opcode))) return;
            auto* raw = reinterpret_cast<bmmo::general_message*>(networking_msg->data);
            auto fill = [&](auto& msg) {
                msg.raw.write(reinterpret_cast<char*>(networking_msg->data), networking_msg->size);
                return msg.deserialize();
            };
            switch (raw->code) {
            case bmmo::LoginAcceptedV3:
            case bmmo::LoginAcceptedV4: {
                bmmo::login_accepted_v3_msg msg;
                if (raw->code == bmmo::LoginAcceptedV4) {
                    bmmo::login_accepted_v4_msg accepted;
                    if (!fill(accepted)) return;
                    const auto& info = accepted.server_info;
                    logf("Server %s; physics sessions: %s (protocol %u)%s%s; rooms: %s, up to %u players, "
                         "%u physics room(s); trafo inputs: %s; placement clones: %s",
                         info.version.c_str(), info.physics_available ? "available" : "not available",
                         info.physics_protocol, info.physics_available ? "" : " - ",
                         info.physics_unavailable_reason.c_str(), info.rooms_enabled ? "on" : "off",
                         info.maximum_members, info.maximum_physics_rooms,
                         info.trafo_inputs ? "on" : "off", info.placement_clones ? "on" : "off");
                    msg = std::move(accepted);
                } else if (!fill(msg)) return;
                for (const auto& [id, data]: msg.online_players)
                    if (data.name == args_.name) core_.set_own_id(id);
                logf("logged in (own id %u, %zu online)", core_.own_id(), msg.online_players.size());
                announce_map();
                if (args_.host) room_request(bmmo::room::action::Create, 0, "headless");
                else room_request(bmmo::room::action::List, 0);
                break;
            }
            case bmmo::RoomState: {
                bmmo::room_state_msg msg;
                if (!fill(msg)) return;
                handle_room_state(msg);
                break;
            }
            case bmmo::RoomEvent: {
                bmmo::room_event_msg msg;
                if (!fill(msg)) return;
                logf("room event %d (error %s) room %u actor %u subject %u %s", static_cast<int>(msg.type),
                     bmmo::room::error_string(msg.error), msg.room, msg.actor, msg.subject, msg.reason.c_str());
                // Step M1: a member's PLAYER(-) is its SessionMember(removed)'s,
                // at the server's R (no longer at this room event's tick).
                if (msg.type == bmmo::room::event_type::RequestDenied && msg.error != bmmo::room::error_code::None) {
                    // Step F0 (WM0's review nit): the Join of a --rejoin-at
                    // refused - the rejoin is over; the run ends here instead
                    // of the room handling joining some other room.
                    if (rejoin_waiting_ && !in_room_) {
                        logf("--rejoin-at: the Join of room %u was refused (%s): no next life, the run ends", room_id_,
                             bmmo::room::error_string(msg.error));
                        rejoin_waiting_ = false;
                        rejoin_refused_ = true;
                        ended_ = true;
                        return;
                    }
                    if (join_sent_ && !in_room_) join_sent_ = false;   // retry on the next state
                }
                break;
            }
            case bmmo::SessionStart: {
                bmmo::session_start_msg msg;
                if (!fill(msg)) {
                    // A server of another physics protocol (entity/session.hpp).
                    logf("SessionStart could not be decoded: the server runs a different physics protocol than this "
                         "client (%u)", bmmo::session::PHYSICS_PROTOCOL_VERSION);
                    ended_ = true;
                    return;
                }
                begin_session(msg);
                break;
            }
            case bmmo::SessionAssign: {
                bmmo::session_assign_msg msg;
                if (!fill(msg)) return;
                core_.on_session_assign(msg);
                break;
            }
            case bmmo::SessionSnapshot: {
                bmmo::session_snapshot_msg msg;
                if (!fill(msg)) return;
                // --ignore-snapshots (a test switch, step T3): every snapshot
                // dropped before the core, the server's body-set full ones
                // of a snapshots-off session included - snapshots truly off.
                if (args_.ignore_snapshots) {
                    if (snapshots_ignored_++ == 0) logf("--ignore-snapshots: the server's snapshots are dropped (the first at tick %u)", msg.tick);
                    break;
                }
                core_.on_session_snapshot(msg);
                break;
            }
            case bmmo::SessionResyncState: {
                bmmo::session_resync_state_msg msg;
                if (!fill(msg)) return;
                core_.on_session_resync_state(std::move(msg));
                break;
            }
            case bmmo::SessionEvent: {
                bmmo::session_event_msg msg;
                if (!fill(msg)) return;
                core_.on_session_event(std::move(msg));
                break;
            }
            case bmmo::SessionMember: {   // protocol 18, step M1
                bmmo::session_member_msg msg;
                if (!fill(msg)) return;
                // A re-announced join order ends the core's session (design
                // 2.8); the main loop then only idles (phase::idle: no frame).
                core_.on_session_member(msg);
                break;
            }
            case bmmo::SessionRemoteInput: {
                bmmo::session_remote_input_msg msg;
                if (!fill(msg)) return;
                // Step A5's measure: from the transport's stamp to here.
                if (received.received) core_.note_inbound_wait((transport_->local_timestamp() - received.received) / 1000.0);
                core_.on_session_remote_input(msg);
                break;
            }
            case bmmo::SessionLead: {
                bmmo::session_lead_msg msg;
                if (!fill(msg)) return;
                core_.on_session_lead(msg);
                break;
            }
            case bmmo::SessionWorldFork: {   // protocol 42, step FD1
                bmmo::session_world_fork_msg msg;
                if (!fill(msg)) return;
                core_.on_session_world_fork(msg);
                break;
            }
            case bmmo::SessionStartAt: {   // protocol 24, FULL step SAXH
                bmmo::session_start_at_msg msg;
                if (!fill(msg)) return;
                core_.on_session_start_at(msg);
                break;
            }
            case bmmo::SessionStartStatus: {   // protocol 24, FULL step SAXH
                bmmo::session_start_status_msg msg;
                if (!fill(msg)) return;
                core_.on_session_start_status(msg);
                break;
            }
            case bmmo::SessionEnd: {
                bmmo::session_end_msg msg;
                if (!fill(msg)) return;
                core_.on_session_end(msg);
                break;
            }
            case bmmo::PlainText: {
                bmmo::plain_text_msg msg;
                if (fill(msg)) logf("[server] %s", msg.text_content.c_str());
                break;
            }
            case bmmo::SessionBootStatus: {   // protocol 32, step SPL: logged only
                bmmo::session_boot_status_msg msg;
                if (fill(msg)) logf("session %u: the server's world boot of level %d is in phase %u", msg.session, msg.level,
                                    static_cast<unsigned>(msg.phase));
                break;
            }
            default:
                break;
            }
        }

    private:
        // The core's state and its types moved to session/client_core.hpp
        // (shared-core design step E1); the state is private since E11, and
        // this client reads what it needs through the core's accessors.
        using phase = bmmo::session::client_core_state::phase;

        // --------------------------------------------- the trafo (step T3)
        // Trafo-replication design 2.3-2.5, 2.11: the headless platform's
        // half of the trafo as an input, over game/trafo_sets.hpp and the
        // bridge (sim/trafo_hooks.hpp, as the server's world reaches it).

        // The level reference (design 2.4 step 6), once per session, before
        // any original explosion: while the level loads, at the anchor at
        // the latest.
        void capture_trafo_reference(const char* where) {
            if (!core_.trafo_active() || !trafo_registry_.reference().empty()) return;
            bmmo::game::trafo_reference reference;
            std::string error;
            if (!bmmo::game::capture_trafo_reference(engine_->context(), reference, error)) {
                if (std::strcmp(where, "the anchor") == 0 || trafo_reference_logs_++ == 0)
                    logf("trafo: the level reference is not captured at %s yet: %s", where, error.c_str());
                return;
            }
            size_t blocks = 0;
            for (const auto& [name, b]: reference.scripts) blocks += b.size();
            trafo_registry_.set_reference(std::move(reference));
            logf("trafo: level reference captured at %s: 8 scripts, %zu blocks", where, blocks);
        }

        // The anchor's trafo work, before the core builds the sets (design
        // 2.3 "When the hold is armed"): the originals quiesced (a non-zero
        // count is a bug in a headless world), the hold armed, the piece x
        // local-body filter rule on (design 2.10).
        void anchor_trafo() {
            if (!core_.trafo_active()) return;
            CKIpionManager* physics = engine_->physics();
            // FULL step AUD3: host support's one trafo hooks factory (audit D6).
            trafo_hooks_ = bmmo::game::trafo_hooks_for(bmmo::physics::physics_direct(physics),
                                                       [](const std::string& line) { logf("trafo: %s", line.c_str()); });
            // The sets' force controllers by the names every world gives
            // them (physics_savestate.hpp set_controller_alias): a resync's
            // or a join's blob is the server's.
            trafo_on_ = true;   // the alias chain below reads it (set again with the rest at the end)
            install_controller_alias();
            capture_trafo_reference("the anchor");
            const auto quiesce = bmmo::game::quiesce_originals(engine_->context(), trafo_hooks_);
            logf("%s%s", quiesce.text().c_str(),
                 quiesce.bodies || quiesce.controllers || quiesce.scripts ? " - NOT EXPECTED in a headless world (a bug)" : "");
            trafo_hold_.arm(engine_->context(), bmmo::session::TICK_DELTA_MS);
            std::string error;
            if (!bmmo::physics::trafo_set_filter(physics, true, error)) logf("trafo: the piece filter rule: %s", error.c_str());
            trafo_on_ = true;
            logf("trafo: inputs on: the originals held (option E %s, the Delayer %u frames), the piece x local-body filter on",
                 core_.sector_lead_ticks() <= bmmo::session::kTrafoOptionEMaxLead ? "on" : "off (lead > 66)",
                 trafo_hold_.delayer_frames());
        }

        // The session's end (design 2.4): every live piece unphysicalized,
        // the winds' controllers deleted, the sets unregistered and
        // destroyed; the hold disarmed.
        void end_trafo_sets() {
            if (!trafo_on_) return;
            const int bodies = bmmo::game::teardown_trafo_sets(engine_->context(), trafo_registry_, trafo_hooks_);
            trafo_hold_.disarm();
            trafo_on_ = false;
            install_controller_alias();   // step Q7: the units' part stays while the union holds them
            logf("trafo: the session's sets torn down (%d piece bodies removed)", bodies);
        }

        // Every set's pieces among the explosion pieces (design 4.3:
        // reportable_wakeup, revivable).
        void note_trafo_pieces(uint32_t) {
            bmmo::game::add_trafo_set_pieces(engine_->context(), trafo_registry_, explosion_pieces_);
        }

        void add_trafo_operations(bmmo::session::session_platform& p) {
            p.poll_trafo = [this](uint32_t tick, bool option_e) {
                bmmo::session::trafo_poll out;
                if (!trafo_on_) return out;
                CKContext* context = engine_->context();
                for (const auto& r: trafo_hold_.poll(context, tick, option_e)) {
                    if (args_.trafo_no_resets && bmmo::session::trafo_is_reset(r.flags)) {
                        logf("--trafo-no-resets: the own %s reset cancelled at tick %u is not made an input",
                             bmmo::session::trafo_type_name(r.type), tick);
                        continue;
                    }
                    bmmo::session::trafo_report x;
                    x.flags = r.flags;
                    x.type = r.type;
                    for (int k = 0; k < 3; ++k) x.position[k] = r.position[k];
                    x.predicted_tick = r.predicted_tick;
                    x.source = r.source;
                    out.reports.push_back(std::move(x));
                }
                const auto effect = trafo_hold_.effect_check(context, trafo_hooks_);
                out.leaks = effect.leaks();
                out.first_leak = effect.first;
                return out;
            };
            p.make_trafo_set = [this](uint32_t player, uint16_t life, std::string& error) {
                if (!trafo_on_) {
                    error = "the trafo is not an input in this world";
                    return false;
                }
                const std::string label = bmmo::session::trafo_life_label(player, life);
                const auto r = bmmo::game::ensure_trafo_set(engine_->context(), trafo_registry_, player, life, trafo_hooks_);
                if (!r.ok) {
                    for (const auto& line: r.lines) logf("trafo build %s: %s", label.c_str(), line.c_str());
                    error = r.error;
                    return false;
                }
                if (r.how == bmmo::game::trafo_ensure::reselected)
                    for (const auto& line: r.lines) logf("trafo: set %s %s", label.c_str(), line.c_str());
                if (r.how == bmmo::game::trafo_ensure::built)
                    if (const auto* set = trafo_registry_.find(player, life))
                        logf("trafo: set %s built: %zu objects, %zu scripts, digest %s, value digest %s", label.c_str(),
                             set->objects.size(), set->scripts.size(), set->digest.c_str(), set->value_digest.c_str());
                note_trafo_pieces(player);
                return true;
            };
            p.run_trafo = [this](const bmmo::session::trafo_input& in, std::string& error) {
                return bmmo::game::run_trafo(engine_->context(), trafo_registry_, trafo_hooks_, in.player, in.life, in.flags,
                                             in.type, in.position, in.seed, error);
            };
            p.trafo_final = [this](uint32_t player, uint16_t life, uint8_t type, uint32_t tick) {
                bmmo::game::trafo_set_final(trafo_registry_, player, life, type, tick);
            };
            p.trafo_frame = [this](uint32_t) {
                if (trafo_on_) bmmo::game::trafo_frame(engine_->context(), trafo_registry_, bmmo::session::TICK_DELTA_MS);
            };
            // FULL step PRX (game/depth_test.hpp): the level's fall handler
            // for free props, live and in every replayed tick, where the
            // server's world runs it.
            // Step GAP (protocol 44): the own ball's places over the ticks
            // only the server's world stepped, for the Trafo Manager's poll.
            p.own_place = [this](uint32_t tick, const double place[3]) {
                trafo_catchup_.sample_place(engine_->context(), tick, place);
                proximity_catchup_.sample_place(engine_->context(), tick, place);   // step PCU
            };
            p.depth_test = [this](uint32_t tick) {
                if (!depth_test_.pinned()) return;
                depth_test_.step(engine_->context(), bmmo::physics::physics_direct(engine_->physics()), tick,
                                 [this](const std::string& line) { logf("%s", line.c_str()); });
            };
            p.trafo_type_set = [this](uint32_t player, uint16_t life, uint8_t type) {
                bmmo::session::trafo_type_view view;
                const bmmo::game::trafo_set* set = trafo_registry_.find(player, life);
                if (!set || type >= bmmo::session::kTrafoTypes) return view;
                view.exists = true;
                for (CK_ID id: set->types[type].pieces) {
                    CKObject* o = engine_->context()->GetObject(id);
                    if (!o || !o->GetName()) continue;
                    view.pieces.emplace_back(o->GetName());
                    if (trafo_hooks_.has_body && trafo_hooks_.has_body(o->GetName())) ++view.bodies;
                }
                return view;
            };
            p.trafo_reconcile = [this](const bmmo::session::trafo_reconcile_spec& spec) {
                bmmo::session::trafo_reconcile_result r;
                CKContext* context = engine_->context();
                if (spec.action == bmmo::session::trafo_reconcile_action::unmake) {
                    r.ok = bmmo::game::unmake_type_set(context, trafo_registry_, trafo_hooks_, spec.player, spec.life, spec.type,
                                                       r.bodies_removed, r.error);
                    return r;
                }
                if (spec.action == bmmo::session::trafo_reconcile_action::retire) {
                    r.ok = bmmo::game::retire_trafo_set_now(context, trafo_registry_, trafo_hooks_, spec.player, spec.life,
                                                            spec.birth_tick, r.bodies_removed, r.error);
                    if (r.ok) logf("trafo: set %s retired at once (tick %u)",
                                   bmmo::session::trafo_life_label(spec.player, spec.life).c_str(), spec.birth_tick);
                    return r;
                }
                // The remake, inside the core's mute of the event log: the
                // pieces' births go into this world's birth log at S (the
                // revive of a later rewind remakes them from these recipes,
                // the event's draws), through the one feed (FULL step AUD3,
                // session_host_world.hpp birth_feed; the retail host's too).
                bmmo::session::birth_feed feed(local_births_, spec.birth_tick, false,
                                               [this](const std::string& entity) { return core_.is_ball(entity); });
                r.ok = bmmo::session::feed_muted_births(bmmo::physics::physics_direct(engine_->physics()), feed, [&]() {
                    return bmmo::game::remake_type_set(context, trafo_registry_, trafo_hooks_, spec.player, spec.life,
                                                       spec.type, spec.position, spec.seed, bmmo::session::TICK_DELTA_MS, r.error);
                });
                return r;
            };
            p.retire_trafo_sets = [this](uint32_t now, uint32_t history) {
                std::vector<bmmo::session::trafo_key> deselected;
                if (!trafo_on_) return deselected;
                std::set<bmmo::session::trafo_key> before;
                for (const auto& set: trafo_registry_.sets())
                    if (set.selected) before.insert({set.player, set.life});
                const size_t sets_before = trafo_registry_.sets().size();
                for (const auto& line: bmmo::game::retire_trafo_sets(engine_->context(), trafo_registry_, trafo_hooks_, now,
                                                                     history, false))
                    logf("trafo: %s", line.c_str());
                // A destroyed set's pieces are no explosion pieces any more
                // (revivable, reportable_wakeup): the originals and the sets
                // still held (review 2 of T3).
                if (trafo_registry_.sets().size() != sets_before) {
                    explosion_pieces_ = bmmo::game::explosion_pieces(engine_->context());
                    bmmo::game::add_trafo_set_pieces(engine_->context(), trafo_registry_, explosion_pieces_);
                }
                for (const auto& key: before) {
                    const auto* set = trafo_registry_.find(key.player, key.life);
                    if (!set || !set->selected) deselected.push_back(key);
                }
                return deselected;
            };
        }

        // ------------------------------------------- the core's platform
        // The headless platform (shared-core design 2.2): the operations the
        // core calls, each the call this client makes today.  E1 starts it
        // with send, now and log; the steps that move code add the rest (E2:
        // utc_ms, body_state, list_bodies, journal_path; E3: the hooks; E4:
        // write_body, own_driven_entity, bind_world, keep_live_cells; E6: the
        // mirrors' operations and mute_event_log; E7: the own ball's; E8: the
        // sectors'; E9: the frame's, and bind_world with the core's hooks;
        // E10: the reports' counters and hooks).
        bmmo::session::session_platform make_platform() {
            bmmo::session::session_platform p;
            p.send = [this](const std::string& bytes, bmmo::session::send_mode mode) {
                int flags = bmmo::net::kSendReliable;
                if (mode == bmmo::session::send_mode::reliable_no_nagle) flags = bmmo::net::kSendReliableNoNagle;
                else if (mode == bmmo::session::send_mode::unreliable_no_delay) flags = bmmo::net::kSendUnreliableNoDelay;
                send_bytes(bytes, flags);
                // Step DX6: --stall-after-ready - the SessionReady is
                // flushed out first (a reliable send may wait for Nagle),
                // so the server's base is computed while this process
                // sleeps; a replay sleeps nothing (wall_sleep).
                if (args_.stall_after_ready_ms > 0 && bytes.size() >= sizeof(bmmo::opcode)) {
                    bmmo::opcode code{};
                    std::memcpy(&code, bytes.data(), sizeof(code));
                    if (code == bmmo::SessionReady) {
                        transport_->flush(connection_);
                        logf("test stall: %d ms right after SessionReady at tick %u", args_.stall_after_ready_ms,
                             core_.current_tick());
                        wall_sleep(bmmo::session::clock_site::wait_test_stall, std::chrono::milliseconds(args_.stall_after_ready_ms));
                    }
                }
            };
            p.now = [this](bmmo::session::clock_site site) { return wall_now(site); };
            p.measured_flag = [this](bmmo::session::clock_site site, bool live) { return measured_flag(site, live); };
            p.log = [](bmmo::session::log_level, const std::string& text) { log_line(text); };
            // The journal's (E2): --journal verbatim, the header's utc_ms,
            // and the bodies of corrections and LOCAL checkpoints.
            p.utc_ms = [this](bmmo::session::clock_site site) { return wall_utc_ms(site); };
            p.body_state = [this](const std::string& entity, bmmo_physics_body_state& out) {
                std::string error;
                return bmmo::physics::get_body_state(engine_->physics(), entity.c_str(), out, error);
            };
            p.list_bodies = [this]() { return bmmo::physics::physics_direct(engine_->physics()).list_bodies(); };
            // The snapshot path's (E4): the body writes of the resync rebuild
            // and the legacy ladder, the own replica's entity, this client's
            // rollback binding, and the live cells kept across a rollback.
            p.write_body = [this](const std::string& entity, const double position[3], const double rotation[4],
                                  const float linear[3], const float angular[3], bool wake, std::string& error) {
                return bmmo::physics::set_body_state(engine_->physics(), entity.c_str(), position, rotation, linear, angular,
                                                     wake, error);
            };
            p.own_driven_entity = [this]() { return own_replica_.active ? own_replica_.entity : std::string(); };
            p.bind_world = [this](const bmmo::session::core_world_hooks& hooks) { return rollback_world(hooks); };
            p.keep_live_cells = [this](const bmmo::session::session_client_core&) {
                auto guard = std::make_shared<bmmo::game::live_cells_guard>(
                        engine_->context(), core_, !args_.park_births, [this](uint32_t tick) { replay_manager_activation(tick); },
                        &manager_activations_);
                return bmmo::session::scope_guard([guard]() mutable { guard.reset(); });
            };
            // After a --rejoin-at - or any later session of this client, a
            // Ready after the world check took it out (step FD3b) - the next
            // journal goes beside the first one (<stem>.rejoin<N><ext>, N
            // the journals opened before) instead of over it.
            // Step SIO: the journal is written by the client's I/O pool.
            p.io_strand = [] { return session_io_strand(); };
            p.journal_flush = [this] { return args_.io_flush.journal; };   // step IOF
            p.journal_path = [this](const bmmo::session::journal_header&) {
                std::filesystem::path path(args_.journal);
                const uint32_t n = journals_opened_++;
                if (n > 0 && !path.empty())
                    path.replace_filename(path.stem().string() + ".rejoin" + std::to_string(n) + path.extension().string());
                return path;
            };
            // The mirrors' (E6): the player's clone of the ball type
            // (remote_entity: step BMX, the shared mirror_clones rule - one
            // clone per player and type, reused across lives, as the server
            // and retail's spirit balls), its pose, body and spawn kick, its
            // body and navigation taken out, its navigation attached once the
            // graph is known, and the event log's mute.
            p.mirror_entity = [this](uint32_t player, uint8_t ball_type, std::string& error) {
                CK3dEntity* entity = remote_entity(player, ball_type, error);
                return std::string(entity && entity->GetName() ? entity->GetName() : "");
            };
            p.make_mirror = [this](const bmmo::session::mirror_spec& spec) {
                bmmo::session::mirror_made made;
                // The one clone of (player, type): the entity mirror_entity
                // named, and the one a mirror made again inside a replay
                // (step LB) names, as retail's spirit ball.
                std::string error;
                CK3dEntity* entity = remote_entity(spec.player, spec.ball_type, error);
                if (!entity || !entity->GetName() || spec.entity != entity->GetName()) {
                    made.error = "no 3D entity named '" + spec.entity + "'" + (error.empty() ? "" : " (" + error + ")");
                    return made;
                }
                // Posed, physicalized and kicked by host support (E9).
                bmmo::physics::physics_direct direct(engine_->physics());
                return bmmo::game::make_mirror_body(direct, entity, spec);
            };
            p.unmake_mirror = [this](const std::string& entity) {
                std::string error;
                bmmo::physics::unphysicalize(engine_->physics(), entity.c_str(), error);
            };
            p.detach_mirror_navigation = [this](const std::string& entity) {
                std::string error;
                bmmo::physics::navigation_destroy(engine_->physics(), entity.c_str(), error);
            };
            p.attach_mirror_navigation = [this](uint32_t player, const std::string& entity, uint8_t ball_type,
                                                std::string& error) {
                return attach_mirror_navigation(player, entity, ball_type, error);
            };
            p.mute_event_log = [](bool muted) { bmmo::physics::set_event_log_muted(muted); };
            // The own ball's (E7): its ball table row and recipe, the
            // PreSimulate capture of its Physicalize, and its body re-made
            // and taken out (own_body_control).
            p.ball_recipe_of = [this](const std::string& entity, bmmo::session::ball_recipe& recipe) {
                const int ball_type = ball_type_of(entity);
                fill_retail_recipe(ball_type, recipe);
                return ball_type;
            };
            p.own_birth_capture = [this](const std::string& entity, uint32_t tick) { return own_birth_capture(entity, tick); };
            p.make_own = [this](const bmmo::session::own_body_spec& spec) { return remake_own_body(spec); };
            p.unmake_own = [this](const std::string& entity, const float position[3], const float rotation[9], uint32_t tick,
                                  bool death, std::string& error) {
                return unmake_own_body(entity, position, rotation, tick, death, error);
            };
            // Step EL8 (gap L, L3; design 9.7): an entity's CK world matrix.
            p.entity_matrix = [this](const std::string& name, float matrix[16]) {
                CK3dEntity* entity = matrix_entity(name);
                if (!entity) return false;
                const VxMatrix& world = entity->GetWorldMatrix();
                for (int r = 0; r < 4; ++r)
                    for (int k = 0; k < 4; ++k) matrix[r * 4 + k] = world[r][k];
                return true;
            };
            // Step BALA: the airship zone over this world (physics_state.hpp);
            // no ghost display (show_ghost stays empty: a headless world draws
            // nothing, and a mirror's CK matrix stays where its body is).
            // Step BALL: a headless client sends no legacy ball stream either,
            // so its own ball's ghost does not move in other worlds (test
            // only; rewind-cost design "As built (step BALL)").
            p.airship_zone = [this](bool enable, const std::string& own_group, double box[6], std::string& error) {
                bmmo::physics::airship_zone_box zone;
                if (!bmmo::physics::airship_zone_set(engine_->physics(), enable, own_group.c_str(), zone, error)) return -1;
                for (int k = 0; k < 3; ++k) {
                    box[k] = zone.min[k];
                    box[3 + k] = zone.max[k];
                }
                return zone.active ? 1 : 0;
            };
            p.airship_zone_contains = [this](const std::string& name) {
                return bmmo::physics::airship_zone_contains(engine_->physics(), name.c_str());
            };
            p.airship_zone_release = [this](const std::string& entity, uint32_t tick, bool undo) {
                bmmo::physics::airship_zone_release(engine_->physics(), entity.c_str(), tick, undo);
            };
            // Step SPGH: the spawn ghost over this world (physics_state.hpp);
            // no display (show_spawn_ghost stays empty: nothing is drawn).
            p.spawn_ghost = [this](bool enable, bool respawns, double radius, double info[7], std::string& error) {
                bmmo::physics::spawn_ghost_info out;
                if (!bmmo::physics::spawn_ghost_set(engine_->physics(), enable, respawns, radius, out, error)) return -1;
                info[0] = static_cast<double>(out.areas);
                info[1] = out.radius;
                info[2] = static_cast<double>(out.solidified);
                info[3] = static_cast<double>(out.rechecks);
                info[4] = static_cast<double>(out.overlap_waits);
                info[5] = static_cast<double>(out.births);
                info[6] = static_cast<double>(out.resumed);
                return out.active ? 1 : 0;
            };
            p.spawn_ghost_state = [this](const std::string& name) {
                return bmmo::physics::spawn_ghost_state(engine_->physics(), name.c_str());
            };
            p.spawn_ghost_birth = [this](const std::string& group) {
                return bmmo::physics::spawn_ghost_birth(engine_->physics(), group.c_str());
            };
            // FULL step GHF: a leaver's group forgotten at the leave's tick,
            // as the server's remove_player does.
            p.spawn_ghost_forget = [this](const std::string& group) {
                return bmmo::physics::spawn_ghost_forget(engine_->physics(), group.c_str());
            };
            p.airship_zone_box = [this](double box[6]) {
                bmmo::physics::airship_zone_box zone;
                bmmo::physics::airship_zone_get(engine_->physics(), zone);
                if (!zone.active) return -1;
                for (int k = 0; k < 3; ++k) {
                    box[k] = zone.min[k];
                    box[3 + k] = zone.max[k];
                }
                return zone.ready ? 1 : 0;
            };
            p.set_entity_matrix = [this](const std::string& name, const float matrix[16]) {
                CK3dEntity* entity = matrix_entity(name);
                if (!entity) return false;
                VxMatrix world;
                for (int r = 0; r < 4; ++r)
                    for (int k = 0; k < 4; ++k) world[r][k] = matrix[r * 4 + k];
                entity->SetWorldMatrix(world);
                return true;
            };
            // The sectors' (E8): Gameplay_SectorManager's state (found once,
            // as the union pass found it), one union pass, its activation
            // record for the replay, and the own sector poll.
            p.sector_manager_active = [this]() {
                if (!sector_manager_id_)
                    if (CKBehavior* manager = bmmo::game::find_root_script(engine_->context(), "Gameplay_SectorManager"))
                        sector_manager_id_ = manager->GetID();
                auto* manager = CKBehavior::Cast(engine_->context()->GetObject(sector_manager_id_));
                return manager && manager->IsActive();
            };
            p.run_sector = [this](int sector) { start_sector(sector); };
            p.record_activation = [this](uint32_t tick, bool reset) { record_manager_activation(tick, reset); };
            p.poll_sector = [this](uint32_t tick) { return poll_sector(tick); };
            // Step B1: a pass a re-deriving replay made (or a live one it
            // forgot) in the tick's pass slot (host support), and the
            // activate cell as the replay left it (no bookkeeping here).
            p.set_union_pass = [this](uint32_t tick, int sector) {
                if (sector > 0) manager_activations_.set_pass(tick, sector);
                else manager_activations_.forget_pass(tick);
            };
            p.sector_cell_adopted = [this](int& cell) {
                CKDataArray* parameters = engine_->data_array("IngameParameter");
                return parameters && parameters->GetElementValue(0, 1, &cell);
            };
            // Step A3: the exact resync's - the server's script record
            // localized (host support), the old numbering's activations and
            // script resets forgotten at the re-assign, the births of the
            // bodies the server's state has at S forgotten after the restore,
            // the birth log for the reconcile, the trafo pieces as this
            // world's own.
            p.localize_scripts = [this](const std::vector<uint8_t>& portable, const std::vector<uint8_t>* anchor,
                                        std::vector<uint8_t>& out, std::string& error,
                                        bmmo::session::resync_script_report& report) {
                // Step G3 (world agreement 4.4): under the union the server's
                // hold at S goes into the record, localized by name.
                const bmmo::game::script_replay::portable_hold_localize hold =
                    [this](const uint8_t* data, size_t size, std::vector<uint8_t>& section, std::string& why) {
                        return proximity_.localize_hold(engine_->context(), data, size, section, why);
                    };
                return bmmo::game::localize_session_scripts(engine_->context(), scripts_, portable, anchor, out, error, report,
                                                            trafo_on_ ? &trafo_registry_.part() : nullptr,
                                                            core_.proximity_union_active() ? &hold : nullptr, script_hooks_.slots);
            };
            p.forget_activations_from = [this](uint32_t tick) {
                const size_t activations = manager_activations_.forget_from(tick);
                script_order_.forget_from(tick);   // step RO1: the old numbering's live orders
                const size_t resets = bmmo::game::forget_reset_ticks_from(script_reset_ticks_, tick);
                if (activations || resets)
                    logf("resync: %zu activation tick(s) and %zu script reset(s) of the old numbering from tick %u forgotten",
                         activations, resets, tick);
            };
            p.forget_births_after = [this](uint32_t tick, const std::vector<std::string>& entities) {
                const size_t n = local_births_.forget_after(tick, entities);
                if (n) logf("resync: %zu birth(s) after tick %u of bodies the server's state has at it forgotten", n, tick);
            };
            // Step A5: the level walk's pending activations inside a late
            // joiner's resync window (host support).
            p.forget_pending_activations = [this](uint32_t from, uint32_t to) {
                return manager_activations_.forget_pending(from, to);
            };
            p.birth_tick_of = [this](const std::string& entity) { return local_births_.birth_tick_of(entity); };
            // Step T3: with the trafo as an input every world has every
            // set's pieces (and no original has a body): none is this
            // world's alone.  Without it, step P's owner-only pieces.
            p.local_only_body = [this](const std::string& entity) { return !trafo_on_ && explosion_pieces_.count(entity) != 0; };
            add_trafo_operations(p);
            // The host hooks (E3): the pacer's origin restarts with the
            // numbering, --hold-event, and its discards at the session's end.
            // Step DX9 (H3's harness item): except at a resync's assignment,
            // which keeps the phase (pacer_resync_renumbered).
            p.hooks.numbering_restarted = [this](bmmo::session::clock_site site) {
                const auto now = wall_now(site);
                if (site == bmmo::session::clock_site::assign_resync && !args_.pacer_restart_on_resync) {
                    pacer_resync_renumbered(now);
                } else if (const auto at = core_.release_origin(); at && site == bmmo::session::clock_site::assign_release) {
                    // FULL step SAXH: a scheduled start - frame 1 is due one
                    // period after the start instant, not after this poll.
                    origin_ = *at;
                    phase_kept_unrun_ = false;
                } else {
                    origin_ = now;
                    phase_kept_unrun_ = false;
                }
                paced_frames_ = 0;
            };
            // FULL step SAXH: a late start's whole ticks, run as fast as the
            // pacer catches up (under its rebase threshold).
            p.hooks.catch_up = [this](int ticks) {
                origin_ -= std::chrono::duration_cast<clock_type::duration>(
                        std::chrono::duration<double>(static_cast<double>(ticks) / bmmo::session::TICK_RATE));
            };
            // Step A3: the frames a resync hold did not run are owed, up to
            // kHoldCatchUpFrames (the retail driver's release_hold_owing):
            // the pacing catches them up; the rest of a long hold is dropped.
            p.hooks.resync_hold_ended = [this](std::chrono::steady_clock::duration held) {
                const auto owed = std::chrono::duration_cast<clock_type::duration>(
                        std::chrono::duration<double>(bmmo::session::kHoldCatchUpFrames / bmmo::session::TICK_RATE));
                if (held > owed) origin_ += held - owed;
            };
            // FULL step R6H: the hold is session/event_hold.hpp's, shared with
            // the retail 'session hold-event' verb.
            event_hold_.set_log([this](const std::string& line) { logf("%s", line.c_str()); });
            if (args_.hold_event.armed()) event_hold_.arm(args_.hold_event);
            p.hooks.filter_event = [this](const bmmo::session_event_msg& event) {
                return event_hold_.hold(core_, event, [this]() { return wall_now(bmmo::sim::wall_site::hold_event_stamp); });
            };
            p.hooks.ending = [this]() { event_hold_.discard(); };
            // The frame's (E9): the platform half of the core's pre_step and
            // post_step (shared-core design 1.3, 2.2), each what frame() did
            // there.  pre_step: the sector resets kept neutralized, the
            // forced rollback after the rewinds, the mirrors driven, a
            // forced own tick, the own Physicalize capture armed.
            p.script_guards = [this](uint32_t, bool sector_up) {
                for (const auto& chain: reset_guard_.apply(engine_->context(), sector_up))
                    logf("the sector reset in %s (Execute Script -> Gameplay_SectorManager) is neutralized", chain.c_str());
                // N3 kept, as the retail mod keeps it (FULL step N3K,
                // host-platform audit D3): a level reset that handed the
                // checkpoint's Execute Script its retail source back is held
                // again before the frame's scripts run.
                if (checkpoint_hold_.keep(engine_->context()))
                    logf("the level's checkpoint sector activation in activate Sektor was held again (its Script input "
                         "read the retail source)");
                if (const int again = checkpoint_phase_.keep(engine_->context()))
                    logf("the checkpoint chain's phase cell: %d target(s) handed back to CurrentLevel were moved to the copy again", again);
                // N2 kept, as the retail mod keeps it (step B2SW).
                if (const int again = bmmo::game::repin_checkpoint_deactivation(engine_->context(), deactivate_pins_))
                    logf("the chains' sector deactivation: %d input(s) handed back were re-pinned to 0", again);
                // The chain's own [0][1] kept (step B2SX).
                if (chain_cell_split_.keep(engine_->context()))
                    logf("the checkpoint chain's sector cell: its Set Cell handed back to IngameParameter was moved to the copy again");
                // The tutorial's frame-9 hold kept (step RK3H).
                if (tutorial_hold_.keep(engine_->context()))
                    logf("the Level 1 tutorial's frame-9 hold: its input handed back was moved to the constant again");
                // The depth test's pin kept (FULL step PRX).
                if (depth_test_.keep(engine_->context()))
                    logf("the depth test: its Test's threshold input handed back was moved to the constant again");
            };
            p.hooks.after_rewinds = [this](uint32_t) { maybe_force_rollback(); };
            p.drive = [this](const std::string& entity, const bmmo::session::input_frame& frame, std::string& error) {
                const bool active = (frame.flags & bmmo::session::INPUT_FLAG_NAV_ACTIVE) != 0;
                return bmmo::physics::navigation_input(engine_->physics(), entity.c_str(), frame.keys, frame.cam_right,
                                                       frame.cam_up, frame.cam_dir, active, error);
            };
            p.force_own = [this](const bmmo::session::input_frame& held, bool& ok, std::string& error) {
                if (!own_replica_.active) return std::string();
                const std::string forced_entity = own_replica_.entity;
                ok = bmmo::physics::navigation_poll(engine_->physics(), forced_entity.c_str(), false, own_replica_.key_codes,
                                                    own_replica_.key_blocks, own_replica_.key_count, error)
                  && bmmo::physics::navigation_input(engine_->physics(), forced_entity.c_str(), held.keys,
                                                     held.cam_right, held.cam_up, held.cam_dir,
                                                     (held.flags & bmmo::session::INPUT_FLAG_NAV_ACTIVE) != 0, error);
                return forced_entity;
            };
            p.unforce_own = [this](const std::string& entity, std::string& error) {
                return bmmo::physics::navigation_poll(engine_->physics(), entity.c_str(), true, own_replica_.key_codes,
                                                      own_replica_.key_blocks, own_replica_.key_count, error);
            };
            p.arm_own_capture = [this](uint32_t tick) {
                live_tick_serial_ = ++live_ticks_;
                live_tick_number_ = tick;
                arm_own_physicalize_capture(live_tick_serial_, tick);
            };
            // post_step: the pending manager activation, the navigation
            // graph, the own ball and its upkeep, the event log, the input,
            // the record's mechanisms and script resets, the hash, and the
            // hooks of the record (--dump-savestate), the amend (the traces)
            // and the journal (--trace impulses).
            // The manager's and the trafo scripts' (step P: host support's
            // record_pending, the selection's `activations`).
            p.record_pending_activation = [this](uint32_t tick) {
                // FULL step N3K (host-platform audit D3): and a manager run
                // outside every union pass counted, the first 20 logged.
                const uint64_t outside = manager_activations_.outside_passes();
                manager_activations_.record_pending(engine_->context(), sector_manager_id_, script_activations_, tick,
                                                    &checkpoint_hold_);
                if (manager_activations_.outside_passes() != outside && manager_activations_.outside_passes() <= 20)
                    logf("%s", manager_activations_.outside_pass_line().c_str());
            };
            // Step RO1: the order this live frame ran the replay's scripts in
            // (host-local, session/script_order.hpp).
            p.record_script_order = [this](uint32_t tick) {
                if (scripts_.empty()) return;
                auto live = bmmo::game::script_replay::live_frame_order(engine_->context(), scripts_);
                // Step RO2's measurement trace (live_order_trace.hpp; inert
                // when BMMO_TRACE_LIVE_ORDER is absent): the order and the
                // movable list by name, on a change - the server world's
                // physics_world::tick logs the same two lines.
                std::string names;
                if (bmmo::sim::live_order_trace_on()) names = bmmo::sim::live_order_names(engine_->context(), live);
                if (script_order_.record(tick, std::move(live)) && !names.empty())
                    logf("live-order t=%u %s", tick, names.c_str());
                if (bmmo::sim::live_order_trace_on()) {
                    static std::string movable_was;
                    std::string movable = bmmo::sim::movable_order_names(bmmo::physics::describe_movable_objects(engine_->physics()));
                    if (movable != movable_was) {
                        logf("movable-order t=%u %s", tick, movable.c_str());
                        movable_was = std::move(movable);
                    }
                }
            };
            p.discover_navigation = [this](uint32_t tick) {
                if (navigation_known_) return false;
                auto graph = bmmo::game::read_navigation_graph(engine_->context());
                bool complete = graph.valid();
                for (const auto& leaf: graph.leaves) complete = complete && leaf.key != 0;
                if (!complete) return false;
                navigation_ = graph;
                navigation_known_ = true;
                // Step DX3: the outside force producers, for the core's
                // precondition check and the replay diff's named kind.
                outside_force_blocks_.clear();
                for (CK_ID id: bmmo::game::outside_force_blocks(engine_->context()))
                    outside_force_blocks_.push_back(static_cast<uint32_t>(id));
                logf("navigation keys known at tick %u (%zu leaves; camera keys %d / %d%s)", tick, graph.leaves.size(),
                     graph.camera_rotation_key, graph.camera_up_key, graph.camera_keys_from_options ? "" : ", the defaults");
                install_physicalize_hook();
                return true;
            };
            p.own_ball = [this]() {
                bmmo::session::own_ball_view own;
                CK3dEntity* ball = current_ball();
                own.entity = ball && ball->GetName() ? ball->GetName() : "";
                own.ball_type = ball_type_of(own.entity);
                std::string error;
                own.physicalized = !own.entity.empty()
                                && bmmo::physics::get_body_state(engine_->physics(), own.entity.c_str(), own.state, error);
                return own;
            };
            p.own_body_upkeep = [this](const bmmo::session::own_ball_view& own) { own_body_upkeep(own); };
            p.own_replica_name = [this]() { return own_replica_.entity; };
            p.drain_body_events = [this](uint32_t tick, const std::function<bool(const bmmo::session::body_event&)>& each) {
                drain_body_events(tick, each);
            };
            // Not a ball (step P: the core's is_ball, not the "Ball_" prefix),
            // not a mirror, and not a trafo explosion piece: no other world
            // has the pieces, so their Physicalize's wake-up is nobody's
            // BodyRevived (game/session_host_support.hpp explosion_pieces).
            p.reportable_wakeup = [this](const std::string& name, const std::string& own_ball) {
                return !core_.is_ball(name) && name != own_ball && !bmmo::game::is_mirror_name(name)
                    && !explosion_pieces_.count(name);
            };
            p.observe_input = [this]() { return observe_input(); };
            p.own_camera_rows = [this](const float (*basis)[3]) {
                if (!own_replica_.active) return;
                std::string error;
                if (!bmmo::physics::navigation_input(engine_->physics(), own_replica_.entity.c_str(), 0, basis[0], basis[1],
                                                     basis[2], false, error))
                    logf("own navigation rows: %s", error.c_str());
                zero_retail_forces();
            };
            p.movable_bodies = [this]() { return movable_body_names(); };
            // Step DX3 (rollback-engine-gaps design 9.3 (b)): the outside
            // force producers' controllers, for the core's precondition check.
            p.outside_forces = [this](std::vector<bmmo::physics::outside_controllers::force_reading>& out) {
                bmmo::physics::outside_controllers::read_forces<bmmo::physics::physics_direct, bmmo_physics_force_block>(
                        bmmo::physics::physics_direct(engine_->physics()), outside_force_blocks_, out);
            };
            // Step INT: what the live frame did to the level (a reset
            // delivered, Menu_Dead open), read after its tick as the
            // Level_Finish watch reads All_Gameplay.
            p.poll_level_intents = [this](uint32_t) {
                const auto seen = level_intents_.poll(engine_->context());
                return bmmo::session::level_intents_poll{seen.reset, seen.menu_dead};
            };
            p.note_script_resets = [this](uint32_t tick) {
                for (CK_ID id: bmmo::game::script_replay::resets_pending(engine_->context(), scripts_)) {
                    script_reset_ticks_[id] = tick;
                    if (script_reset_logs_++ < 12) {
                        auto* beh = CKBehavior::Cast(engine_->context()->GetObject(id));
                        logf("script replay: %s is told to reset at tick %u; a rewind anchored earlier keeps it live",
                             beh && beh->GetName() ? beh->GetName() : "?", tick);
                    }
                }
            };
            p.world_hash = [this](bmmo::physics::world_hash& hash) {
                std::string hash_error;
                return bmmo::physics::capture_world_hash(engine_->physics(), hash, hash_error, false);   // the TICK record (T3C S1)
            };
            // Only when a dump or a comparison reads the record before its
            // amend: without the hook the core captures each live record once,
            // at the amend.
            if (!args_.dump_savestate_dir.empty() || !args_.compare_scripts_dir.empty())
                p.hooks.after_record = [this](uint32_t tick) { dump_savestate(tick); };
            p.hooks.after_amend = [this](uint32_t tick) { frame_traces(tick); };
            // E10: the reports.  The core writes the window: line (step 31,
            // after the traces) and the status line at the session's end; this
            // client prints both as one log line each, with its counters.
            p.counters = [this]() { return counters(); };
            // Step G3 (world agreement 2.5): the proximity union's place,
            // live (pre_step step 7b) and in every replayed tick.
            p.place_probes = [this](const std::vector<bmmo::session::probe_candidate>& candidates) {
                proximity_.place(engine_->context(), candidates);
            };
            // Step RK3: the Level 1 tutorial's exit, before frame 10 (the
            // core decides when; game/tutorial_exit.hpp activates).
            p.tutorial_exit = [this](uint32_t, std::string& error) {
                return tutorial_exit_.activate(engine_->context(), error);
            };
            p.hooks.window = [](const std::string& text) { log_line(text); };
            p.hooks.status = [](const std::string& text) { log_line(text); };
            p.hooks.after_journal = [this](uint32_t tick) {
                if (args_.trace && tick % 200 == 0) report_queued_impulses(tick);
            };
            // E11: the last two back-calls (legacy_calls, deleted) as hooks:
            // the own body guard lifted at the session's end, after the
            // journal closed, and the movable objects' description for the
            // --trace line after a snapshot rollback.
            // FULL step AUD3 (audit D9): host support's one order - the
            // sets torn down (step T3), then the guard lifted.
            p.hooks.ended = [this]() {
                bmmo::session::end_session_bodies([this]() { end_trafo_sets(); }, [this]() { own_body_guard_off(); });
            };
            p.hooks.describe_movables = [this]() { return bmmo::physics::describe_movable_objects(engine_->physics()); };
            return p;
        }
        // Declared as each capability's operations arrive (design 2.3).  E3:
        // slew (SessionReady's caps = CAP_LEAD, as this client always sent)
        // and nonblocking_hold (the hold returns to the loop).  E7: every
        // capability the headless client has - own_body_control (make_own,
        // unmake_own), whole_frame with --replay-scripts (read by nothing
        // until E9's bind_world), and the event log's own births.
        bmmo::session::session_capabilities make_capabilities() const {
            bmmo::session::session_capabilities caps;
            caps.own_body_control = true;
            // FULL step R6P: no game drives this client's ball, so a current
            // own life the server never made (its one re-report failed too)
            // is taken out live, the world then agreeing with the server's.
            caps.own_life_take_out = true;
            caps.own_body_in_replay = true;   // step EL8 (gap L, L3)
            caps.slew = true;
            caps.nonblocking_hold = true;
            caps.whole_frame = args_.replay_scripts;
            caps.own_lifecycle = bmmo::session::own_lifecycle_source::event_log;
            // Step T3: the per-player trafo piece sets (--no-trafo-cap: H10).
            // Only with the script replay: the sets' scripts are restored and
            // run inside a replay by its binding (bind_script_replay's trafo
            // part), which --no-script-replay does not install - a replay
            // would set the inputs' flags and run nothing (review 2 of T3).
            caps.trafo_inputs = !args_.no_trafo_cap && args_.script_replay;
            // Step S6 (sector placement design 2.4): this host computes the
            // placement signature at every anchor and builds the copies when
            // the session's world option says so (place_sectors).
            caps.placement = true;
            // Step LVR: the engine's tick runs between pre_step and post_step.
            caps.live_step_in_frame = true;
            return caps;
        }
        // The core's configuration from the arguments (design 1.2).
        bmmo::session::core_config make_core_config() const {
            bmmo::session::core_config c;
            c.journal_checkpoint_ticks = args_.checkpoint_ticks;
            c.journal_final_checkpoints = args_.final_checkpoints;
            c.level = args_.level;
            c.verbose = args_.trace;
            c.restore_recheck = args_.restore_recheck;
            c.two_pass_recheck = args_.two_pass_recheck;
            c.restore_impulses = args_.restore_impulses;
            c.restore_quaternions = args_.restore_quaternions;
            c.restore_clock = args_.restore_clock;
            c.restore_calm = args_.restore_calm;
            c.restore_unit = args_.restore_unit;
            c.restore_contacts = args_.restore_contacts;
            c.contact_flags = args_.contact_flags;
            c.sleep_as_recorded = args_.sleep_as_recorded;
            c.script_replay = args_.script_replay;
            c.savestate = args_.savestate;
            c.script_diff_logs = args_.script_diff_logs;
            c.trace_plan = args_.trace_plan;
            c.remote_births_parked = args_.remote_births_parked;
            c.own_births_parked = args_.own_births_parked;
            c.own_birth_move = args_.own_birth_move;
            c.starved_resync_reports = args_.starved_resync_reports;
            c.remote_cadence_frames = args_.remote_cadence_frames;
            c.telemetry_host = args_.telemetry ? bmmo::session_telemetry_msg::HostHeadless : 0;
            c.rollback = args_.rollback;
            c.correct = args_.correct;
            c.trace = args_.trace;
            c.own_echoes = args_.rollback;
            c.input_rewind = args_.rollback;
            c.own_corrections = args_.rollback;
            c.window_shift = args_.window_shift;
            c.reach_ticks = args_.reach_ticks;
            c.fixed_rewind_cost = args_.rewind_cost;
            c.body_set_corrections = args_.body_set_corrections;
            c.capture_cache = args_.capture_cache;
            if (args_.sparse_capture) c.sparse_capture = args_.sparse_capture;
            // Step SRT4 (review finding 5): --dump-savestate (and its
            // BMMO_DUMP_FINAL_LAG final/ set) and --compare-scripts read the
            // blob and the scripts of every record, which a light record
            // lacks: every replayed tick recorded whole while they run,
            // unless --sparse-capture asks otherwise.
            else if (!args_.dump_savestate_dir.empty() || !args_.compare_scripts_dir.empty()) c.sparse_capture = 1;
            c.sparse_capture_verify = args_.sparse_capture_verify;
            c.accept_protocol = args_.accept_protocol;
            c.world_check = args_.world_check;
            c.inject_fork = args_.inject_fork;   // step FD3b: the core applies it
            for (auto& spec: c.inject_fork)
                if (spec.every) spec.until = args_.inject_until;
            c.heal_miss = args_.heal_miss;
            return c;
        }

        // ------------------------------------------------- inbound capture
        // The wall clock as the session flow reads it, by site: clock_ (step
        // K1), which records into the capture or replays from it (step K3).
        clock_type::time_point wall_now(bmmo::sim::wall_site site) { return clock_->now(site); }

        // Step K7G: an instant that measures the CPU (a frame's start and end:
        // the frame_time line and the SessionTelemetry's times) - the real
        // clock under every clock (a virtual clock's time is not the work's),
        // written into the capture so a replay hands it back.  The main loop's
        // thread only, the capture's owner (no owner check, as sync_report_clock).
        clock_type::time_point measured_now(bmmo::sim::wall_site site) {
            if (inbound_.replaying()) return wall_now(site);
            const auto now = clock_type::now();
            if (inbound_.capturing()) inbound_.clock(site, static_cast<int64_t>(now.time_since_epoch().count()));
            return now;
        }
        // The same for a verdict measured on the real clock (step LVR's heavy
        // frame, the platform's measured_flag); an older capture's replay
        // (the site free) keeps its own.
        bool measured_flag(bmmo::sim::wall_site site, bool live) {
            if (inbound_.replaying()) {
                if (inbound_.is_free(site)) return live;
                int64_t value = 0;
                std::string error;
                if (!inbound_.take_clock(site, value, error)) inbound_diverged(error);
                return value != 0;
            }
            if (inbound_.capturing()) inbound_.clock(site, live ? 1 : 0);
            return live;
        }

        // The system clock in ms since the epoch (the journal header's utc_ms,
        // read at wall_site::journal_utc).
        uint64_t wall_utc_ms(bmmo::sim::wall_site site) { return clock_->utc_ms(site); }

        // Step K4c: a wait through the clock, by site (a virtual clock ends
        // it at its time; the capture's replaying twin sleeps nothing - a
        // replay is unpaced, its clock is the capture's).
        template <class Duration>
        void wall_sleep(bmmo::session::clock_site site, Duration duration) {
            clock_->sleep_for(site, std::chrono::duration_cast<clock_type::duration>(duration));
        }

        // last_report_ is read at construction, before the capture is open:
        // its value goes into the file at the start of run() instead.
        void sync_report_clock() {
            if (inbound_.replaying()) last_report_ = wall_now(bmmo::sim::wall_site::report_init);
            else if (inbound_.capturing())
                inbound_.clock(bmmo::sim::wall_site::report_init,
                               static_cast<int64_t>(last_report_.time_since_epoch().count()));
        }

        // The start of a main-loop pass: its index and the steps before it
        // (the frame index of every record that follows).  False when a
        // replay has reached the end of its capture.
        bool inbound_pass() {
            const uint64_t pass = flow_pass_++;
            if (inbound_.capturing()) inbound_.iteration(pass, flow_steps_);
            if (!inbound_.replaying()) return true;
            if (inbound_.exhausted()) {
                // The live run ended inside its last pass (a break, or the
                // connection lost): a replay that starts one more pass than
                // the capture holds has left the live run's control flow.
                if (inbound_.complete())
                    inbound_diverged("the live run ended before this pass (the capture's end marker)");
                logf("replay-inbound: the capture ends before pass %llu (%s)", static_cast<unsigned long long>(pass),
                     "no end marker: the live run was cut short");
                return false;
            }
            uint64_t index = 0, steps = 0;
            if (!inbound_.take_iteration(index, steps))
                inbound_diverged("expected a loop pass, the capture has " + inbound_.describe_next());
            if (index != pass || steps != flow_steps_)
                inbound_diverged("the capture's pass " + std::to_string(index) + " ran after " + std::to_string(steps)
                                 + " steps, this replay's pass " + std::to_string(pass) + " after "
                                 + std::to_string(flow_steps_));
            return true;
        }

        // A replay that met a read or a pass the live run did not make: the
        // world is no longer the captured one, so it stops here.
        [[noreturn]] void inbound_diverged(const std::string& why) {
            logf("replay-inbound: DIVERGED at pass %llu (%llu steps), %s: %s",
                 static_cast<unsigned long long>(flow_pass_ ? flow_pass_ - 1 : 0),
                 static_cast<unsigned long long>(flow_steps_), inbound_.where().c_str(), why.c_str());
            core_.journal().close("the inbound replay diverged");
            // Step SIO: the journal's posted close and the log are written
            // before the exit (std::exit runs no destructor of this client).
            bmmo::session::io::drain_all(std::chrono::milliseconds(10000));
            std::fflush(stdout);
            std::exit(3);
        }

        void finish_inbound() {
            if (inbound_.capturing()) {
                logf("capture-inbound: %llu passes, %llu steps, %llu messages written",
                     static_cast<unsigned long long>(flow_pass_), static_cast<unsigned long long>(flow_steps_),
                     static_cast<unsigned long long>(inbound_.messages()));
                // Step IOX's audit: this synchronous close (bounded 60 s) runs
                // once, after the last frame (run() has left its loop), so it
                // delays no tick; the process's exit would wait for the pool's
                // join anyway, and write_failed() is final in the line below.
                inbound_.close();
                logf("capture-inbound: writer queue peak %llu bytes", static_cast<unsigned long long>(inbound_.peak_queued()));
                if (inbound_.write_failed())
                    logf("capture-inbound: WRITE FAILED: %s is incomplete (no end marker); do not replay it",
                         args_.capture_inbound.c_str());
            }
            if (inbound_.replaying()) {
                if (!inbound_.exhausted()) {
                    logf("replay-inbound: DIVERGED: the replay stopped at pass %llu with %s left in the capture (%s)",
                         static_cast<unsigned long long>(flow_pass_), inbound_.describe_next().c_str(),
                         inbound_.where().c_str());
                    inbound_failed_ = true;
                } else {
                    logf("replay-inbound: done, %llu passes, %llu steps, %llu messages (%s)",
                         static_cast<unsigned long long>(flow_pass_), static_cast<unsigned long long>(flow_steps_),
                         static_cast<unsigned long long>(inbound_.messages()),
                         inbound_.complete() ? "the capture's end marker reached" : "the capture had no end marker");
                }
                if (args_.replay_free_cost_clock)
                    logf("replay-inbound: %llu captured rewind-cost reads passed over (--replay-free-cost-clock)",
                         static_cast<unsigned long long>(inbound_.free_skipped()));
            }
            if (send_trace_) {
                std::fclose(send_trace_);
                send_trace_ = nullptr;
            }
        }

        // ------------------------------------------------------ networking
        // --trace-sends: before the replay's early return, so a replay's sends
        // can be compared with another binary's.  The build id (SessionReady
        // carries it, a uint16 length and the string) differs between any two
        // builds, so it and its length are replaced by a fixed token first;
        // the size printed is the masked one.
        void trace_send(const void* data, size_t size, int flags) {
            if (!send_trace_) return;
            std::string bytes(static_cast<const char*>(data), size);
            const std::string id = std::string(bmmo::physics::build_id()).substr(0, bmmo::session::MAX_NAME);
            const size_t at = id.empty() ? std::string::npos : bytes.find(id);
            if (at != std::string::npos && at >= 2 &&
                static_cast<unsigned char>(bytes[at - 2]) == (id.size() & 0xff) &&
                static_cast<unsigned char>(bytes[at - 1]) == (id.size() >> 8))
                bytes.replace(at - 2, id.size() + 2, "<build-id>");
            uint64_t h = 1469598103934665603ull;
            for (unsigned char c : bytes) { h ^= c; h *= 1099511628211ull; }
            std::fprintf(send_trace_, "%u %d %zu %016llx\n", static_cast<unsigned>(core_.current_tick()), flags,
                         bytes.size(), static_cast<unsigned long long>(h));
        }

        void send_bytes(const std::string& bytes, int flags) {
            trace_send(bytes.data(), bytes.size(), flags);
            if (inbound_.replaying()) return;   // a replay sends nothing
            transport_->send(connection_, bytes.data(), bytes.size(), flags);
        }

        void announce_map() {
            bmmo::current_map_msg msg{};
            std::memset(&msg.content, 0, sizeof(msg.content));
            msg.content.map.type = bmmo::map_type::OriginalLevel;
            msg.content.map.level = args_.level;
            bmmo::hex_chars_from_string(msg.content.map.md5, bmmo::map::original_map_hashes[std::clamp(args_.level, 0, 13)]);
            // Step CMAP: a custom map is announced as the retail mod announces one BML+ loaded (OnLoadObject: type
            // CustomMap, the file's md5, the slot it went into); the server runs it if it has a file of that md5.
            if (!args_.map.empty()) {
                msg.content.map.type = bmmo::map_type::CustomMap;
                if (!bmmo::md5::of_file(args_.map, msg.content.map.md5))
                    logf("--map: cannot read %s; the server will refuse the map", args_.map.c_str());
            }
            msg.content.sector = 1;
            msg.content.type = bmmo::current_map_state::EnteringMap;
            trace_send(&msg, sizeof(msg), bmmo::net::kSendReliable);
            if (inbound_.replaying()) return;
            transport_->send(connection_, &msg, sizeof(msg), bmmo::net::kSendReliable);
        }

        void room_request(bmmo::room::action action, uint32_t room, const std::string& name = "") {
            bmmo::room_request_msg req;
            req.action = action;
            req.room = room;
            req.name = name;
            req.mode = bmmo::room::mode::Physics;
            req.serialize();
            send_bytes(req.raw.str(), bmmo::net::kSendReliable);
        }

        void handle_room_state(const bmmo::room_state_msg& msg) {
            in_room_ = msg.own_room != 0;
            if (!in_room_) {
                if (args_.host || join_sent_) return;
                uint32_t target = args_.room;
                if (target == 0)   // prefer a lobby; a running room means a late join (design 9.3)
                    for (const auto& r: msg.rooms)
                        if (r.room_phase == bmmo::room::phase::Lobby) { target = r.id; break; }
                if (target == 0 && !msg.rooms.empty()) target = msg.rooms.front().id;
                if (target == 0) {
                    if (!msg.rooms.empty() || list_retries_++ % 20 == 0) logf("no lobby room to join yet (%zu rooms)", msg.rooms.size());
                    wall_sleep(bmmo::session::clock_site::wait_room_list, std::chrono::milliseconds(500));
                    room_request(bmmo::room::action::List, 0);
                    return;
                }
                // --join-cue (step DX9): the room is known; the Join waits for
                // the cue (the run loop).
                if (cued_join() && !cue_joined_) {
                    if (cue_room_ != target) logf("--join-cue: room %u found; the Join waits for the cue", target);
                    cue_room_ = target;
                    return;
                }
                logf("joining room %u", target);
                join_sent_ = true;
                room_request(bmmo::room::action::Join, target);
                return;
            }
            room_id_ = msg.own_room;
            bool own_ready = true;
            for (const auto& m: msg.members)
                if (m.id == core_.own_id()) own_ready = m.ready;
            if (!own_ready && !level_finished_) {
                // First time, or the room went back to the lobby (session ended
                // by the server, host restart): ready again, at most once a second.
                const auto now = wall_now(bmmo::sim::wall_site::room_ready);
                if (!ready_sent_ || now - last_ready_sent_ > std::chrono::seconds(1)) {
                    ready_sent_ = true;
                    last_ready_sent_ = now;
                    logf("in room %u with %zu members; ready", room_id_, msg.members.size());
                    room_request(bmmo::room::action::Ready, room_id_);
                }
                return;
            }
            if (args_.host && !start_sent_ && static_cast<int>(msg.members.size()) >= args_.expect) {
                bool all_ready = true;
                for (const auto& m: msg.members) all_ready = all_ready && m.ready;
                if (all_ready) {
                    start_sent_ = true;
                    logf("all %zu members ready, starting the physics session", msg.members.size());
                    room_request(bmmo::room::action::Start, room_id_);
                }
            }
        }

        // ---------------------------------------------------------- session
        void begin_session(const bmmo::session_start_msg& msg) {
            // --ready-at-ms (step T2): this life's hold.
            ready_hold_ms_ = lives_begun_ < args_.ready_at_ms.size() ? args_.ready_at_ms[lives_begun_] : 0;
            if (ready_hold_ms_) logf("--ready-at-ms: life %zu's load waits until %u ms of the run", lives_begun_ + 1, ready_hold_ms_);
            ++lives_begun_;
            level_finished_ = false;
            session_map_ = msg.map;
            // The session's parameters and the core's fresh state (shared-core
            // design E3: session_client_core::begin).
            rejoin_waiting_ = false;   // step F0: the rejoin's next life began (or was refused)
            switches_checked_ = false;  // step F0: each life compares the switches with its own first tick
            if (core_.begin(msg, make_core_config()).refused) {
                ended_ = true;
                return;
            }
            // This client's fresh runtime state.
            navigation_known_ = false;
            outside_force_blocks_.clear();   // step DX3: read again with the graph
            // Step M0: the own navigation replica of the previous session is
            // forgotten with it.  The level is loaded again (on a rebooted
            // engine when it was still running), so the record named a ball
            // of the old world; kept, own_body_upkeep took the new ball (the
            // same name) for already driven and never attached a replica, and
            // the own ball of the next session ignored its keys (found by the
            // --rejoin-at smoke run: the rejoiner's own ball 80 m off the
            // server's clone 270 ticks after its spawn, every mirror of it exact).
            own_replica_ = bmmo::game::own_replica{};
            revive_navigations_.clear();
            local_births_.clear();
            manager_activations_.clear();
            script_order_.clear();
            activations_replayed_ = 0;
            cell_write_logs_ = 0;
            beam_done_ = false;
            beam2_done_ = false;
            more_beams_done_.assign(args_.more_beams.size(), false);
            sector_at_done_.assign(args_.sector_at.size(), false);
            own_group_set_ = false;
            own_capture_.valid = false;
            scripts_.clear();
            cells_memo_.drop();   // step OPB: a new selection, a new memo
            script_activations_.clear();
            script_reset_ticks_.clear();
            reset_guard_.restore(engine_->context());
            // FULL step N3K: the previous session's checkpoint hold handed
            // back, like the reset guard (base.cmo's Gameplay_Events survives
            // a level exit, and a held block no longer names the manager).
            if (!checkpoint_hold_.restore(engine_->context()))
                logf("the previous checkpoint hold could not be handed back to its retail source; its parameter stays");
            checkpoint_held_ = false;
            // The previous session's split handed back, like the reset guard:
            // base.cmo's chain survives a level exit, and a split it still
            // carried would have this anchor's apply refuse.
            checkpoint_phase_.restore(engine_->context());
            // N2's pins handed back the same way (step B2SW): a pin made on
            // top of the previous session's would take its constant for the
            // retail source.
            if (const int left = bmmo::game::unpin_checkpoint_deactivation(engine_->context(), deactivate_pins_))
                logf("the chains' sector deactivation: %d input(s) could not be handed back and stay on their constant", left);
            // The chain's own [0][1] the same way (step B2SX).
            if (!chain_cell_split_.restore(engine_->context()))
                logf("the checkpoint chain's sector cell could not be handed back to IngameParameter; the copy stays");
            // The tutorial's frame-9 hold the same way (step RK3H): base.cmo's
            // Gameplay_Tutorial survives a level exit.
            if (!tutorial_hold_.restore(engine_->context()))
                logf("the Level 1 tutorial's frame-9 hold could not be handed back; its constant stays");
            // The depth test's pin the same way (FULL step PRX): base.cmo's
            // Gameplay_Ingame survives a level exit.
            if (!depth_test_.restore(engine_->context()))
                logf("the depth test's Test could not be handed back; its constant stays");
            trafo_catchup_.restore(engine_->context());   // step TSK
            proximity_catchup_.restore(engine_->context());   // step PCU
            sector_manager_id_ = 0;
            // Step T3: the previous session's sets went at its end; the
            // registry and its level reference start over (a reboot below
            // replaces every object they name).
            end_trafo_sets();
            trafo_registry_.clear();
            trafo_registry_.set_reference(bmmo::game::trafo_reference{});
            leave_unphys_tick_ = 0;
            leave_trafo_tick_ = 0;
            // Step S6: the previous session's copies, whatever comes next (a
            // reboot below, or a level load over a level that is not running).
            // Step G3: the proximity union's rewire first (it may have rewired
            // a copy's blocks), as the server's world releases it.
            release_proximity("a new session begins");
            release_placement("a new session begins");
            // --join-cue (step DX9): the level loaded ahead and held is this
            // session's - no reboot, no load (its counters were recorded while
            // it loaded); load_step anchors at once.  Once only: a later
            // session (a rejoin) loads as usual.
            if (preloaded_level_ >= 0) {
                const int preloaded = preloaded_level_;
                preloaded_level_ = -1;
                if (preloaded == core_.level() && bmmo::game::script_active(engine_->context(), "Gameplay_Ingame")) {
                    logf("--join-cue: session %u takes level %d as loaded ahead: no reboot, no load", core_.session_id(),
                         preloaded);
                    engine_->clear_keys();
                    load_waited_ = 0;
                    core_.level_requested();
                    return;
                }
                logf("--join-cue: the level loaded ahead (%d) is not session %u's (%d): loaded again", preloaded,
                     core_.session_id(), core_.level());
            }
            if (bmmo::game::script_active(engine_->context(), "Gameplay_Ingame")) {
                // Restart (host started the room again): reboot to the menu.
                // (The mirrors and the relay's bookkeeping were cleared here
                // until E11; core_.begin cleared the map before this branch,
                // so the loop never ran.  Mirrors a SessionEnd did not take
                // out are not taken out here either, as before.)
                logf("session %u: level still loaded, rebooting the engine", core_.session_id());
                if (!boot_engine()) { ended_ = true; return; }
            }
            engine_->clear_keys();
            engine_->request_level(core_.level());
            load_waited_ = 0;
            level_sequencers_.clear();
            level_proximities_.clear();
            core_.level_requested();
        }

        void load_step() {
            std::string error;
            if (bmmo::game::script_active(engine_->context(), "Gameplay_Ingame")) {
                anchor();
                return;
            }
            if (!engine_->level_request().error.empty()) {
                logf("level request failed: %s", engine_->level_request().error.c_str());
                ended_ = true;
                return;
            }
            // Design 9.26: the mechanism Sequencer counters as the level file
            // has them, recorded on first sight while the level loads; step Q:
            // the proximity countdowns, recorded the same way (one copy for
            // every host, step HU1).
            bmmo::game::capture_level_file_counters(engine_->context(), level_sequencers_, level_proximities_,
                                                    [](const std::string& line) { logf("%s", line.c_str()); });
            // Step T3 (trafo-replication design 2.4 step 6): the 8 original
            // trafo scripts' values as Balls.nmo has them, before any
            // original explosion, for every copy this session builds.
            capture_trafo_reference("the load");
            if (++load_waited_ > args_.anchor_timeout) {
                logf("Gameplay_Ingame never activated");
                ended_ = true;
                return;
            }
            if (!engine_->tick(error)) { logf("tick failed: %s", error.c_str()); ended_ = true; }
        }

        void anchor() {
            std::string error;
            CKIpionManager* physics = engine_->physics();
            // FULL step H1X: the paper hull compiled from the template body
            // before anything can physicalize a paper ball (game/hull_template.hpp).
            // A hull that does not hold the template's build ends the session,
            // as a failed clock reset does (this world would differ).
            if (bmmo::game::build_hull_templates(bmmo::physics::physics_direct(physics), "the anchor",
                                                 [](const std::string& line, bool failed) {
                                                     logf("%s%s", failed ? "ERROR: " : "", line.c_str());
                                                 }) < bmmo::game::kTemplatedHullCount) {
                logf("anchor: a templated hull does not hold the template's build; session ended");
                ended_ = true;
                return;
            }
            if (!bmmo::physics::reset_session_clock(physics, core_.seed(), error)) { logf("clock reset: %s", error.c_str()); ended_ = true; return; }
            // Design 9.26 / step Q: the mechanisms' Sequencer counters and the
            // proximity blocks' countdown phase are the level file's on every
            // side (one copy for every host, step HU1).
            bmmo::game::restore_level_file_counters(engine_->context(), level_sequencers_, level_proximities_,
                                                    [](const std::string& line) { logf("%s", line.c_str()); });
            // Step S6 (sector placement design 2.4): after the restores (a
            // copy inherits its source's level-file counters), before the
            // hash, the selection and every pass; a refusal ends the session
            // here, as a failed hash does.
            uint64_t placement_signature = 0;
            if (!place_sectors(placement_signature)) { ended_ = true; return; }
            bmmo::physics::world_hash hash;
            if (!bmmo::physics::capture_world_hash(physics, hash, error)) { logf("hash: %s", error.c_str()); ended_ = true; return; }
            if (!bmmo::physics::install_player_collision_filter(physics, "P#", error)) logf("collision filter: %s", error.c_str());
            bmmo::physics::drain_event_log(physics);
            read_ball_rows();
            // Sectors are inputs to the whole session (session/sector_union.hpp):
            // the level's own checkpoint chain no longer runs the manager here
            // (the server's world holds its copy too); the detect block in the
            // frame loop stamps whatever sector the chain writes, --start-sector
            // (design 9.25 harness) is stamped on the first assigned frame, and
            // the union runs the passes - ours and the other members' - before
            // the step of the tick each is due at.  Sector 1 is the level's own
            // on every side, and the anchor hash is unaffected: nothing is
            // activated before the server's world has.  The core sets both
            // (shared-core design E8: session_client_core::anchor, from the
            // report); the cell is read here, where it always was.
            int sector_cell = 0;
            if (CKDataArray* parameters = engine_->data_array("IngameParameter"))
                parameters->GetElementValue(0, 1, &sector_cell);
            // The script replay (game/script_replay.hpp): the mechanism scripts
            // whose state travels with the rollback records, and the hooks
            // that carry the force blocks' controllers through the bridge.
            // The session core's selection (step P): the trafo scripts with
            // the mechanism scripts and the sector manager.
            // Step T3: with the trafo as an input the originals never run
            // and are not selected; the sets' scripts travel beside the
            // selection as the trafo part (trafo-replication design 4.3).
            scripts_ = args_.script_replay ? bmmo::game::session_script_selection(engine_->context(), core_.trafo_active())
                                           : bmmo::game::script_replay::selection{};
            cells_memo_.drop();   // step OPB: a new selection, a new memo
            script_activations_ = bmmo::game::session_script_activations(engine_->context(), scripts_);
            // The trafo explosion pieces (step P): never a BodyRevived.
            explosion_pieces_ = bmmo::game::explosion_pieces(engine_->context());
            // The force hooks over this engine (game/host_backend.hpp, step HU1:
            // one copy for every host).
            script_hooks_ = bmmo::game::force_hooks_for(bmmo::physics::physics_direct(engine_->physics()));
            anchor_trafo();
            // Step G3 (world-agreement-gaps-design.md 2.3, 2.4): in every
            // session (the union is always on since step UOFF; the core
            // refuses a SessionStart without the bit) the mechanism
            // proximity blocks and their
            // identity reads are rewired right after the selection (after
            // the placement's apply), and the core places them before every
            // live and replayed tick (platform place_probes); the signature
            // goes into SessionReady.  A refused rewire ends the session here,
            // as a refused placement does.
            uint64_t probe_signature = 0;
            if (core_.proximity_union_active() && !rewire_proximity(probe_signature)) { ended_ = true; return; }
            // FULL step WFA (world-agreement-gaps-design.md §4.3, "As built
            // (step WFA)"): every other force block by its world-independent
            // name, after the placement and the union's copy step, before the
            // first capture (game/force_block_alias.hpp, one copy for every
            // host).
            bmmo::game::build_force_alias_table(force_aliases_, engine_->context(), proximity_.copied_blocks());
            logf("%s", force_aliases_.summary().c_str());
            install_controller_alias();
            // Step RK2 (record-format-gaps design 2.2): the array-read
            // census after the rewire and the placement, one log line per
            // unrecorded read; its counts go into the status line.
            array_reads_ = bmmo::game::array_reads::anchor_log(engine_->context(), scripts_, args_.level,
                                                               [this](const std::string& line) { logf("%s", line.c_str()); });
            if (!scripts_.empty()) {
                const auto st = bmmo::game::script_replay::describe(engine_->context(), scripts_);
                logf("script replay: %d scripts (%d active) + %d satellite blocks, %d blocks, %d parameters, %d force blocks, %d opaque: %s",
                     st.scripts, st.active, st.satellites, st.blocks, st.parameters, st.force_blocks, st.opaque,
                     bmmo::game::script_replay::names(engine_->context(), scripts_).c_str());
            } else if (args_.script_replay) {
                logf("script replay: no mechanism script in this level");
            }
            // The retail sector resets (a death's, a level reset's) neutralized
            // for the session, as the retail mod does (game/sector_reset_guard.hpp):
            // the server's world never resets, so neither may this client.
            {
                const std::string trouble = reset_guard_.resolve(engine_->context());
                if (!trouble.empty())
                    logf("the retail sector resets were NOT neutralized (%s): a death will reset this client's sector", trouble.c_str());
            }
            resetpoint_seen_ = level_resetpoint();
            {
                std::string hold_error;
                // FULL step N3K: the shared helper, which records what it
                // replaced for keep() and restore().
                checkpoint_held_ = checkpoint_hold_.apply(engine_->context(), hold_error);
                if (checkpoint_held_)
                    logf("the level's checkpoint sector activation is held: a crossing is stamped %u ticks ahead",
                         static_cast<unsigned>(core_.sector_lead_ticks()));
                else
                    logf("the level's checkpoint sector activation was NOT held (%s): crossings activate here at "
                         "once and are reported after the fact - this client is out of lockstep on every sector it enters",
                         hold_error.c_str());
            }
            {
                // N2 (step B2SW, game/sector_deactivate_pin.hpp): the held
                // chains' deactivate cell pinned to 0, as the retail mod does,
                // so an own crossing in the frame of a union pass deactivates
                // nothing in this world either.
                std::string report;
                const int pinned = bmmo::game::pin_checkpoint_deactivation(engine_->context(), report, &deactivate_pins_);
                logf("the chains' sector deactivation (IngameParameter[0][2]) pinned to 0 in %d of 2 (%s)", pinned,
                     report.c_str());
            }
            // Step CMF (game/unique_part_names.hpp): a level object named like
            // a module's part gets a name of its own, as in the server's world.
            for (const std::string& line: bmmo::game::unique_part_names(engine_->context())) logf("%s", line.c_str());
            {
                // FULL step PRX (game/depth_test.hpp): Gameplay_Ingame/
                // DepthTest's Test pinned; the core runs its rule at one point
                // of every live and replayed tick (platform depth_test), as
                // the server's world does.  Handed back at the next session's
                // start (above), kept by the frame guard.
                if (!depth_test_.restore(engine_->context()))
                    logf("the depth test's previous pin could not be handed back; its constant stays");
                const std::string trouble = depth_test_.apply(engine_->context());
                if (trouble.empty())
                    logf("the depth test runs as a rule at one tick in every world: %s", depth_test_.where().c_str());
                else
                    logf("the depth test was NOT pinned (%s): the level's block runs here, refused by the body guard",
                         trouble.c_str());
            }
            {
                // Step TSK (game/trafo_catchup.hpp): the Trafo Manager's poll
                // for the own ball's poses inside a re-step, which no live
                // frame polls.
                trafo_catchup_.restore(engine_->context());
                const std::string trouble =
                        args_.trafo_catchup ? trafo_catchup_.resolve(engine_->context()) : "--no-trafo-catchup";
                if (trouble.empty()) logf("trafo catch-up: the Trafo Manager's poll found, radius %.2f", trafo_catchup_.radius());
                else logf("trafo catch-up: off (%s)", trouble.c_str());
                // Step PCU (game/proximity_catchup.hpp): the same for the
                // checkpoints' and the extra lives' own-ball polls.
                proximity_catchup_.restore(engine_->context());
                if (args_.trafo_catchup) logf("%s", proximity_catchup_.resolve(engine_->context()).c_str());
            }
            {
                // The chain's own phase cell (game/checkpoint_phase.hpp): its
                // writes no longer reach the cell the sector's modules branch on.
                const std::string trouble = checkpoint_phase_.apply(engine_->context());
                if (trouble.empty())
                    logf("the checkpoint chain's phase cell is split: %s", checkpoint_phase_.describe().c_str());
                else
                    logf("the checkpoint chain's phase cell was NOT split (%s): a crossing 3 ticks after a sector pass "
                         "can cancel that pass's module Physicalize on this client", trouble.c_str());
            }
            if (checkpoint_held_) {
                // Step B2SX (game/sector_cell_split.hpp): the held chain's
                // [0][1] write goes to a private cell, which the own sector
                // poll reads; the manager reads only the union's passes, so an
                // own crossing of K in the frame of a pass of J activates J.
                const std::string trouble = chain_cell_split_.apply(engine_->context());
                if (trouble.empty())
                    logf("the checkpoint chain's sector cell is split: %s", chain_cell_split_.describe().c_str());
                else
                    logf("the checkpoint chain's sector cell was NOT split (%s): an own crossing in the frame of a pass of "
                         "another sector makes the manager activate the crossed one here", trouble.c_str());
            }
            // Step RK3 (record-format-gaps-design.md 8 row K3 = C4, option
            // (c)): the Level 1 tutorial's exit event, found now; the core
            // activates it before frame 10 (platform tutorial_exit).
            tutorial_exit_.clear();
            if (core_.tutorial_off()) {
                const std::string trouble = tutorial_exit_.resolve(engine_->context());
                if (trouble.empty())
                    logf("the Level 1 tutorial is switched off before frame %d (world option session clock): %s",
                         bmmo::game::kTutorialExitFrame, tutorial_exit_.where.c_str());
                else
                    logf("the Level 1 tutorial's exit was NOT found (%s): the tutorial freezes this world at its own moments",
                         trouble.c_str());
                // Step RK3H (the user, 2026-10-29: 'Hold frame-9 write'): the
                // tutorial's first write (0, frame 9) held at the in-play
                // factor from this anchor on, so this world never freezes
                // before the exit takes in frame 16.  Handed back at the next
                // session's start (above), kept by the frame guard.
                if (!tutorial_hold_.restore(engine_->context()))
                    logf("the Level 1 tutorial's previous frame-9 hold could not be handed back; its constant stays");
                const std::string hold_trouble = tutorial_hold_.apply(engine_->context());
                if (hold_trouble.empty())
                    logf("the Level 1 tutorial's frame-%d freeze is held: %s", bmmo::session::SESSION_CLOCK_TUTORIAL_FREEZE_FRAME,
                         tutorial_hold_.where.c_str());
                else
                    logf("the Level 1 tutorial's frame-%d freeze was NOT held (%s): this world freezes from that frame until "
                         "the exit takes", bmmo::session::SESSION_CLOCK_TUTORIAL_FREEZE_FRAME, hold_trouble.c_str());
            }
            if (args_.start_sector > 0) {
                // Before the assignment: pending until the first assigned
                // frame (session_client_core::request_sector, E8).
                core_.request_sector(args_.start_sector, "--start-sector");
                logf("--start-sector %d will be stamped %u ticks ahead of the first assigned frame", args_.start_sector,
                     static_cast<unsigned>(core_.sector_lead_ticks()));
            }
            rebases_ = 0;
            event_hold_.restart_count();
            // FULL step R6H: --force-own-move, armed once (the first own birth
            // after the first anchor).
            if (args_.force_own_move && !force_own_move_armed_) {
                force_own_move_armed_ = true;
                core_.force_own_move(args_.force_own_move, args_.force_own_move_after);
            }
            // The phase, the pacer's origin (hooks.numbering_restarted), the
            // hold, SessionReady and the journal (shared-core design E3:
            // session_client_core::anchor).
            bmmo::session::anchor_report report;
            report.hash = hash;
            report.physics_sha256 = sizeof(void*) == 8 ? "headless-64" : "headless-32";
            report.build_id = bmmo::physics::build_id();
            report.own_name = args_.name;
            report.load_ticks = load_waited_;
            report.sector_cell = sector_cell;
            // The world's signature (step S6); --placement-signature (the
            // step S5 test switch, design 7.4 "mismatch") replaces it.
            report.placement = args_.placement_signature_given ? args_.placement_signature : placement_signature;
            report.probes = probe_signature;   // step G3
            if (args_.placement_signature_given)
                logf("--placement-signature: reporting %016llx instead of the world's %016llx",
                     static_cast<unsigned long long>(args_.placement_signature),
                     static_cast<unsigned long long>(placement_signature));
            core_.anchor(report);
        }

        // Step G3 (world-agreement-gaps-design.md 2.3): the mechanism class of
        // the proximity union (the selection's scripts but the keep-local
        // ones), with the union rules and the level's reset point and ball
        // names; the signature for SessionReady.  False: refused (logged).
        bool rewire_proximity(uint64_t& signature) {
            CKContext* context = engine_->context();
            CKIpionManager* physics = engine_->physics();
            proximity_.has_body = [physics](CK3dEntity* entity) {
                PhysicsObject* object = physics && entity ? physics->GetPhysicsObject(entity, FALSE) : nullptr;
                return object && object->m_RealObject;
            };
            const bmmo::game::script_replay::selection sel =
                scripts_.empty() ? bmmo::game::session_script_selection(context, core_.trafo_active()) : scripts_;
            auto options = bmmo::game::proximity_union::level_options(context);
            // Step Q7 (world-agreement-gaps-design.md 2.10): the per-player
            // units copied K times under WORLD_PLAYER_MECHANISMS.
            options.slots = core_.mechanism_slots();
            matrix_ids_.clear();   // matrix_entity's premise is asked of one level only
            const std::string error = proximity_.rewire(context, bmmo::game::probe_class::mechanism, sel, options, script_hooks_);
            script_hooks_.slots = proximity_.hooked_slots();
            proximity_.recorded_slots().select(bmmo::session::bound_member_slots(core_.member_lives(), core_.next_tick()));
            for (const std::string& line: proximity_.lines()) logf("%s", line.c_str());
            if (!error.empty()) {
                logf("the proximity union (world option) refused: %s", error.c_str());
                return false;
            }
            install_controller_alias();   // step Q7 (§4.3): the units' force blocks by their world-independent names
            signature = proximity_.signature(bmmo::game::probe_class::mechanism);
            logf("proximity union: %zu mechanism blocks, %zu identity reads rewired, signature %016llx",
                 proximity_.probe_count(), proximity_.identity_count(), static_cast<unsigned long long>(signature));
            return true;
        }

        // The union's sources back and its objects gone, before the engine
        // that holds them goes or another anchor rewires (step G3; §2.4's
        // session-end release).
        void release_proximity(const char* why) {
            if (!engine_ || (!proximity_.probe_count() && !proximity_.identity_count() && !proximity_.unit_count())) return;
            const size_t copies = proximity_.copy_count();
            const int restored = proximity_.release(engine_->context());
            matrix_ids_.clear();
            install_controller_alias();
            logf("proximity union released (%s): %d inputs back, %zu unit copies destroyed", why, restored, copies);
        }

        // The savestate's controller alias (physics_savestate.hpp, one
        // function per physics manager; world agreement §4.3, step Q7): the
        // trafo sets' names while the sets run, then the per-player units'
        // force blocks while the union holds them, then (FULL step WFA)
        // every other force block of the anchor's table, else the own name.
        void install_controller_alias() {
            if (!engine_) return;
            if (!trafo_on_ && !proximity_.slots() && !force_aliases_.built()) {
                bmmo::physics::set_controller_alias(engine_->physics(), {});
                return;
            }
            bmmo::physics::set_controller_alias(engine_->physics(), [this](const char* name, std::string& alias) {
                if (trafo_on_ && bmmo::game::trafo_controller_alias(trafo_registry_, name, alias)) return true;
                if (proximity_.controller_alias(name, alias)) return true;
                return force_aliases_.alias(name, alias);
            });
        }

        // The sector placement of this world (docs/sector-placement-design.md
        // 2.3, 2.4; step S6): the core decides (placement_active: the world
        // option and the capability); the host logic - the apply with its
        // hot-source hooks, the option-off release policy and the signature -
        // is game/sector_placement.hpp's place_at_anchor, the one copy the
        // server's physics_world::place_sectors calls too (step HU1).  False:
        // the anchor is refused (logged).
        bool place_sectors(uint64_t& signature) {
            std::string error;
            if (bmmo::game::place_at_anchor(placement_, engine_->context(), bmmo::physics::physics_direct(engine_->physics()),
                                            core_.placement_active(), -1,
                                            [](const std::string& line) { logf("%s", line.c_str()); }, signature, error))
                return true;
            logf("%s", error.c_str());
            return false;
        }

        // The copies this process made, released before the engine that
        // holds them goes (sector placement design 2.3, As built (step S2):
        // the context reset destroys a copy's objects in CK's hash order, so
        // a P_Extra copy must be torn down root first).
        // The release is game/sector_placement.hpp's release_placement (step
        // S10, one helper for the server's world, this host and the retail
        // core host).
        void release_placement(const char* why) {
            if (!engine_) return;
            bmmo::game::release_placement(placement_, engine_->context(), why,
                                          [](const std::string& line) { logf("%s", line.c_str()); });
        }

        // hold_sector, request_sector and the sector lead moved into the
        // shared core at E8 (client_core_frame.cpp).  What stays is their
        // platform half (make_platform: sector_manager_active, run_sector,
        // record_activation, poll_sector).

        // One pass of the sector union: deactivate nothing, activate `sector`,
        // run Gameplay_SectorManager from its start - the writes the server's
        // update_sectors() makes (platform run_sector).
        void start_sector(int sector) {
            CKDataArray* parameters = engine_->data_array("IngameParameter");
            CKBehavior* manager = bmmo::game::find_root_script(engine_->context(), "Gameplay_SectorManager");
            if (!parameters || !manager) {
                logf("--start-sector %d: IngameParameter or Gameplay_SectorManager is missing", sector);
                return;
            }
            bmmo::game::run_sector_pass(engine_->context(), parameters, manager, sector);   // step HU1: one copy
        }

        // The own sector poll's platform half (platform poll_sector, E8): a
        // moved resetpoint (the own ball's crossing; logged with where the
        // ball is), the sector cell the level's scripts last wrote, and
        // whether the checkpoint chain's manager run is held.  The core
        // decides what the crossing is (session_client_core::poll_own_sector).
        bmmo::session::sector_poll poll_sector(uint32_t tick) {
            bmmo::session::sector_poll poll;
            const VxVector reset = level_resetpoint();
            const bool resetpoint_moved = reset != resetpoint_seen_;
            if (resetpoint_moved) {
                resetpoint_seen_ = reset;
                VxVector at(0.0f, 0.0f, 0.0f);
                if (CK3dEntity* ball = current_ball()) ball->GetPosition(&at);
                logf("resetpoint now (%.2f,%.2f,%.2f) at tick %u, own ball at (%.2f,%.2f,%.2f)",
                     reset.x, reset.y, reset.z, tick, at.x, at.y, at.z);
            }
            poll.resetpoint_moved = resetpoint_moved;
            if (chain_cell_split_.applied()) {
                // Step B2SX: the chain's own copy, which no pass writes.
                int sector = 0;
                poll.cell_read = chain_cell_split_.read(engine_->context(), sector);
                poll.cell = sector;
                poll.cell_private = true;
            } else if (CKDataArray* parameters = engine_->data_array("IngameParameter")) {
                int sector = 0;
                poll.cell_read = parameters->GetElementValue(0, 1, &sector) != 0;
                poll.cell = sector;
            }
            poll.checkpoint_held = checkpoint_held_;
            if (CKDataArray* level = engine_->data_array("CurrentLevel")) {
                int phase = 0;
                poll.phase_read = level->GetElementValue(0, 4, &phase) != 0;
                poll.phase = phase;
            }
            return poll;
        }

        // struct own_life and the own lives - the beam, the own births'
        // records, the own body re-made and taken out at the history's
        // changes, the records' retirement, rebase and set-aside - moved into
        // the shared core at E7 (client_core_lifecycle.cpp).  What stays is
        // their platform half (make_platform: make_own, unmake_own,
        // own_birth_capture, ball_recipe_of).

        // The navigation replica shut down before the core goes: its
        // controllers would otherwise point into it.  The input of the next
        // step re-creates them on the new core, as the server's PreSimulate
        // pass does.
        void own_navigation_off(const std::string& entity, uint32_t tick) {
            if (!own_replica_.active || own_replica_.entity != entity) return;
            const bmmo_physics_nav_state off{};
            std::string error;
            if (!bmmo::physics::navigation_set_state(engine_->physics(), own_replica_.entity.c_str(), off, error))
                logf("own body at tick %u: navigation shutdown: %s", tick, error.c_str());
        }

        // The own body taken out (platform unmake_own: the core mutes the
        // event log around it, and logs a failure): the navigation replica
        // shut down first, the entity put at the pose its Physicalize
        // carried, where the body is made again.  Step EL8: a replayed own
        // death (`death`) leaves the replica as the live death left it; a
        // navigation made for a revive goes with the body.  The body part is
        // host support's (make_own_body / unmake_own_body, shared with the
        // retail core host).
        bool unmake_own_body(const std::string& name, const float position[3], const float rotation[9], uint32_t tick,
                             bool death, std::string& error) {
            if (revive_navigations_.erase(name)) {
                std::string nav_error;
                if (!bmmo::physics::navigation_destroy(engine_->physics(), name.c_str(), nav_error))
                    logf("own body at tick %u: the revive's navigation of %s: %s", tick, name.c_str(), nav_error.c_str());
            } else if (!death) {
                own_navigation_off(name, tick);
            }
            auto* entity = CK3dEntity::Cast(engine_->context()->GetObjectByNameAndParentClass(
                    const_cast<CKSTRING>(name.c_str()), CKCID_3DENTITY, nullptr));
            bmmo::physics::physics_direct direct(engine_->physics());
            return bmmo::game::unmake_own_body(direct, entity, name, position, rotation, error);
        }

        // The own body made again the way the server makes it (platform
        // make_own: the core mutes the event log around it, then logs and
        // counts what it did): a body still there taken out first, the pose,
        // recipe and group its Physicalize carried, and a spawn's kick.
        // Step EL8: a revived life (with_replica) gets the navigation the
        // replay drives it with (host support's attach_revive_navigation).
        bmmo::session::own_body_made remake_own_body(const bmmo::session::own_body_spec& spec) {
            own_navigation_off(spec.entity, spec.tick);
            auto* entity = CK3dEntity::Cast(engine_->context()->GetObjectByNameAndParentClass(
                    const_cast<CKSTRING>(spec.entity.c_str()), CKCID_3DENTITY, nullptr));
            bmmo::physics::physics_direct direct(engine_->physics());
            bmmo::session::own_body_made made = bmmo::game::make_own_body(direct, entity, spec);
            bmmo::physics::hull_probe(engine_->physics(), spec.entity.c_str(), "own_remade");
            if (made.made && spec.with_replica) {
                const int ball_type = ball_type_of(spec.entity);
                const float force =
                        ball_type >= 0 && ball_type < static_cast<int>(ball_rows_.size()) ? ball_rows_[ball_type].force : 0.0f;
                bool created = false;
                std::string error;
                if (!bmmo::game::attach_revive_navigation(direct, navigation_, own_replica_, spec.entity, force, created,
                                                          error))
                    logf("own body at tick %u: the revive's navigation of %s: %s", spec.tick, spec.entity.c_str(),
                         error.c_str());
                if (created) revive_navigations_.insert(spec.entity);
            }
            return made;
        }

        void read_ball_rows() {
            ball_rows_.clear();
            if (CKDataArray* table = engine_->data_array("Physicalize_GameBall")) {
                const int rows = table->GetRowCount();
                for (int row = 0; row < rows; ++row) {
                    ball_row entry;
                    char name[128] = {};
                    table->GetElementStringValue(row, 0, name, static_cast<int>(sizeof(name)));
                    name[sizeof(name) - 1] = 0;
                    entry.name = name;
                    table->GetElementValue(row, 1, &entry.friction);
                    table->GetElementValue(row, 2, &entry.elasticity);
                    table->GetElementValue(row, 3, &entry.mass);
                    table->GetElementValue(row, 5, &entry.linear_damp);
                    table->GetElementValue(row, 6, &entry.rot_damp);
                    table->GetElementValue(row, 7, &entry.force);
                    ball_rows_.push_back(entry);
                }
            }
        }

        int ball_type_of(const std::string& name) const {
            for (size_t i = 0; i < ball_rows_.size(); ++i)
                if (ball_rows_[i].name == name) return static_cast<int>(i);
            return -1;
        }

        // The retail "physicalize new Ball" recipe (see physics_world::retail_recipe).
        void fill_retail_recipe(int ball_type, bmmo::session::ball_recipe& r) const {
            r = {};
            if (ball_type < 0 || ball_type >= static_cast<int>(ball_rows_.size())) return;
            const ball_row& row = ball_rows_[ball_type];
            r.fixed = false;
            r.start_frozen = false;
            r.enable_collision = true;
            r.calc_mass_center = false;
            r.friction = row.friction;
            r.elasticity = row.elasticity;
            r.mass = row.mass;
            r.linear_damp = row.linear_damp;
            r.rot_damp = row.rot_damp;
            r.collision_surface = row.name + "_Mesh";
            if (row.name == "Ball_Paper") {
                r.convex_meshes.push_back(row.name + "_Mesh");
            } else {
                bmmo::session::ball_recipe::sphere sphere;
                sphere.radius = 2.0f;
                r.balls.push_back(sphere);
            }
        }

        uint32_t current_tick() const { return core_.current_tick(); }

        CK3dEntity* current_ball() const {
            CKDataArray* level = engine_->data_array("CurrentLevel");
            if (!level) return nullptr;
            return CK3dEntity::Cast(level->GetElementObject(0, 1));
        }

        // The level's current resetpoint, CurrentLevel[0,3] - where the retail
        // death respawns the ball.  Only Gameplay_Events moves it: on a
        // "Checkpoint reached" from the armed PC_TwoFlames flame, which fires
        // when THIS world's Ball_Pos_Frame (the own ball) comes within 6.5 of
        // the flame.  A sector union pass never touches it.
        VxVector level_resetpoint() const {
            VxMatrix reset;
            CKDataArray* level = engine_->data_array("CurrentLevel");
            if (!level || !level->GetElementValue(0, 3, &reset)) return VxVector(0.0f, 0.0f, 0.0f);
            return VxVector(reset[3][0], reset[3][1], reset[3][2]);
        }

        // Arms own_physicalize_callback for the live tick `serial`, which
        // steps session tick `tick`: every tick, because a spawn, a respawn
        // and a trafo all create the own ball's body inside a frame's scripts.
        void arm_own_physicalize_capture(uint64_t serial, uint32_t tick) {
            if (!navigation_known_) return;
            CKIpionManager* physics = engine_->physics();
            if (!physics || !physics->m_PreSimulateCallbacks) return;
            if (auto* behavior = CKBehavior::Cast(engine_->context()->GetObject(navigation_.ball_navigation)))
                physics->m_PreSimulateCallbacks->Process(new own_physicalize_callback(physics, behavior, this, serial, tick));
        }

        // Step OWNB: own_physicalize_hook on every Physicalize block of the
        // level (once, when the level's navigation is known: the scripts are
        // loaded by then).  A block made later (none in the retail levels)
        // would keep the plain function and its own birth the old test.
        void install_physicalize_hook() {
            CKContext* context = engine_->context();
            const int count = context->GetObjectsCountByClassID(CKCID_BEHAVIOR);
            CK_ID* ids = context->GetObjectsListByClassID(CKCID_BEHAVIOR);
            int hooked = 0;
            for (int i = 0; i < count; ++i) {
                auto* behavior = CKBehavior::Cast(context->GetObject(ids[i]));
                // A block has a prototype GUID only when it uses a function.
                if (!behavior || !behavior->IsUsingFunction() || behavior->GetPrototypeGuid() != kPhysicalizeGuid) continue;
                const CKBEHAVIORFCT function = behavior->GetFunction();
                if (function == &own_physicalize_hook) { ++hooked; continue; }
                if (!g_physicalize_original) g_physicalize_original = function;
                if (function != g_physicalize_original) continue;   // not the prototype's: left alone
                behavior->SetFunction(&own_physicalize_hook);
                ++hooked;
            }
            g_physicalize_client = this;
            physicalize_hooked_ = hooked;
            logf("Physicalize hook: %d block(s)", hooked);
        }

        // Step OWNB: before a Physicalize block of a live tick makes the own
        // ball's body - what the retail host does in OnPhysicalize, which
        // BMLPlus broadcasts before the block creates the body
        // (core_host_on_physicalize): the spawn flag (the entity at the
        // level's resetpoint CurrentLevel[0,3]) and the birth cell
        // (session/spawn_impulse.hpp), the entity moved off the resetpoint in
        // float, the retail sum, so the block makes the body exactly at the
        // pose the Physicalize event carries and every other side makes its
        // copy at.  Nothing in a replayed step (no live tick), for a block
        // that keeps an existing body, or for any other entity.
        void before_physicalize(CKBehavior* behavior) {
            if (!behavior || !behavior->IsInputActive(0) || live_tick_serial_ == 0) return;
            auto* target = CK3dEntity::Cast(behavior->GetTarget());
            CK3dEntity* ball = current_ball();
            if (!target || target != ball || !target->GetName()) return;
            CKIpionManager* physics = engine_->physics();
            if (!physics || physics->GetPhysicsObject(target)) return;
            const std::string name = target->GetName();
            if (name == core_.own_body_entity()) return;
            own_pre_.valid = true;
            own_pre_.serial = live_tick_serial_;
            own_pre_.entity = name;
            own_pre_.spawn = false;
            const VxMatrix& world = target->GetWorldMatrix();
            VxMatrix reset;
            CKDataArray* level = engine_->data_array("CurrentLevel");
            if (!level || !level->GetElementValue(0, 3, &reset)) return;
            const float dx = world[3][0] - reset[3][0];
            const float dy = world[3][1] - reset[3][1];
            const float dz = world[3][2] - reset[3][2];
            own_pre_.spawn = (dx * dx + dy * dy + dz * dz) < 1e-6f;
            if (args_.non_spawn_first_birth) {
                args_.non_spawn_first_birth = false;
                own_pre_.spawn = false;
                logf("--non-spawn-first-birth: %s at live frame %u", name.c_str(), live_tick_serial_);
            }
            // Step SPGH2: the own birth as seen before the block makes the
            // body, where the retail host's own_physicalized sees it; the
            // core decides whether it begins a spawn ghost life.
            {
                bmmo::session::own_birth_pose seen;
                seen.captured = true;
                seen.spawn = own_pre_.spawn;
                for (int k = 0; k < 3; ++k) seen.position[k] = world[3][k];
                core_.own_birth_seen(seen, live_tick_number_);
            }
            const uint8_t join_order = static_cast<uint8_t>(core_.own_join_order() < 0 ? 63 : core_.own_join_order());
            if (!own_pre_.spawn || core_.spawn_spacing() <= 0.0f || join_order % bmmo::session::kSpawnOffsets == 0) return;
            const float right[3] = {reset[0][0], reset[0][1], reset[0][2]};
            const float dir[3] = {reset[2][0], reset[2][1], reset[2][2]};
            float offset[3];
            bmmo::session::spawn_offset(join_order, core_.spawn_spacing(), right, dir, offset);
            VxMatrix moved = world;
            for (int k = 0; k < 3; ++k) moved[3][k] += offset[k];
            target->SetWorldMatrix(moved);
            logf("spawn offset (%.3f,%.3f,%.3f) for join order %u at tick %u", static_cast<double>(offset[0]),
                 static_cast<double>(offset[1]), static_cast<double>(offset[2]), join_order, live_tick_number_);
        }

        // The own ball's Physicalize as the retail script made it (design
        // 9.10), from own_physicalize_callback's PreSimulate pass of the live
        // tick: after this tick's scripts, so a Physicalize block that ran
        // this tick has already created the body, and before the PSIs, so
        // neither the body nor the entity has moved since (balls born on one
        // point have pushed each other apart by the end of the tick, and a
        // kicked one has rolled).  What a retail client sends from its
        // OnPhysicalize hook (physics_session_client.cpp): the entity's world
        // matrix, flagged a spawn when it is the level's resetpoint
        // CurrentLevel[0,3] as it is NOW - a respawn is at the resetpoint of
        // the last checkpoint crossed, not at the level's first.  The own kick
        // follows the flag, so this ball and every other side's copy of it get
        // the same impulse or none.  `tick` is the tick report_physicalize
        // sends the capture with, once the event log confirms the birth.
        void capture_own_physicalize(uint32_t tick) {
            CK3dEntity* ball = current_ball();
            if (!ball || !ball->GetName()) return;
            const std::string name = ball->GetName();
            if (name == core_.own_body_entity()) return;   // the body was there before this tick
            bmmo_physics_body_state state{};
            std::string error;
            if (!bmmo::physics::get_body_state(engine_->physics(), name.c_str(), state, error)) return;   // no body yet
            bmmo::physics::hull_probe(engine_->physics(), name.c_str(), "own_capture");
            // Step OWG: the body in the player's group before this tick's PSIs,
            // as the server's clone is from its Physicalize: the block made it
            // in the script's group, and upkeep (post_step step 17) comes after
            // the PSIs - the birth tick would see no player ball here (one
            // ghost frame at a trafo; at a spawn the pairs its insertion made
            // with player balls kept).  The pairs are re-asked when the group
            // changed.  The retail host does the same from its OnPhysicalize
            // (queue_own_group: this frame's PreSimulate pass).
            {
                bmmo::physics::own_group_result adopted;
                if (bmmo::physics::adopt_own_group(engine_->physics(), name.c_str(), core_.own_group().c_str(), adopted, error)) {
                    own_group_set_ = true;
                    if (own_group_logs_ < 64) {
                        ++own_group_logs_;
                        logf("own group at tick %u: %s", tick, bmmo::physics::describe_own_group(adopted).c_str());
                    }
                } else {
                    logf("own ball group at tick %u: %s", tick, error.c_str());
                }
                bmmo::physics::hull_probe(engine_->physics(), name.c_str(), "own_group");
            }
            own_capture_.valid = true;
            own_capture_.tick = tick;
            own_capture_.entity = name;
            own_capture_.pose = ball->GetWorldMatrix();
            own_capture_.spawn = false;
            // Step OWNB: the spawn flag as own_physicalize_hook saw the entity
            // before the block made the body (at the resetpoint, before the
            // birth cell moved it), as the retail host flags it.  The pose is
            // the entity's now: the block made the body there and nothing has
            // moved either since.
            if (own_pre_.valid && own_pre_.serial == live_tick_serial_ && own_pre_.entity == name) {
                own_capture_.spawn = own_pre_.spawn;
            } else {
                // No block of this tick went through the hook (it is not
                // installed): the old test, and no birth cell.
                VxMatrix reset;
                CKDataArray* level = engine_->data_array("CurrentLevel");
                if (level && level->GetElementValue(0, 3, &reset)) {
                    const float dx = own_capture_.pose[3][0] - reset[3][0];
                    const float dy = own_capture_.pose[3][1] - reset[3][1];
                    const float dz = own_capture_.pose[3][2] - reset[3][2];
                    own_capture_.spawn = (dx * dx + dy * dy + dz * dz) < 1e-6f;
                }
                if (own_capture_.spawn && core_.spawn_spacing() > 0.0f)
                    logf("spawn offset: the Physicalize hook did not see the own birth at tick %u (%d blocks hooked): no birth cell",
                         tick, physicalize_hooked_);
                // Step SPGH2: without the hook the birth is seen only here,
                // after the block made the body (still before the PSIs).
                bmmo::session::own_birth_pose seen;
                seen.captured = true;
                seen.spawn = own_capture_.spawn;
                for (int k = 0; k < 3; ++k) seen.position[k] = own_capture_.pose[3][k];
                core_.own_birth_seen(seen, tick);
            }
            own_pre_.valid = false;
            if (!own_capture_.spawn) return;
            const uint8_t join_order = static_cast<uint8_t>(core_.own_join_order() < 0 ? 63 : core_.own_join_order());
            // (The birth cell moved the entity before the block made the
            // body: own_physicalize_hook.)
            if (core_.spawn_impulse() <= 0.0f) return;
            const uint32_t idx = bmmo::session::spawn_direction_index(core_.seed(), join_order, tick);
            if (!bmmo::physics::push_impulse(engine_->physics(), name.c_str(), bmmo::session::kSpawnDirectionTable[idx],
                        core_.spawn_impulse(), 0, error))
                logf("spawn impulse: %s", error.c_str());
            else
                logf("spawn impulse index=%u at tick %u", idx, tick);
            bmmo::physics::hull_probe(engine_->physics(), name.c_str(), "own_impulse");
        }

        bool navigation_active() const {
            CKContext* context = engine_->context();
            for (const auto& leaf: navigation_.leaves)
                if (auto* key_event = CKBehavior::Cast(context->GetObject(leaf.key_block)))
                    if (key_event->IsActive()) return true;
            return false;
        }

        void pace_and_frame() {
            // Design 9.25 phase alignment: the world stands at the anchor until
            // SessionAssign arrives.  Its first step and the server world's
            // first step are then the same tick number, so the two worlds are
            // the same number of steps from their anchors at every tick of the
            // session and a script-driven mechanism runs in phase on both.
            // (The frames this used to run were renumbered away by the
            // assignment anyway - they cost inputs the server never asked for
            // and bought nothing but the offset.)  A bounded wait: if the
            // assignment never comes the client runs on rather than sitting
            // here for ever, and says so.
            if (core_.poll_hold().held) {
                wall_sleep(bmmo::session::clock_site::wait_hold, std::chrono::milliseconds(1));
                return;   // poll the network, step nothing
            }
            // Step A3 (resync design 2.6.6): a pending exact resync whose
            // anchor would leave the history with the next step holds the
            // world the same way, until its state is applied (or 2 s).
            if (core_.poll_resync_hold().held) {
                wall_sleep(bmmo::session::clock_site::wait_hold, std::chrono::milliseconds(1));
                return;
            }
            // Frames run from the assignment, and the server's world starts at
            // the same tick: a client that stepped between its anchor and the
            // assignment would be that many steps ahead of the world for good.
            // Inputs before the assignment queue up and the core sends them
            // when the tick base lands.
            const uint64_t next_frame = static_cast<uint64_t>(core_.frames_since_anchor() + 1);
            if (args_.pause_at >= 0 && !paused_once_ && static_cast<int64_t>(current_tick()) >= args_.pause_at) {
                paused_once_ = true;
                logf("test pause: %d ms at tick %u", args_.pause_ms, current_tick());
                if (args_.stall_named) {
                    logf("stall: %d ms at tick %u (--stall-ms)", args_.pause_ms, current_tick());
                    core_.journal().writer().stat(current_tick(), bmmo::session::stat_kind::stall,
                                                  {args_.pause_ms, current_tick()});   // step JNL
                }
                wall_sleep(bmmo::session::clock_site::wait_test_pause, std::chrono::milliseconds(args_.pause_ms));
            }
            // A SessionLead's slew (late-player design 2.4) moves the origin
            // before the schedule is read: one tick earlier per tick period
            // for a raise (two frames per slot), one later per ten for a
            // lower.
            core_.note_pacer_behind(std::chrono::duration<double>(wall_now(bmmo::sim::wall_site::pace_expected) - origin_).count()
                                    * bmmo::session::TICK_RATE - static_cast<double>(next_frame));
            if (core_.slewing()) advance_lead_slew(next_frame);
            const double expected = std::chrono::duration<double>(wall_now(bmmo::sim::wall_site::pace_expected) - origin_).count() * bmmo::session::TICK_RATE;
            // 33 frames behind is a stall, plus whatever a slew still has to
            // gain: the slew never runs the pacer more than a frame behind
            // (lead_slew::kRaiseMaxBehind), so a real stall still rebases.
            if (static_cast<double>(next_frame) + core_.rebase_threshold() < expected) {
                // far behind (a long pause): restart the schedule instead of fast-forwarding
                origin_ = wall_now(bmmo::sim::wall_site::pace_rebase) - std::chrono::duration_cast<clock_type::duration>(
                    std::chrono::duration<double>(static_cast<double>(next_frame) / bmmo::session::TICK_RATE));
                ++rebases_;
                // A slew in flight is not ended here: the ticks it moved are
                // stepped already, and it goes on moving the new schedule.
                // If the request below goes out, request_resync ends it and
                // acknowledges the whole delta first (the re-anchor at L_eff
                // applies all of it); if the limiter holds the request back,
                // the slew is all that still moves this client's lead.
                core_.schedule_rebased("tick schedule rebased");
            } else if (static_cast<double>(next_frame) > expected) {
                const auto due = origin_ + std::chrono::duration_cast<clock_type::duration>(
                    std::chrono::duration<double>(static_cast<double>(next_frame) / bmmo::session::TICK_RATE));
                const auto now = wall_now(bmmo::sim::wall_site::pace_due);
                if (due > now) {
                    wall_sleep(bmmo::session::clock_site::wait_pace, std::min(due - now, clock_type::duration(std::chrono::milliseconds(2))));
                    return;   // poll the network again before the frame is due
                }
            }
            ++flow_steps_;
            const auto frame_started = measured_now(bmmo::sim::wall_site::frame_time);
            frame();
            core_.end_frame();   // step SDF: the frame's end, every rewind of it run
            const auto frame_ended = measured_now(bmmo::sim::wall_site::frame_time);
            note_frame_time(frame_ended - frame_started);
            // Step A6: the telemetry window's times (start to start, and the frame).
            using ms = std::chrono::duration<double, std::milli>;
            core_.note_frame_time(have_last_frame_ ? ms(frame_started - last_frame_started_).count() : -1.0,
                                  ms(frame_ended - frame_started).count());
            last_frame_started_ = frame_started;
            have_last_frame_ = true;
            paced_frames_ = static_cast<int64_t>(next_frame);   // step DX9: the frame the origin's schedule ran
            phase_kept_unrun_ = false;
        }

        // Step DX9 (H3's harness item, late-player-design 2.8 "As built (step
        // H3)"): a resync's SessionAssign renumbers the frames from 1 again.
        // The pacer's origin used to restart there (origin_ = the moment the
        // assignment was handled), so a frame that overran before it - the
        // one that handled the assignment, 13-22 ms in H3's runs - was never
        // made up: 0.85-1.5 ticks of every later frame, and, the server paced
        // by the latest member, + 1-2 relay lag for every other member.  The
        // retail mod sets no such hook (its fixed tick counts on its own), so
        // the headless pacer now keeps the phase the same way: frame k of
        // the new numbering is due where frame paced_frames_ + k of the old
        // one was.  The log says what a restart would have cost.
        void pacer_resync_renumbered(clock_type::time_point now) {
            if (paced_frames_ <= 0 && phase_kept_unrun_) {
                // A newer assignment before any frame ran on an origin a
                // resync's renumbering kept (a resync superseded while its A3
                // hold held the world, "resync hold ended by a newer
                // assignment", which calls no resync_hold_ended): keep that
                // phase too.  The slots that came due meanwhile were held, so
                // they are not owed (A3's rule): the origin moves by whole
                // periods only, and frame 1 falls on the first slot of the
                // kept grid after now - as retail's fixed tick would run it.
                const double due = std::chrono::duration<double>(now - origin_).count() * bmmo::session::TICK_RATE;
                const int64_t unrun = due > 0.0 ? static_cast<int64_t>(std::floor(due)) : 0;
                origin_ += std::chrono::duration_cast<clock_type::duration>(
                    std::chrono::duration<double>(static_cast<double>(unrun) / bmmo::session::TICK_RATE));
                ++pacer_phases_kept_;
                logf("pacer: a newer resync assignment before any frame on the kept origin keeps that phase "
                     "(%lld held slots not owed)", static_cast<long long>(unrun));
                return;
            }
            if (paced_frames_ <= 0) {
                origin_ = now;   // nothing ran on the old origin: nothing to keep
                logf("pacer: resync renumbering with no frame on the old origin: the origin restarts here");
                return;
            }
            const auto kept = origin_ + std::chrono::duration_cast<clock_type::duration>(
                std::chrono::duration<double>(static_cast<double>(paced_frames_) / bmmo::session::TICK_RATE));
            const double slip = std::chrono::duration<double>(now - kept).count() * bmmo::session::TICK_RATE;
            origin_ = kept;
            phase_kept_unrun_ = true;
            ++pacer_phases_kept_;
            logf("pacer: the resync's renumbering keeps the frame phase (%lld frames on the old origin; restarting "
                 "the origin here would have moved every later frame %+.2f ticks)",
                 static_cast<long long>(paced_frames_), slip);
        }

        // Open question 1 (late-player plan step 12): the CPU time of every
        // frame() in 0.1 ms buckets up to 1 s, for the frame_time line at
        // each report (count, p50, p99, p99.9, max in ms).  Diagnostic
        // only: it decides nothing.
        static constexpr size_t kFrameTimeBuckets = 10001;
        std::vector<uint32_t> frame_time_hist_ = std::vector<uint32_t>(kFrameTimeBuckets, 0);
        uint64_t frame_time_count_ = 0;
        double frame_time_max_ms_ = 0.0;
        std::chrono::steady_clock::time_point last_frame_started_{};   // step A6
        bool have_last_frame_ = false;
        void note_frame_time(std::chrono::steady_clock::duration took) {
            const double ms = std::chrono::duration<double, std::milli>(took).count();
            const size_t bucket = std::min(kFrameTimeBuckets - 1, static_cast<size_t>(ms * 10.0));
            ++frame_time_hist_[bucket];
            ++frame_time_count_;
            frame_time_max_ms_ = std::max(frame_time_max_ms_, ms);
        }
        double frame_time_quantile(double q) const {
            if (!frame_time_count_) return 0.0;
            uint64_t seen = 0;
            for (size_t b = 0; b < kFrameTimeBuckets; ++b) {
                seen += frame_time_hist_[b];
                if (static_cast<double>(seen) >= q * static_cast<double>(frame_time_count_)) return (b + 1) / 10.0;
            }
            return kFrameTimeBuckets / 10.0;
        }

        // One step of the slew: how far the pacer is behind goes to the
        // core's slew_step with the time (the tick periods since its previous
        // step, lead_slew::advance; the whole delta moved acknowledged there),
        // and the origin moves by what it returns (+1: a tick earlier, the
        // clock runs ahead).
        void advance_lead_slew(uint64_t next_frame) {
            const auto now = wall_now(bmmo::sim::wall_site::slew_step);
            const double behind = std::chrono::duration<double>(now - origin_).count() * bmmo::session::TICK_RATE
                                - static_cast<double>(next_frame);
            const int moved = core_.slew_step(now, bmmo::session::TICK_RATE, behind);
            if (moved != 0)
                origin_ -= std::chrono::duration_cast<clock_type::duration>(
                    std::chrono::duration<double>(static_cast<double>(moved) / bmmo::session::TICK_RATE));
        }

        // --keep-lane: the record's keys of this frame with LEFT or RIGHT added
        // while the own ball is off the lane (arguments::keep_lane).  The
        // sideways axis is the world's z, the lane's normal on the arena; the
        // key that pushes the right way is the navigation leaf whose force,
        // taken through the camera reference the replica uses, points that
        // way - so a camera the record turned still steers towards the lane.
        const unsigned char* keep_lane(const unsigned char* keys) {
            std::memcpy(lane_keys_, keys, sizeof(lane_keys_));
            const int key = keep_lane_dwell(keep_lane_key(keys));
            if (key >= 0) lane_keys_[key] = 1;
            if (args_.keep_lane_tap_n > 0 && !keep_lane_tap(key)) lane_keys_[key] = keys[key];   // --keep-lane-tap (step RC1d)
            return lane_keys_;
        }

        // The steer's key of this frame: the leaf to press, -1 inside the
        // deadband, kLaneSteerOff when the steer does not act at all.
        int keep_lane_key(const unsigned char* keys) {
            const bool driving = keys[kKeyUp] || keys[kKeyDown];
            const float (*cam)[3] = core_.previous_cam();   // nullptr until a camera was seen
            if (!driving || !core_.own_physicalized() || core_.own_body_entity().empty() || !navigation_known_ || !cam)
                return kLaneSteerOff;
            bmmo_physics_body_state body{};
            std::string error;
            if (!bmmo::physics::get_body_state(engine_->physics(), core_.own_body_entity().c_str(), body, error)) return kLaneSteerOff;
            const double error_z = body.position[2] - args_.keep_lane_z;
            const double a = error_z + kLaneDamping * static_cast<double>(body.linear[2]);
            if (std::fabs(a) < kLaneDeadband) return -1;
            const double push = a < 0.0 ? 1.0 : -1.0;   // the z direction the ball needs
            int best_key = -1;
            double best = 0.0;
            for (const auto& leaf: navigation_.leaves) {
                if (leaf.key == kKeyUp || leaf.key == kKeyDown || leaf.key < 0 || leaf.key >= 256) continue;
                const double z = leaf.direction.x * cam[0][2] + leaf.direction.y * cam[1][2]
                               + leaf.direction.z * cam[2][2];
                if (z * push > best) { best = z * push; best_key = leaf.key; }
            }
            if (best_key >= 0 && args_.trace && lane_steers_++ < 4)
                logf("keep-lane: ball z=%.2f (lane %.2f) rate %.2f -> key %d", body.position[2], args_.keep_lane_z,
                     static_cast<double>(body.linear[2]), best_key);
            return best_key;
        }

        // ---- --keep-lane-dwell (step RC1c, arguments::keep_lane_dwell) ----
        // A minimum dwell on both edges of the steer: the steer's state (no
        // key, or one key) changes only after it has lasted N frames, so a
        // pressed key stays down N frames or more and a release stays up N
        // frames or more (a direct LEFT -> RIGHT switch is a change of state
        // like any other).  Where the steer does not act (no drive keys, no
        // own body, no camera) the key is released and the next press is
        // free.  N = 0: the wanted key itself, today's steer.  N counts
        // frame() calls (one per tick in every run so far: the server's
        // journals show holds of exactly N); without --keep-lane the steer
        // is never called and the dwell is inert.
        int keep_lane_dwell(int wanted) {
            const int n = args_.keep_lane_dwell;
            if (wanted == kLaneSteerOff) {
                lane_dwell_key_ = -1;
                lane_dwell_frames_ = n;
                return -1;
            }
            if (n <= 0) return wanted;
            if (wanted != lane_dwell_key_ && lane_dwell_frames_ >= n) {
                lane_dwell_key_ = wanted;
                lane_dwell_frames_ = 0;
            }
            if (lane_dwell_frames_ < n) ++lane_dwell_frames_;
            return lane_dwell_key_;
        }
        // ---- end --keep-lane-dwell ----

        // ---- --brake-tap (step RC1d, arguments::brake_tap_n / brake_tap_p) ----
        // A hard stop tapped while driving: the frames in which the drive
        // record holds UP are counted (frame() calls, 1-based), and the last N
        // of every P of them press DOWN instead of UP (UP released).  Applied
        // before the steer, which sees the tap as driving.  Absent (N = 0):
        // never called, the record's keys unchanged.
        const unsigned char* brake_tap(const unsigned char* keys) {
            if (!keys[kKeyUp]) return keys;
            ++brake_up_frames_;
            const int64_t p = args_.brake_tap_p, n = args_.brake_tap_n;
            if ((brake_up_frames_ - 1) % p < p - n) return keys;
            std::memcpy(brake_keys_, keys, sizeof(brake_keys_));
            brake_keys_[kKeyUp] = 0;
            brake_keys_[kKeyDown] = 1;
            return brake_keys_;
        }
        // ---- end --brake-tap ----

        // ---- --keep-lane-tap (step RC1d, arguments::keep_lane_tap_n / _m) ----
        // A rapid-trigger pattern on the steer's key: while the steer (after
        // the dwell, if any) wants the same key, it is pressed N frames, then
        // released M frames, repeating; a different wanted key, or none,
        // restarts the pattern, so the next press is immediate.  Counts
        // frame() calls, like the dwell.  Absent (N = 0): never called.
        // Returns whether the wanted key stays pressed this frame (true for
        // no key); keep_lane() then restores the record key value if not.
        bool keep_lane_tap(int wanted) {
            if (wanted < 0) {
                lane_tap_key_ = -1;
                lane_tap_phase_ = 0;
                return true;
            }
            if (wanted != lane_tap_key_) {
                lane_tap_key_ = wanted;
                lane_tap_phase_ = 0;
            }
            const bool press = lane_tap_phase_ < args_.keep_lane_tap_n;
            lane_tap_phase_ = (lane_tap_phase_ + 1) % (args_.keep_lane_tap_n + args_.keep_lane_tap_m);
            return press;
        }
        // ---- end --keep-lane-tap ----

        void frame() {
            std::string error;
            int64_t f = core_.frames_since_anchor() + 1;
            if (args_.record_by_tick && core_.assigned()) {
                if (!have_first_base_) {
                    have_first_base_ = true;
                    first_base_ = core_.next_tick() - static_cast<uint32_t>(std::max<int64_t>(core_.frames_since_anchor(), 0));
                }
                f = static_cast<int64_t>(core_.next_tick() - first_base_) + 1;
            }
            // Keys of this frame come from the recording (frame f of the record).
            const unsigned char* keyboard = nullptr;
            if (!record_.frames.empty() && f >= 0 && static_cast<size_t>(f) < record_.frames.size()) {
                keyboard = record_.frames[static_cast<size_t>(f)].keys.data();
                if (args_.brake_tap_n > 0) keyboard = brake_tap(keyboard);
                if (args_.keep_lane) keyboard = keep_lane(keyboard);
                engine_->set_keyboard_state(keyboard);
            } else {
                engine_->clear_keys();
            }
            // What the own replica polls in this frame's step: the core's
            // input of the frame reads it after the step (observe_input).
            frame_keyboard_ = keyboard;
            // --beam (design 9.25 harness): at its tick, once.  Asked for
            // before the frame that steps that tick: the core makes it after
            // the step (post_step step 29), stamped tick + 1.
            if (args_.beam && !beam_done_ && core_.next_tick() >= args_.beam_tick) {
                beam_done_ = true;
                core_.request_beam(args_.beam_position);
            } else if (args_.beam2 && !beam2_done_ && core_.next_tick() >= args_.beam2_tick) {
                beam2_done_ = true;
                core_.request_beam(args_.beam2_position);
            } else {
                // A later --beam (step S6): the first one due, one per frame.
                for (size_t k = 0; k < args_.more_beams.size() && k < more_beams_done_.size(); ++k) {
                    if (more_beams_done_[k] || core_.next_tick() < args_.more_beams[k].tick) continue;
                    more_beams_done_[k] = true;
                    core_.request_beam(args_.more_beams[k].position);
                    break;
                }
            }
            // --sector-at (step S6): each at its tick, once, once the session
            // is assigned (request_sector stamps it the lead ahead).
            if (core_.assigned())
                for (size_t k = 0; k < args_.sector_at.size() && k < sector_at_done_.size(); ++k) {
                    if (sector_at_done_[k] || core_.next_tick() < args_.sector_at[k].second) continue;
                    sector_at_done_[k] = true;
                    core_.request_sector(args_.sector_at[k].first, "--sector-at");
                }
            // The flow before the step (shared-core design 1.3 pre_step:
            // the sector stamp, the events and echoes, the rewinds, the held
            // body changes, the union's pass, the drive of this tick), the
            // step, and the flow after it (post_step).
            core_.pre_step();
            // Step TSK: a transformer the own ball met inside a re-step, put
            // before this frame's Trafo Manager (game/trafo_catchup.hpp).
            trafo_catchup_.arm(engine_->context(), bmmo::physics::physics_direct(engine_->physics()));
            proximity_catchup_.arm(engine_->context(), bmmo::physics::physics_direct(engine_->physics()));   // step PCU
            const bool ticked = engine_->tick(error);
            if (const std::string caught = trafo_catchup_.disarm(engine_->context(), core_.next_tick()); !caught.empty())
                core_.host_note(caught);
            for (const std::string& caught: proximity_catchup_.disarm(engine_->context(), core_.next_tick())) core_.host_note(caught);
            live_tick_serial_ = 0;
            // Step FIN: the vanilla finish is reported as retail reports it.  Looked up
            // each frame: the All_Gameplay found at boot is not the one the level's
            // Level_Finish reaches.
            if (ticked && !level_finished_) {
                auto* context = engine_->context();
                auto* gameplay = static_cast<CKBeObject*>(context->GetObjectByNameAndParentClass(
                        const_cast<CKSTRING>("All_Gameplay"), CKCID_BEOBJECT, nullptr));
                for (int index = 0; gameplay && index < gameplay->GetLastFrameMessageCount(); ++index) {
                    const char* name = context->GetMessageManager()->GetMessageTypeName(
                            gameplay->GetLastFrameMessage(index)->GetMsgType());
                    // Step PCU: the pickups, for the legs (the level's own messages; 32 lines a run).
                    if (name && (std::strcmp(name, "Life_Up") == 0 || std::strcmp(name, "Extrapoint") == 0)
                            && pickup_logs_++ < 32)
                        logf("level message %s in the frame of tick %u", name, core_.next_tick());
                    if (!name || std::strcmp(name, "Level_Finish") != 0) continue;
                    bmmo::level_finish_v2_msg finish{};
                    std::memset(&finish.content, 0, sizeof(finish.content));   // its padding too: it goes out raw
                    finish.content.map = session_map_;
                    if (auto* energy = engine_->data_array("Energy")) {
                        energy->GetElementValue(0, 0, &finish.content.points);
                        energy->GetElementValue(0, 1, &finish.content.lives);
                        energy->GetElementValue(0, 5, &finish.content.lifeBonus);
                    }
                    if (auto* levels = engine_->data_array("AllLevel"))
                        levels->GetElementValue(args_.level - 1, 6, &finish.content.levelBonus);
                    finish.content.timeElapsed = static_cast<float>(core_.frames_since_anchor())
                            * bmmo::session::TICK_DELTA_MS / 1000.0f;
                    send_bytes(std::string(reinterpret_cast<const char*>(&finish), sizeof(finish)),
                               bmmo::net::kSendReliableNoNagle);
                    level_finished_ = true;
                    break;
                }
            }
            if (!core_.post_step(ticked)) { logf("tick failed: %s", error.c_str()); ended_ = true; return; }
            // Step T3 (H8): the leave switches.
            if (core_.assigned()) {
                const uint32_t now = current_tick();
                if (args_.play_seconds > 0) play_frame_seen_ = true;
                // Log only requested milestones, after an actual live frame.
                // Assignments, postponed starts and replayed frames are not
                // evidence that the live client reached a requested tick.
                while (notified_ticks_ < args_.notify_ticks.size() && args_.notify_ticks[notified_ticks_] <= now) {
                    logf("harness: target %u reached at tick %u", args_.notify_ticks[notified_ticks_], now);
                    ++notified_ticks_;
                }
                // Step LF: the link events, where the harness's proxy arms
                // them (on the milestone line above).
                for (; link_actions_done_ < args_.link_actions.size() && args_.link_actions[link_actions_done_].tick <= now;
                     ++link_actions_done_) {
                    const auto& a = args_.link_actions[link_actions_done_];
                    for (const auto d: {bmmo::net::transport::direction::send, bmmo::net::transport::direction::recv}) {
                        if (!(d == bmmo::net::transport::direction::send ? a.up : a.down)) continue;
                        if (a.dark) remote_->link_blackout(d, a.ms);
                        else remote_->link_lag(d, a.ms, a.dur);
                    }
                    logf("link-event: %s at tick %u (asked %u)", a.what.c_str(), now, a.tick);
                }
                // Step F0 (WM0's review nit): a switch whose tick this client
                // never steps (behind a late joiner's base) fires at once.
                if (!switches_checked_) {
                    switches_checked_ = true;
                    const auto behind = [&](const char* name, uint64_t at) {
                        if (at != 0 && at < now)
                            logf("warning: %s %llu is behind this client's first tick %u (a late joiner's base): it "
                                 "fires at once", name, static_cast<unsigned long long>(at), now);
                    };
                    behind("--leave-at", args_.leave_at);
                    behind("--rejoin-at", args_.rejoin_at);
                    behind("--leave-room-at", args_.leave_room_at);
                    behind("--exit-level-at", args_.exit_level_at);
                    if (args_.resync_at >= 0) behind("--resync-at", static_cast<uint64_t>(args_.resync_at));
                }
                if (args_.leave_after_unphys >= 0 && !leave_unphys_tick_ && args_.beam && now >= args_.beam_tick
                        && was_physicalized_ && !core_.own_physicalized())
                    leave_unphys_tick_ = now + static_cast<uint32_t>(args_.leave_after_unphys);
                was_physicalized_ = core_.own_physicalized();
                if (args_.leave_after_trafo >= 0 && !leave_trafo_tick_ && core_.trafo_sent() > 0)
                    leave_trafo_tick_ = now + static_cast<uint32_t>(args_.leave_after_trafo);
                const char* why = nullptr;
                if (args_.leave_at && now >= args_.leave_at) why = "--leave-at";
                else if (leave_unphys_tick_ && now >= leave_unphys_tick_) why = "--leave-after-unphys";
                else if (leave_trafo_tick_ && now >= leave_trafo_tick_) why = "--leave-after-trafo";
                if (why) {
                    logf("%s: leaving the session at tick %u (own ball %s)", why, now,
                         core_.own_physicalized() ? "physicalized" : "without a body");
                    ended_ = true;
                    return;
                }
                // --rejoin-at (step M0): the room left and joined again in
                // this tick, on this connection; the session ends here
                // locally and the server's late SessionStart begins the next
                // life (begin_session reboots the engine under the level).
                if (args_.rejoin_at && !rejoin_done_ && now >= args_.rejoin_at && room_id_ != 0) {
                    rejoin_done_ = true;
                    logf("--rejoin-at: leaving room %u at tick %u (own ball %s) and joining it again", room_id_, now,
                         core_.own_physicalized() ? "physicalized" : "without a body");
                    const uint32_t delay_ms = args_.rejoin_delay_ms;
                    if (!args_.later_rejoins.empty()) {   // step T2: the next life's
                        args_.rejoin_at = args_.later_rejoins.front().first;
                        args_.rejoin_delay_ms = args_.later_rejoins.front().second;
                        args_.later_rejoins.erase(args_.later_rejoins.begin());
                        rejoin_done_ = false;
                    }
                    core_.end("--rejoin-at: left the room to rejoin it");
                    rejoin_waiting_ = true;
                    room_request(bmmo::room::action::Leave, room_id_);
                    // join_sent_ also keeps the room state handler from
                    // joining a room on its own while the delay runs.
                    join_sent_ = true;
                    ready_sent_ = false;
                    if (delay_ms == 0) {
                        room_request(bmmo::room::action::Join, room_id_);
                    } else {
                        rejoin_join_due_ = wall_now(bmmo::sim::wall_site::run_report) + std::chrono::milliseconds(delay_ms);
                        rejoin_join_delay_ms_ = delay_ms;
                        rejoin_join_pending_ = true;
                        logf("--rejoin-at: the Join goes %u ms after the Leave", delay_ms);
                    }
                    return;
                }
                // --leave-room-at (step M0): the room left at this tick; the
                // run loop exits once the server has taken this client out.
                if (args_.leave_room_at && !room_left_ && now >= args_.leave_room_at && room_id_ != 0) {
                    room_left_ = true;
                    room_left_at_ = wall_now(bmmo::sim::wall_site::run_report);
                    logf("--leave-room-at: leaving room %u at tick %u (own ball %s)", room_id_, now,
                         core_.own_physicalized() ? "physicalized" : "without a body");
                    core_.end("--leave-room-at: left the room");
                    room_request(bmmo::room::action::Leave, room_id_);
                    return;
                }
                // --exit-level-at (step INT): retail's level exit - the
                // intent, the core ended, the room Leave, then the level's
                // own Exit Level on the vanilla level.
                if (args_.exit_level_at && !room_left_ && now >= args_.exit_level_at && room_id_ != 0) {
                    room_left_ = true;
                    room_left_at_ = wall_now(bmmo::sim::wall_site::run_report);
                    logf("--exit-level-at: leaving the level at tick %u (own ball %s)", now,
                         core_.own_physicalized() ? "physicalized" : "without a body");
                    core_.request_level_exit(bmmo::session::intent_source::test_flag);
                    core_.end("--exit-level-at: left the level");
                    room_request(bmmo::room::action::Leave, room_id_);
                    logf("--exit-level-at: \"Exit Level\" sent to %d of 2 objects (Level, All_Balls) after the core ended",
                         bmmo::game::send_exit_level(engine_->context()));
                    return;
                }
            }
            // --reset-level-at / --activate-script (close-out step H1): once,
            // after this live tick's step.
            if (core_.assigned() && (args_.reset_level_at >= 0 || args_.activate_script_at >= 0))
                h1_test_actions(current_tick());
            // --resync-at (step A3): a resync asked for while this client
            // keeps stepping, once.
            if (!resync_at_done_ && core_.assigned()) {
                uint32_t due = 0;
                bool armed = false;
                if (args_.resync_at >= 0) {
                    due = static_cast<uint32_t>(args_.resync_at);
                    armed = true;
                } else if (args_.resync_at_sector > 0 && core_.own_sector_stamp(args_.resync_at_sector, due)) {
                    due += args_.resync_at_offset;
                    armed = true;
                }
                if (armed && static_cast<int32_t>(current_tick() - due) >= 0) {
                    resync_at_done_ = true;
                    logf("test resync: requested at tick %u (--resync-at, due %u)", current_tick(), due);
                    core_.request_resync(bmmo::session_resync_msg::reason::other, "test (--resync-at)");
                }
            }
        }

        // post_step step 17's upkeep (platform own_body_upkeep): the body
        // guard on the own ball, its collision group, and the own navigation
        // replica attached (with --rollback only).
        void own_body_upkeep(const bmmo::session::own_ball_view& own) {
            std::string error;
            CKIpionManager* physics = engine_->physics();
            const std::string& ball_name = own.entity;
            if (!ball_name.empty() && (!body_guard_ || body_guard_entity_ != ball_name)) {
                if (bmmo::physics::set_body_guard(physics, true, ball_name.c_str(), error)) {
                    body_guard_ = true;
                    body_guard_entity_ = ball_name;
                } else
                    logf("body guard: %s", error.c_str());
            }
            if (own.physicalized) {
                if (!own_group_set_) {
                    if (bmmo::physics::set_body_group(physics, ball_name.c_str(), core_.own_group().c_str(), error)) own_group_set_ = true;
                    else logf("own ball group: %s", error.c_str());
                }
                if (args_.rollback && navigation_known_ && (!own_replica_.active || own_replica_.entity != ball_name))
                    attach_own_navigation(ball_name, own.ball_type);
            } else {
                own_group_set_ = false;
            }
        }

        // post_step step 19's event log (platform drain_body_events): the
        // birth recipes kept here, every other entry handed to the core in
        // order; an own ball's body made or gone sets its group again.
        void drain_body_events(uint32_t tick, const std::function<bool(const bmmo::session::body_event&)>& each) {
            const std::string events = bmmo::physics::drain_event_log(engine_->physics());
            // The birth log's one feed (FULL step AUD3, session_host_world.hpp
            // birth_feed; the retail host's too): what this frame's
            // Physicalize made each body with (engine change #19), kept by
            // tick, so a rewind anchored before this tick can make the body
            // again at it (recreate_body).
            bmmo::session::birth_feed births(local_births_, tick, false);
            bmmo::session::parse_event_log(events, [&](const std::string& kind, const std::string& name) {
                if (kind == "recipe") {
                    if (births.line(name) == bmmo::session::birth_feed::result::unparsed && recipe_parse_logs_++ < 4)
                        logf("birth recipe at tick %u could not be parsed: %.120s", tick, name.c_str());
                    return;
                }
                bmmo::session::body_event event;
                if (kind == "created") event.what = bmmo::session::body_event::kind::created;
                else if (kind == "deleted") event.what = bmmo::session::body_event::kind::deleted;
                else if (kind == "script_wakeup") event.what = bmmo::session::body_event::kind::wakeup;
                else return;
                event.name = name;
                if (each(event)) {
                    own_group_set_ = false;
                    if (event.what == bmmo::session::body_event::kind::created && args_.trace) trace_frames_ = 12;
                }
            });
        }

        // post_step step 21's observation (platform observe_input): the
        // record's keys as the navigation polls them, the camera
        // reference's rows, and whether the leaves' Key Events were active.
        bmmo::session::input_observation observe_input() {
            bmmo::session::input_observation seen;
            CKContext* context = engine_->context();
            if (navigation_known_ && frame_keyboard_)
                seen.keys = navigation_.keys_from_state(frame_keyboard_) | navigation_.camera_bits_from_state(frame_keyboard_);
            if (auto* orient = CK3dEntity::Cast(context->GetObjectByNameAndClass(const_cast<CKSTRING>("Cam_OrientRef"), CKCID_3DENTITY, nullptr))) {
                const VxMatrix& m = orient->GetWorldMatrix();
                for (int r = 0; r < 3; ++r)
                    for (int k = 0; k < 3; ++k) seen.cam[r][k] = m[r][k];
                seen.cam_valid = true;
            }
            seen.nav_active = navigation_known_ && navigation_active();
            return seen;
        }

        // post_step step 30a (hooks.after_amend): the frame's traces.
        void frame_traces(uint32_t tick) {
            CKIpionManager* physics = engine_->physics();
            if (!args_.trace_body.empty() && tick >= args_.trace_from && tick <= args_.trace_until)
                logf("body %s after live tick %u: %s", args_.trace_body.c_str(), tick,
                     describe_traced_body(physics).c_str());
            if (args_.trace_clock_until && tick >= args_.trace_clock_from && tick <= args_.trace_clock_until)
                logf("clock after live tick %u: %s", tick, describe_clock().c_str());
            // --trace: what pushes the own ball - the navigation replica's
            // leaves, every controller on its core, the mechanism force blocks
            // whose target it is - logged whenever that changes.
            if (args_.trace && core_.own_physicalized() && own_replica_.active) {
                std::string text;
                bmmo_physics_nav_state nav{};
                std::string nav_error;
                if (bmmo::physics::navigation_get_state(physics, own_replica_.entity.c_str(), nav, nav_error)) {
                    char buf[200];
                    std::snprintf(buf, sizeof(buf), "nav active=%d keys=%02x ctl=%02x pending=%02x", nav.active, nav.key_mask,
                                  nav.controller_mask, nav.create_pending_mask);
                    text += buf;
                    for (int i = 0; i < 8; ++i)
                        if (nav.controller_mask & (1u << i)) {
                            std::snprintf(buf, sizeof(buf), " f%d=(%.3f,%.3f,%.3f)", i, nav.force[i][0], nav.force[i][1], nav.force[i][2]);
                            text += buf;
                        }
                }
                text += " | core: " + bmmo::physics::describe_controllers(physics, own_replica_.entity.c_str());
                if (!scripts_.empty()) {
                    CK3dEntity* ball = current_ball();
                    const std::string blocks = bmmo::game::script_replay::describe_force_blocks(engine_->context(), scripts_, script_hooks_,
                                                                                               ball ? ball->GetID() : 0);
                    if (!blocks.empty()) text += " | blocks on the ball: " + blocks;
                }
                if (text != last_ball_forces_) {
                    logf("ball forces at tick %u: %s", tick, text.c_str());
                    last_ball_forces_ = text;
                }
                // The contacts, whenever a partner, the keeper counter or the
                // pull counter changes (the floats change every tick).
                const std::string contacts = bmmo::physics::describe_contacts(physics, own_replica_.entity.c_str());
                std::string shape;
                for (size_t i = 0; i < contacts.size(); ++i) {
                    if (contacts.compare(i, 5, " gap=") == 0 || contacts.compare(i, 3, " s=") == 0
                            || contacts.compare(i, 7, " press=") == 0 || contacts.compare(i, 4, " mu=") == 0
                            || contacts.compare(i, 5, " len=") == 0) {
                        const size_t end = contacts.find_first_of(" }", i + 1);
                        i = (end == std::string::npos ? contacts.size() : end) - 1;
                        continue;
                    }
                    shape += contacts[i];
                }
                if (shape != last_ball_contacts_) {
                    logf("ball contacts at tick %u: %s", tick, contacts.c_str());
                    last_ball_contacts_ = shape;
                }
            }
            if (args_.trace && trace_frames_ > 0) {
                --trace_frames_;
                const std::string exact = bmmo::physics::describe_cores_exact(physics);
                size_t p = 0;
                while (p < exact.size()) {
                    size_t nl = exact.find('\n', p);
                    if (nl == std::string::npos) nl = exact.size();
                    logf("exact t=%u %s", tick, exact.substr(p, nl - p).c_str());
                    p = nl + 1;
                }
            }
        }

        // The own ball's Physicalize as capture_own_physicalize saw it before
        // the step of `tick` (platform own_birth_capture; the core's
        // report_physicalize sends it): the pose the retail script
        // physicalized at and the spawn flag (design 9.10), the capture
        // consumed.  Without a capture of this birth the entity after the
        // tick, never flagged.
        bmmo::session::own_birth_pose own_birth_capture(const std::string& name, uint32_t tick) {
            bmmo::session::own_birth_pose out;
            out.captured = own_capture_.valid && own_capture_.tick == tick && own_capture_.entity == name;
            CK3dEntity* ball = current_ball();
            if (!out.captured && (!ball || !ball->GetName() || name != ball->GetName()))
                ball = CK3dEntity::Cast(engine_->context()->GetObjectByNameAndParentClass(
                        const_cast<CKSTRING>(name.c_str()), CKCID_3DENTITY, nullptr));
            if (out.captured || ball) {
                const VxMatrix& used = out.captured ? own_capture_.pose : ball->GetWorldMatrix();
                for (int k = 0; k < 3; ++k) out.position[k] = used[3][k];
                for (int r = 0; r < 3; ++r)
                    for (int k = 0; k < 3; ++k) out.rotation[r * 3 + k] = used[r][k];
            }
            out.spawn = out.captured && own_capture_.spawn;
            own_capture_.valid = false;
            return out;
        }

        // --hold-event (FULL step R6H: session/event_hold.hpp): called on
        // every pass of the main loop, so a release is late by one poll at
        // most, not by a frame.  The clock is read only while something is
        // held.
        void release_held_events() {
            event_hold_.release_due(core_, [this]() { return wall_now(bmmo::sim::wall_site::hold_event_release); });
        }

        // apply_blend (the legacy blend's frame half, post_step step 27) moved
        // into the shared core at E9 (client_core_frame.cpp).

        // Step BMX: the player's one clone of the ball type
        // (game/mirror_clones.hpp), made at its first life of that type and
        // the same entity for every later one.  A client never releases a
        // leaver's clone (a rewind inside the window can give it its body
        // back); the clones go with the engine (boot_engine).
        CK3dEntity* remote_entity(uint32_t player, uint8_t ball_type, std::string& error) {
            if (ball_type >= ball_rows_.size()) { error = "unknown ball type"; return nullptr; }
            const auto got = mirror_clones_.get(engine_->context(), player, ball_type, ball_rows_[ball_type].name, error);
            if (got.made)
                logf("mirror clone: %s made for player %u type %u%s", got.entity->GetName() ? got.entity->GetName() : "?",
                     player, static_cast<unsigned>(ball_type), got.remade ? " (again: the earlier one was gone)" : "");
            return got.entity;
        }

        // --trace-body's line, with the body's row in hex floats after the
        // description (step SFD): the row the journal's checkpoints carry, so
        // a traced tick's final state can be compared bit for bit with the
        // server's row of that tick.
        std::string describe_traced_body(CKIpionManager* physics) {
            std::string text = bmmo::physics::describe_body(physics, args_.trace_body.c_str());
            bmmo::physics::body_state row{};
            std::string error;
            if (bmmo::physics::get_body_state(physics, args_.trace_body.c_str(), row, error)) {
                char hex[400];
                std::snprintf(hex, sizeof(hex), " | row pos=%a,%a,%a lin=%a,%a,%a sim=%d",
                              row.position[0], row.position[1], row.position[2], static_cast<double>(row.linear[0]),
                              static_cast<double>(row.linear[1]), static_cast<double>(row.linear[2]),
                              row.simulated ? 1 : 0);
                text += hex;
            }
            return text;
        }

        // The engine clock and the frame step on one line, in hex floats: the
        // IVP times, the event queue, the manager's smoothed delta, the time
        // factor and the physics step it yields (--trace-clock and the
        // savestate restore report).
        std::string describe_clock() {
            bmmo_physics_clock_state clock{};
            float factor = 0.0f, physics_delta = 0.0f;
            std::string error;
            bmmo::physics::get_clock_state(engine_->physics(), clock, error);
            bmmo::physics::get_clock(engine_->physics(), factor, physics_delta, error);
            char text[400];
            std::snprintf(text, sizeof(text), "t=%a tlast=%a tnext=%a base=%a last=%a nmc=%d q=%d qmin=%a factor=%a pdt=%a",
                          clock.current_time, clock.time_of_last_psi, clock.time_of_next_psi, clock.base_time, clock.last_time,
                          static_cast<int>(clock.next_movement_check), static_cast<int>(clock.queued_events),
                          static_cast<double>(clock.queue_min), static_cast<double>(factor), static_cast<double>(physics_delta));
            return text;
        }

        // --dump-savestate: the engine's record of `tick` as a file (see the
        // argument's comment).  Overwrites: after a rewind the replayed ticks'
        // records are the replayed world's.
        void dump_savestate(uint32_t tick, const char* source = "live") {
            // Step SFD: BMMO_DUMP_FINAL_LAG=N also writes the record of
            // tick - N into <dir>/final/ at each live tick - a record that old
            // is past every rewind's reach, so it is the world's final state
            // of that tick (an ordinary rewind does not rewrite the files).
            if (const char* lag_text = args_.dump_savestate_dir.empty() ? nullptr : std::getenv("BMMO_DUMP_FINAL_LAG"); lag_text && *lag_text && !std::strcmp(source, "live")) {
                const uint32_t lag = static_cast<uint32_t>(std::atoi(lag_text));
                const uint32_t old = tick > lag ? tick - lag : 0;
                if (old && !args_.dump_savestate_dir.empty() && old >= args_.dump_savestate_from && old <= args_.dump_savestate_until)
                    if (const std::vector<uint8_t>* final_blob = core_.recorded_savestate(old); !final_blob) {
                        ++dump_skipped_final_;   // step LFL: a record with no blob (light, or none taken)
                    } else {
                        std::error_code ec;
                        const std::filesystem::path dir = std::filesystem::path(args_.dump_savestate_dir) / "final";
                        std::filesystem::create_directories(dir, ec);
                        if (FILE* f = std::fopen((dir / (std::to_string(old) + ".sav")).string().c_str(), "wb")) {
                            std::fwrite(final_blob->data(), 1, final_blob->size(), f);
                            std::fclose(f);
                        }
                    }
            }
            compare_scripts(tick, source);
            if (args_.dump_savestate_dir.empty() || tick < args_.dump_savestate_from || tick > args_.dump_savestate_until) return;
            dump_scripts(tick);
            const std::vector<uint8_t>* blob = core_.recorded_savestate(tick);
            if (savestate_dump_logs_ == 0) {
                ++savestate_dump_logs_;
                logf("--dump-savestate: first tick %u in range, record %s, into %s (cwd %s)", tick, blob ? "has a blob" : "HAS NO BLOB",
                     args_.dump_savestate_dir.c_str(), std::filesystem::current_path().string().c_str());
            }
            if (!blob) {
                ++dump_skipped_blobs_;
                return;
            }
            std::error_code ec;
            std::filesystem::create_directories(args_.dump_savestate_dir, ec);
            const std::filesystem::path path = std::filesystem::path(args_.dump_savestate_dir) / (std::to_string(tick) + ".sav");
            if (FILE* f = std::fopen(path.string().c_str(), "wb")) {
                std::fwrite(blob->data(), 1, blob->size(), f);
                std::fclose(f);
            } else if (savestate_dump_logs_++ < 4) {
                logf("--dump-savestate: cannot write %s", path.string().c_str());
            }
        }

        // The scripts' state beside the blob: <tick>.scr, the bytes the record
        // of this tick carries (after a rewind, the replayed state's).
        void dump_scripts(uint32_t tick) {
            const std::vector<uint8_t>* recorded = core_.recorded_scripts(tick);
            if (!recorded) {
                ++dump_skipped_scripts_;
                return;
            }
            const std::vector<uint8_t>& bytes = *recorded;
            std::error_code ec;
            std::filesystem::create_directories(args_.dump_savestate_dir, ec);
            const std::filesystem::path path = std::filesystem::path(args_.dump_savestate_dir) / (std::to_string(tick) + ".scr");
            if (FILE* f = std::fopen(path.string().c_str(), "wb")) {
                std::fwrite(bytes.data(), 1, bytes.size(), f);
                std::fclose(f);
            }
        }

        // --compare-scripts: this tick's recorded scripts against the other
        // run's.  `source` says whose record this is: the live frame's, or the
        // replay's re-record after a rewind (then a difference is the replay's
        // own, if the live record agreed).
        void compare_scripts(uint32_t tick, const char* source) {
            if (args_.compare_scripts_dir.empty() || !args_.script_replay || scripts_.empty()) return;
            const std::vector<uint8_t>* recorded = core_.recorded_scripts(tick);
            if (!recorded) {
                ++compare_scripts_skipped_;
                return;
            }
            const std::vector<uint8_t>& mine = *recorded;
            const std::filesystem::path path = std::filesystem::path(args_.compare_scripts_dir) / (std::to_string(tick) + ".scr");
            FILE* f = std::fopen(path.string().c_str(), "rb");
            if (!f) return;
            std::vector<uint8_t> theirs;
            uint8_t buffer[4096];
            for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), f)) > 0;) theirs.insert(theirs.end(), buffer, buffer + n);
            std::fclose(f);
            if (compare_scripts_ticks_++ == 0)
                logf("--compare-scripts: first tick %u compared with %s", tick, args_.compare_scripts_dir.c_str());
            std::string key;
            // (step RK2: records equal but for the written-cell section are
            // equal - decision Q4, never compared)
            const auto d = mine != theirs ? bmmo::game::script_replay::diff(engine_->context(), scripts_, theirs, mine)
                                          : bmmo::game::script_replay::difference{};
            if (d.any) {
                // Keyed on every logical difference the diff lists, not the
                // first alone: a standing difference in one script must not
                // hide a new one in a script after it.
                key = d.detail.empty() ? d.where : d.detail;
                key += d.logical ? " [logical]" : " [float]";
                if (key != compare_scripts_last_ && compare_scripts_logs_++ < 200)
                    logf("--compare-scripts: tick %u (%s record): this run differs from the other at %s (%d logical, %d float; theirs vs ours)%s%s",
                         tick, source, d.where.c_str(), d.logical_count, d.float_count, d.detail.empty() ? "" : " :: ", d.detail.c_str());
            } else if (!compare_scripts_last_.empty() && compare_scripts_logs_++ < 200) {
                logf("--compare-scripts: tick %u (%s record): the scripts agree again", tick, source);
            }
            compare_scripts_last_ = key;
        }

        // The live frame's own navigation input - the camera rows set after the
        // previous tick, pending for this tick's PreSimulate pass, where the
        // replica polls the keys - is consumed by a re-simulation's own input
        // feed.  Re-armed by the binding's on_poll_resumed after every rewind
        // that replayed (the snapshot path used to do it by hand; the forced
        // and input-correction rewinds did not): without it the first live
        // tick after a replay ran on the last replayed tick's keys and camera,
        // and a key edge on that tick landed one tick late (measured on the
        // arena with --force-rollback 7:5: 6 mm at the edge, a metre 1300
        // ticks later; a 20:12 cadence never put an edge on that tick).
        void rearm_own_navigation() {
            const float (*cam)[3] = core_.previous_cam();   // nullptr until a camera was seen
            if (!own_replica_.active || !cam) return;
            std::string error;
            if (!bmmo::physics::navigation_input(engine_->physics(), own_replica_.entity.c_str(), 0, cam[0], cam[1],
                                                 cam[2], false, error))
                logf("own navigation rows after a rewind: %s", error.c_str());
        }

        // --reset-level-at / --activate-script (close-out step H1, FULL rows
        // RK3R-rec and RK3F): the first call names the tick base (b+N is
        // relative to it); each action runs once, at the first live tick at
        // or after its due tick.
        void h1_test_actions(uint32_t now) {
            if (!h1_base_known_) {
                h1_base_known_ = true;
                h1_base_ = now;
            }
            CKContext* context = engine_->context();
            const auto due = [&](int64_t at, bool rel) {
                return static_cast<uint32_t>(rel ? h1_base_ + static_cast<uint32_t>(at) : static_cast<uint32_t>(at));
            };
            if (args_.reset_level_at >= 0 && !h1_reset_done_
                    && static_cast<int32_t>(now - due(args_.reset_level_at, args_.reset_level_rel)) >= 0) {
                h1_reset_done_ = true;
                // Step INT: the intent noted (the frame that delivers it
                // records it), then the game's own message (game/level_intents.hpp).
                core_.note_reset_request(bmmo::session::intent_source::test_flag);
                logf("--reset-level-at: \"Reset Level\" sent to %d of 2 objects (Level, All_Balls) after tick %u "
                     "(tick base %u)", bmmo::game::send_reset_level(context), now, h1_base_);
            }
            if (args_.activate_script_at >= 0 && !h1_activate_done_
                    && static_cast<int32_t>(now - due(args_.activate_script_at, args_.activate_script_rel)) >= 0) {
                h1_activate_done_ = true;
                CKBehavior* script = bmmo::game::find_root_script(context, args_.activate_script.c_str());
                CKScene* scene = context ? context->GetCurrentScene() : nullptr;
                if (!script || !scene) {
                    logf("--activate-script: %s not found (or no scene) at tick %u", args_.activate_script.c_str(), now);
                } else {
                    const bool was_active = script->IsActive() != FALSE;
                    scene->Activate(script, TRUE);
                    bmmo::game::note_script_write();   // step OPC
                    logf("--activate-script: %s (#%u) activated after tick %u (tick base %u, frame %u next; it was %s)",
                         args_.activate_script.c_str(), static_cast<unsigned>(script->GetID()), now, h1_base_,
                         now - h1_base_ + 2, was_active ? "active" : "inactive");
                }
            }
        }

        // Rewind for no reason at all, on a fixed cadence (--force-rollback).
        // A solo session's world is a pure function of its recorded inputs, so
        // the hashes of a run with these must equal those of a run without; any
        // difference is state the replay failed to restore.  The cadence and
        // the traces are this client's; the rewind is the core's
        // (force_rewind, shared-core design step E5), and the live cells it
        // keeps stay kept until `forced` goes out of scope at the end, after
        // the traces, as before.
        void maybe_force_rollback() {
            if (!args_.rollback || (args_.force_rollback_every == 0 && args_.force_rollback_at.empty())) return;
            const uint32_t now = current_tick();
            uint32_t depth = args_.force_rollback_depth;
            if (!args_.force_rollback_at.empty()) {   // close-out step S3: --force-rollback-at
                const auto named = args_.force_rollback_at.find(now);
                if (named == args_.force_rollback_at.end() || force_rollback_at_done_.count(now)) return;
                force_rollback_at_done_.insert(now);
                depth = named->second;
                logf("forced rewind at %u: depth %u (--force-rollback-at)", now, depth);
            } else {
                if (now < depth + 2) return;
                if (now % args_.force_rollback_every != 0) return;
            }
            const uint32_t anchor = now - depth;
            std::string before;
            float factor_before = 0.0f, delta_before = 0.0f, factor_after = 0.0f, delta_after = 0.0f;
            bmmo_physics_clock_state clock_before{}, clock_after{};
            std::string clock_error;
            if (args_.trace_restore) {
                before = bmmo::physics::describe_cores_exact(engine_->physics());
                bmmo::physics::get_clock(engine_->physics(), factor_before, delta_before, clock_error);
                bmmo::physics::get_clock_state(engine_->physics(), clock_before, clock_error);
            }
            if (args_.trace_restore && core_.own_physicalized() && !core_.own_body_entity().empty() && contact_traces_ < 48) {
                ++contact_traces_;
                logf("contacts of %s before the rewind at %u: %s", core_.own_body_entity().c_str(), now,
                     bmmo::physics::describe_contacts(engine_->physics(), core_.own_body_entity().c_str()).c_str());
            }
            if (args_.trace_restore && queue_traces_ < 24) {
                ++queue_traces_;
                logf("PreSimulate queue before the rewind at %u: %s", now,
                     bmmo::physics::describe_presimulate_queue(engine_->physics()).c_str());
            }
            const auto forced = core_.force_rewind(depth);
            if (forced.rolled) {
                for (uint32_t t = anchor + 1; t <= now; ++t) dump_savestate(t, "replayed");
                if (args_.trace_restore && queue_traces_ < 24) {
                    ++queue_traces_;
                    logf("PreSimulate queue after the rewind at %u: %s", now,
                         bmmo::physics::describe_presimulate_queue(engine_->physics()).c_str());
                }
            }
            if (args_.trace_restore && core_.own_physicalized() && !core_.own_body_entity().empty() && contact_traces_ < 48) {
                ++contact_traces_;
                if (!args_.trace_body.empty() && now >= args_.trace_from && now <= args_.trace_until)
                    logf("body %s after the rewind (replayed to %u): %s", args_.trace_body.c_str(), now,
                         describe_traced_body(engine_->physics()).c_str());
                logf("contacts of %s after the rewind (replayed to %u): %s", core_.own_body_entity().c_str(), now,
                     bmmo::physics::describe_contacts(engine_->physics(), core_.own_body_entity().c_str()).c_str());
            }
            if (args_.trace_restore && restore_traces_ < 8) {
                ++restore_traces_;
                const std::string after = bmmo::physics::describe_cores_exact(engine_->physics());
                bmmo::physics::get_clock(engine_->physics(), factor_after, delta_after, clock_error);
                bmmo::physics::get_clock_state(engine_->physics(), clock_after, clock_error);
                // Its own line, with every argument cast: the status line's
                // printf taught what one missing specifier costs.
                logf("restore trace: clock before t=%a tlast=%a tnext=%a base=%a last=%a nmc=%d q=%d qmin=%a",
                     clock_before.current_time, clock_before.time_of_last_psi, clock_before.time_of_next_psi,
                     clock_before.base_time, clock_before.last_time, static_cast<int>(clock_before.next_movement_check),
                     static_cast<int>(clock_before.queued_events), static_cast<double>(clock_before.queue_min));
                logf("restore trace: clock after  t=%a tlast=%a tnext=%a base=%a last=%a nmc=%d q=%d qmin=%a",
                     clock_after.current_time, clock_after.time_of_last_psi, clock_after.time_of_next_psi,
                     clock_after.base_time, clock_after.last_time, static_cast<int>(clock_after.next_movement_check),
                     static_cast<int>(clock_after.queued_events), static_cast<double>(clock_after.queue_min));
                int changed = 0;
                const std::string fields = diff_core_dumps(before, after, changed);
                // CKIpionManager::SetDeltaTime is an exponential moving average
                // over a PERSISTENT m_DeltaTime, and Simulate() calls it every
                // time: so every replayed step moves the smoothed delta that
                // governs the integration, and nothing puts it back.  Printing
                // it exactly is the difference between suspecting that and
                // knowing it.
                logf("restore trace: forced rewind %u -> %u (depth %u) moved %d cores, "
                     "physics delta %a -> %a (%s, factor %a -> %a):%s",
                     now, anchor, depth, changed,
                     static_cast<double>(delta_before), static_cast<double>(delta_after),
                     delta_before == delta_after ? "UNCHANGED" : "MOVED",
                     static_cast<double>(factor_before), static_cast<double>(factor_after),
                     fields.empty() ? " none" : fields.c_str());
            }
        }

        // Every movable body in this client's world (platform movable_bodies):
        // the core leaves the balls out by what they are (step P), not by
        // the "Ball_" prefix, which the trafo explosion pieces share.
        std::vector<std::string> movable_body_names() {
            return bmmo::physics::movable_body_names(engine_->physics());
        }

        // How many bodies have an impulse queued for the next PSI at the moment
        // the rollback captures state (--trace, every 200 ticks)?
        //
        // Written to settle whether core->speed_change could be the replay'''s
        // remaining infidelity: it is hashed (world_hash.hpp feeds it), it is
        // NOT in bmmo_physics_body_state, and write_body_state zeroes it on
        // every write (design 8.4), so if it were non-zero at capture time
        // every restore would drop real motion.
        //
        // ANSWER: it is zero for essentially every body - 0 of 10 to 14 at
        // almost every sample over a 1700-tick solo session, with only
        // P_Modul_25_Bridge occasionally carrying a constant |dv| of 1.2121.
        // So there is nothing meaningful to carry and growing the bridge struct
        // would buy nothing.  Kept because it answers a recurring class of
        // question cheaply: is some IVP per-step state non-zero when we snap?
        // Which named fields of which cores differ between two
        // describe_cores_exact dumps.  Both are "name field=... field=..." per
        // line, sorted by name, so this is a token-wise compare keyed on the
        // name - and it reports the fields rather than a hash, which is the
        // whole point: a hash says "something moved", this says what.
        static std::string diff_core_dumps(const std::string& before, const std::string& after,
                                           int& bodies_changed) {
            const auto split = [](const std::string& text) {
                std::map<std::string, std::vector<std::string>> out;
                size_t pos = 0;
                while (pos < text.size()) {
                    const size_t end = text.find(0x0a, pos);
                    const std::string line = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
                    pos = end == std::string::npos ? text.size() : end + 1;
                    if (line.empty()) continue;
                    std::vector<std::string> tokens;
                    size_t t = 0;
                    while (t < line.size()) {
                        const size_t space = line.find(' ', t);
                        tokens.push_back(line.substr(t, space == std::string::npos ? std::string::npos : space - t));
                        t = space == std::string::npos ? line.size() : space + 1;
                    }
                    if (!tokens.empty()) out[tokens[0]] = std::move(tokens);
                }
                return out;
            };
            const auto a = split(before), b = split(after);
            std::string out;
            bodies_changed = 0;
            for (const auto& [name, tokens]: a) {
                const auto other = b.find(name);
                if (other == b.end()) { out += "\n    " + name + " GONE"; ++bodies_changed; continue; }
                std::string fields;
                for (size_t i = 1; i < tokens.size() && i < other->second.size(); ++i) {
                    if (tokens[i] == other->second[i]) continue;
                    fields += " " + tokens[i] + "->" + other->second[i];
                }
                if (fields.empty()) continue;
                out += "\n    " + name + fields;
                ++bodies_changed;
            }
            for (const auto& [name, tokens]: b)
                if (a.find(name) == a.end()) { out += "\n    " + name + " NEW"; ++bodies_changed; }
            return out;
        }

        void report_queued_impulses(uint32_t tick) {
            const std::string dump = bmmo::physics::describe_cores_exact(engine_->physics());
            int bodies = 0, queued = 0;
            std::string worst_name;
            double worst = 0.0;
            size_t pos = 0;
            while ((pos = dump.find("dv=", pos)) != std::string::npos) {
                ++bodies;
                // the name is the start of this body's entry: back to the
                // previous separator
                const size_t entry = dump.rfind(0x0a, pos);
                const size_t start = entry == std::string::npos ? 0 : entry + 1;
                std::string name = dump.substr(start, dump.find(' ', start) - start);
                double v[3] = {0, 0, 0};
                if (std::sscanf(dump.c_str() + pos + 3, "%la,%la,%la", &v[0], &v[1], &v[2]) == 3) {
                    const double mag = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                    if (mag > 0.0) {
                        ++queued;
                        if (mag > worst) { worst = mag; worst_name = name; }
                    }
                }
                pos += 3;
            }
            logf("queued impulses at tick %u: %d of %d bodies, worst %s |dv|=%.9f",
                 tick, queued, bodies, worst_name.empty() ? "-" : worst_name.c_str(), worst);
        }

        // recorded_input_at moved into the shared core at E9
        // (client_core_frame.cpp), over the platform's own_replica_name.

        // drain_due_events and apply_held_lifecycle moved into the shared core
        // at E6 (session/client_core.hpp, client_core_lifecycle.cpp).

        // process_own_echoes, process_own_echo, answer_set_aside,
        // expire_own_echoes, resync_own_life and move_own_birth moved into the
        // shared core at E7 (client_core_lifecycle.cpp).

        // join_rank, rewind_for_lifecycle, unphysicalize_remote,
        // make_remote_birth, apply_event, drain_pending_lives, the event log's
        // mute, live_first_tick, unphysicalize_mirror, live_drive,
        // physicalize_remote and attach_remote_navigation moved into the shared
        // core at E6 (client_core_lifecycle.cpp); the mirrors' platform half is
        // make_platform's (mirror_entity, make_mirror, unmake_mirror,
        // detach_mirror_navigation, attach_mirror_navigation, mute_event_log).

        // A mirror's navigation (platform attach_mirror_navigation, the host
        // half of the core's attach_remote_navigation): the shared navigation
        // with the level's leaf directions, once the graph is known.
        bmmo::session::mirror_navigation attach_mirror_navigation(uint32_t player, const std::string& entity,
                                                                  uint8_t ball_type, std::string& error) {
            if (!navigation_known_) return bmmo::session::mirror_navigation::unavailable;
            const float force = ball_type < ball_rows_.size() ? ball_rows_[ball_type].force : 0.0f;
            bmmo::physics::physics_direct direct(engine_->physics());
            return bmmo::game::attach_mirror_navigation(direct, navigation_, entity, player, force, error);
        }

        // Design 9.6: own ball driven by the replica in polling mode, retail
        // force leaves zeroed (see the mod's physics_session_attach_own_navigation).
        void attach_own_navigation(const std::string& ball_name, int ball_type) {
            if (!navigation_known_ || !navigation_.valid() || ball_name.empty()) return;
            std::string error;
            const float force = ball_type >= 0 && ball_type < static_cast<int>(ball_rows_.size()) ? ball_rows_[ball_type].force : 0.0f;
            bmmo::physics::physics_direct direct(engine_->physics());
            switch (bmmo::game::attach_own_replica(direct, navigation_, own_replica_, ball_name, force, error)) {
            case bmmo::game::own_replica_attach::failed:
                logf("own navigation replica: %s", error.c_str());
                return;
            case bmmo::game::own_replica_attach::created:
                logf("own ball %s driven by the navigation replica (force %.3f)", ball_name.c_str(), force);
                return;
            default:
                return;
            }
        }

        void zero_retail_forces() {
            CKContext* context = engine_->context();
            const float zero = 0.0f;
            for (const auto& leaf: navigation_.leaves) {
                auto* block = CKBehavior::Cast(context->GetObject(leaf.force_block));
                if (!block) continue;
                if (CKParameterIn* in = block->GetInputParameter(4))
                    if (CKParameter* source = in->GetRealSource()) source->SetValue(&zero, sizeof(zero));
            }
        }

        // The rollback engine's view of this client's world: the one binding
        // every user of the engine shares (session/rollback_binding.hpp, with
        // the in-process backend physics/physics_direct.hpp), composed with
        // the core's half (core_world_hooks: its births, the replayed
        // mirrors, the corrections, the moved own births) by the shared
        // bind_session_world (session/session_host_world.hpp, E9), plus what
        // only this client has - its trace switches, its births' options -
        // as options.
        bmmo::session::rollback_world rollback_world(const bmmo::session::core_world_hooks& hooks) {
            physics_direct_.manager = engine_->physics();
            CKIpionManager* physics = physics_direct_.manager;
            bmmo::session::session_world_options w;
            bmmo::session::rollback_binding_options& o = w.binding;
            o.delta_ms = bmmo::session::TICK_DELTA_MS;
            // The clock is always read (a restore shifts the calm references it
            // puts back by the live clock's offset); rewound only on
            // --restore-clock.
            o.restore_clock = args_.restore_clock;
            o.savestate_flags = args_.savestate_strict ? bmmo::physics::SAVESTATE_STRICT : 0u;
            o.own_key_codes = own_replica_.key_codes;
            o.own_key_blocks = own_replica_.key_blocks;
            o.own_key_count = own_replica_.key_count;
            // Polling resumed = a rewind replayed: the live frame's own
            // navigation input is re-armed (see rearm_own_navigation).
            o.on_poll_resumed = [this](const std::string&) { rearm_own_navigation(); };
            o.log = [](const std::string& text) { logf("%s", text.c_str()); };
            // Before each replayed tick's scripts and step, after the core's
            // births (the own beam stamped for it among them): the sector
            // manager's activation recorded for it, and the traces.
            w.replay_activation = [this](uint32_t tick) { replay_manager_activation(tick, true); };
            // Step N02R: after each replayed tick's step, the
            // IngameParameter[0][2] its live frame's chains wrote (host
            // support's manager_activations::after_replayed_step); step
            // N01R: and the [0][1].
            w.after_replayed_step = [this](uint32_t tick) {
                if (args_.park_births) return;
                const int written = manager_activations_.after_replayed_step(engine_->context(), tick);
                if (!written || cell_write_logs_++ >= 8) return;
                CKDataArray* parameters = engine_->data_array("IngameParameter");
                for (int column = 1; column <= 2; ++column) {
                    int value = 0;
                    if (!(written & (1 << column))) continue;
                    if (parameters) parameters->GetElementValue(0, column, &value);
                    logf("replay: IngameParameter[0][%d] = %d written after replayed tick %u (its live frame's write)", column,
                         value, tick);
                }
            };
            w.before_replayed_tick = [this](uint32_t tick) {
                // Step TSK: the pose this tick's live frame would have polled.
                trafo_catchup_.sample(engine_->context(), bmmo::physics::physics_direct(engine_->physics()), tick);
                proximity_catchup_.sample(engine_->context(), bmmo::physics::physics_direct(engine_->physics()), tick);
                if (!args_.trace_body.empty() && tick >= args_.trace_from && tick <= args_.trace_until)
                    logf("body %s before replayed tick %u: %s", args_.trace_body.c_str(), tick,
                         describe_traced_body(engine_->physics()).c_str());
                if (args_.trace_clock_until && tick >= args_.trace_clock_from && tick <= args_.trace_clock_until)
                    logf("clock before replayed tick %u: %s", tick, describe_clock().c_str());
                if (args_.trace_restore && core_.own_physicalized() && !core_.own_body_entity().empty() && contact_traces_ < 48) {
                    ++contact_traces_;
                    logf("contacts of %s at replayed tick %u, before its step: %s", core_.own_body_entity().c_str(), tick,
                         bmmo::physics::describe_contacts(engine_->physics(), core_.own_body_entity().c_str()).c_str());
                }
            };
            if (args_.replay_scripts) {
                // --replay-scripts: the whole frame, so every script runs for
                // the replayed tick too (an experiment, not the lockstep
                // recipe: the scripts outside the replay's selection are not
                // rewound).
                o.whole_frame = [this]() {
                    std::string error;
                    const bool ok = engine_->tick(error);
                    if (!ok) logf("replay frame: %s", error.c_str());
                    return ok;
                };
            }
            o.on_contacts_restored = [this](const std::string& entity, int made, const std::string& error,
                                            const std::vector<bmmo_physics_contact>& in) {
                if (!error.empty() && contact_restore_logs_++ < 8) logf("contact restore of %s: %s", entity.c_str(), error.c_str());
                if (made > 0 && args_.trace && contact_made_logs_++ < 40) {
                    std::string partners;
                    for (const auto& c: in) partners += std::string(partners.empty() ? "" : ",") + c.partner;
                    logf("contact restore of %s at tick %u: %d re-created of %zu recorded (%s)", entity.c_str(), current_tick(), made,
                         in.size(), partners.c_str());
                }
            };
            // The first eight only: a failure that never clears (a body the
            // capture refuses) would otherwise log every tick.  The engine
            // counts them (stats: savestate_capture_failures).
            o.on_savestate_capture_failed = [this](const std::string& error) {
                if (savestate_get_failures_++ < 8) logf("savestate capture failed: %s", error.c_str());
            };
            o.on_savestate_restored = [this](bool ok, const std::string& error, const bmmo::session::savestate_outcome&) {
                const bmmo::physics::savestate_report& report = physics_direct_.last_report;
                if (!ok && savestate_set_failures_++ < 8) logf("savestate restore failed: %s", error.c_str());
                for (const auto& warning: report.warnings)
                    if (savestate_warning_logs_++ < 8) logf("savestate restore: %s", warning.c_str());
                // Step F3X: a tie (two live controllers of one priority, name
                // and owner) is logged apart from the warnings' budget.
                if (report.ambiguous_controllers && savestate_ambiguous_logs_++ < 8)
                    logf("savestate restore at tick %u: %u ambiguous controller(s), the first taken", current_tick(),
                         report.ambiguous_controllers);
                if (args_.trace)
                    logf("savestate restore at tick %u: %s objects=%u cores=%u collisions=%u contacts=%u systems=%u units=%u "
                         "events=%u hull=%u skipped=%u ambiguous=%u owner_decided=%u unknown=%zu dropped=%zu warnings=%zu | clock "
                         "before {%s} after {%s}", current_tick(), ok ? "ok" : "FAILED", report.objects, report.cores, report.collisions,
                         report.contacts, report.systems, report.units, report.events, report.hull_entries, report.skipped,
                         report.ambiguous_controllers, report.owner_decided, report.unknown_bodies.size(), report.contacts_dropped.size(),
                         report.warnings.size(), savestate_clock_before_.c_str(), describe_clock().c_str());
            };
            // A body born inside the window is made again inside the replay,
            // at its birth tick, with the recipe and matrix its Physicalize
            // used (plan doc 9): the same insertion into IVP's tree, units and
            // caches the live frame made, where parking and re-posing it gave
            // the tree a different layout for good.  --insert-births: the
            // parked body is put where its Physicalize made it at the start
            // of its birth tick (set_body_matrix), its joints and controllers
            // untouched.  Not the default: a beam normalizes the quaternion
            // where the creation does not, so most insertions miss their
            // birth record in the last bit and fall back to the re-pose - a
            // second recheck after the step - and the 7:5 arm, exact on 52 of
            // 53 bodies under plain parking, came out off on six (measured
            // 2026-10-22).  The A/B stays.  Plan doc 10 (the default): a
            // mechanism body born inside the window is destroyed at the
            // restore, with its entity put back at the matrix its
            // Physicalize found (put_back_birth), and the replayed module
            // script makes it again the live way.  (Under --park-births it is
            // parked through the gap instead.)  bind_session_world installs
            // them over this client's birth log.
            w.births = &local_births_;
            // Step P: the trafo explosion pieces are made again at a
            // restore (the replayed reset takes them away again); T3: every
            // set's too.  Gap L, L4 (step EL9): bind_script_replay adds every
            // body of a selected module (rollback_world::revivable).
            // FULL step PRX: and the depth test's props (game/depth_test.hpp):
            // one the rule removed inside the window is made again at the
            // restore and removed again by the replayed rule at its tick.
            w.revivable = [this](const std::string& entity) {
                return explosion_pieces_.count(entity) != 0 || depth_test_.member(entity);
            };
            w.park_births = args_.park_births;
            w.insert_births = args_.insert_births;
            w.put_back = [this](const std::string& entity, const bmmo::session::local_birth& birth) {
                bmmo::game::put_back_birth(engine_->context(), entity, birth);
            };
            w.on_own_destroy_failed = [this](const std::string& entity) {
                if (recreate_logs_++ < 8) logf("own body %s could not be destroyed at the restore", entity.c_str());
            };
            w.on_destroy_failed = [this](const std::string& entity, const std::string& error) {
                if (recreate_logs_++ < 8) logf("birth: destroying %s at the restore failed: %s", entity.c_str(), error.c_str());
            };
            w.on_insert_failed = [this](const std::string& entity, uint32_t birth_tick, const std::string& error) {
                if (recreate_logs_++ < 8) logf("birth: inserting %s at tick %u failed: %s", entity.c_str(), birth_tick, error.c_str());
            };
            if (args_.script_replay && !scripts_.empty()) w.bind_scripts = [this](bmmo::session::rollback_world& world) {
                bmmo::session::script_binding_options so;
                so.context = engine_->context();
                so.scripts = &scripts_;
                so.hooks = &script_hooks_;
                so.bound_slots = [this](uint32_t tick) { return bmmo::session::bound_member_slots(core_.member_lives(), tick); };
                so.scripts_replayed = &scripts_replayed_;
                so.reset_ticks = &script_reset_ticks_;
                so.reset_skips = &script_reset_skips_;
                so.delta_ms = bmmo::session::TICK_DELTA_MS;
                so.diff_detail = args_.trace;
                so.replay_activation = !args_.park_births;
                // Step T3: the sets' scripts, recorded (v3), restored and run
                // first in every replayed frame, as the trafo frame live.
                so.trafo = trafo_on_ ? &trafo_registry_.part() : nullptr;
                // Step RO1: the live frames' order, and a string parameter
                // written back at its recorded length.
                so.live_order = &script_order_;
                so.resize_strings = true;
                // Step B2SW (G1, F): the behaviour manager's list as live.
                so.live_membership = true;
                // Step B7EG (gap Q): the PreSimulate queue with the records.
                so.callback_queue = true;
                // Step RK2 (record-format decision Q4): the written-cell
                // section with every record, back at the anchor.
                so.written_cells = true;
                so.written_columns = &written_columns_;   // the columns the records carry (status line)
                so.cells_memo = &cells_memo_;             // step OPB: walked only when what it reads changed
                so.record_reuse = true;                   // step OPC: an inactive script's record reused (BMMO_SCRIPT_REUSE)
                // Step G3 (world agreement 4.2): the proximity union's hold
                // section with every record (v6), back at the anchor.
                if (core_.proximity_union_active()) {
                    so.hold.capture = [this](std::vector<uint8_t>& out) { proximity_.capture(out); };
                    so.hold.restore = [this](const uint8_t* data, size_t size, std::string& error) {
                        return proximity_.restore(engine_->context(), data, size, error);
                    };
                }
                so.on_restore_failed = [this](const std::string& error) {
                    if (script_restore_logs_++ < 8) logf("script replay: restore failed: %s", error.c_str());
                };
                bmmo::session::bind_script_replay(world, physics_direct_, so);
            };

            bmmo::session::rollback_world world = bmmo::session::bind_session_world(physics_direct_, hooks, w);
            // Diagnostic (headless only: the mod has no blob diff): a replay
            // that does not reproduce the live record's blob is logged with
            // the first three differing fields, the overlap tree aside.
            world.diff_savestate = [this](const std::vector<uint8_t>& live, const std::vector<uint8_t>& replayed) {
                // The overlap tree's layout, the cache ring and the unit
                // numbering are left out: a replay that destroys and re-makes a
                // body orders them differently without any value differing (the
                // 7:5 arm is exact with them shifted), and they would hide the
                // physical field this check is for.  Bookkeeping only: not a
                // mismatch (an empty `where`).  Step DX3: an outside force
                // controller missing from or carried onto an own core - the
                // retail ball entities, which only this player's lives use (a
                // mirror is "<ball>_BMMO_<player>") - is design 9.3 (b)'s
                // named difference, set aside - only the controllers of
                // Gameplay_Ingame's own SetPhysicsForce blocks (read with the
                // navigation graph; none known: nothing is named), never a
                // level block's force controller on the own ball.
                std::vector<std::string> own;
                for (const ball_row& row: ball_rows_) own.push_back(row.name);
                const bmmo::physics::savestate_named_difference d = bmmo::physics::diff_savestate_named(
                        live.data(), live.size(), replayed.data(), replayed.size(), own,
                        bmmo::physics::outside_controllers::controller_names(outside_force_blocks_), true, 3, true);
                return bmmo::session::savestate_replay_difference{d.where, d.named};
            };
            // The end-of-replay diff is off unless BMMO_REPLAY_DIFF=on (step
            // DCL; on when unset before it): a run measures frames the mod
            // has, the first eight diffs cost 10-20 ms each, and every rewind
            // copied the live record's savestate for it while fewer than
            // eight were logged - nothing but the 'savestate replay:' lines
            // and the outside= counters reads it.  BMMO_REPLAY_DIFF=off also
            // drops the binding from sparse capture's verify, which then
            // compares the blobs byte for byte.
            const char* replay_diff = std::getenv("BMMO_REPLAY_DIFF");
            world.diff_replays = replay_diff && std::strcmp(replay_diff, "on") == 0;
            if (replay_diff && std::strcmp(replay_diff, "off") == 0) world.diff_savestate = nullptr;
            // The clock before a restore, for the report line above (--trace).
            if (args_.trace && world.set_savestate) {
                const auto inner = world.set_savestate;
                world.set_savestate = [this, inner](const std::vector<uint8_t>& blob, bmmo::session::savestate_outcome& outcome) {
                    savestate_clock_before_ = describe_clock();
                    return inner(blob, outcome);
                };
            }
            if (args_.trace && !args_.replay_scripts) {
                const auto inner = world.step;
                world.step = [this, inner, physics]() {
                    const bool diag = step_diag_ < 24;
                    if (diag)
                        for (const auto& [id, remote]: core_.remotes())
                            if (remote.navigation)
                                logf("core before step: %s", bmmo::physics::describe_core(physics, remote.entity.c_str()).c_str());
                    const bool ok = inner();
                    if (diag) {
                        ++step_diag_;
                        for (const auto& [id, remote]: core_.remotes())
                            if (remote.navigation)
                                logf("core after step:  %s", bmmo::physics::describe_core(physics, remote.entity.c_str()).c_str());
                    }
                    return ok;
                };
            }
            // The births a replayed tick made, in the birth log under that
            // tick: the event log is muted around the replayed frame, so a
            // body the replay made where the live frames made none (a sector
            // activation the live frames cancelled, re-issued in the replay)
            // had no Physicalize matrix to be put back to when a later rewind
            // destroyed it, and every rewind across that birth started its
            // Physicalize from wherever the last one had left the entity.
            // Only a birth the log does not already have at that tick (a
            // replay that agrees with the live frames adds nothing), and not
            // the balls (never destroyed or put back).
            // The one feed (FULL step AUD3, session_host_world.hpp birth_feed;
            // the retail host's too).
            if (world.pre_step) {
                const auto inner = world.pre_step;
                world.pre_step = [this, inner](uint32_t tick) {
                    bmmo::session::birth_feed feed(local_births_, tick, true,
                                                   [this](const std::string& entity) { return core_.is_ball(entity); });
                    bmmo::session::feed_muted_births(bmmo::physics::physics_direct(engine_->physics()), feed,
                                                     [&]() { inner(tick); }, [&](const std::string& entity) {
                        if (replay_birth_logs_++ < 8) logf("birth log: %s made by the replayed tick %u", entity.c_str(), tick);
                    });
                };
            }
            return world;
        }

        // SessionEnd (session_client_core::end): what --hold-event still
        // holds is discarded, said aloud (hooks.ending: event_hold::discard)...
        // ...and, after the journal closed, the own body guard is lifted
        // (hooks.ended; legacy_calls::own_body_guard_off until E11); the core
        // takes every mirror's navigation and body out after it (E6;
        // end_session_world until then).
        void own_body_guard_off() {
            std::string error;
            if (body_guard_) {
                bmmo::physics::set_body_guard(engine_->physics(), false, nullptr, error);
                body_guard_ = false;
                body_guard_entity_.clear();
            }
        }

        // The status line (shared-core design 1.3; E10): the core's text with
        // this client's own counters at their places, one log line.  The
        // window: line is the core's too (post_step step 31, hooks.window).
        bmmo::session::host_counters counters() const {
            bmmo::session::host_counters h;
            h.rebases = rebases_;
            h.activations_replayed = activations_replayed_;
            h.script_reset_skips = script_reset_skips_;
            h.probes_skipped = proximity_.skipped();
            h.probes_relatched = proximity_.relatched();
            h.unrecorded_array_reads = array_reads_.unrecorded;   // step RK2
            // (the binding's columns - the ones the records carry - not the
            // census's: the two are found apart; step RK2's review)
            h.written_cell_columns = written_columns_.size();
            // FULL step N3K (host-platform audit D3).
            h.manager_unpassed = static_cast<int64_t>(manager_activations_.outside_passes());
            h.manager_unpassed_handed_back = manager_activations_.outside_passes_handed_back();
            h.checkpoint_reholds = checkpoint_hold_.reholds();
            return h;
        }
        void report() {
            core_.settle_script_diffs();   // step SDF: the line counts every rewind's script diff
            log_line(core_.journal_status(counters(), false));   // step JNL: the line in the box too
            // RC4 (step B6RC's fix-up, review 2): what the dormant-script
            // encoding did in this process - trafo scripts written as one byte
            // from the ledger, walked and found built, walked and written as
            // a block, ledger entries the root guard refused, dormant entries
            // restored - so a session's evidence shows the path ran.  Only in
            // a session that runs the trafo inputs.
            if (trafo_on_) {
                const auto& d = bmmo::game::script_replay::dormancy();
                logf("trafo_dormancy: from_ledger=%llu healed=%llu walked=%llu guard_trips=%llu restored_built=%llu",
                     static_cast<unsigned long long>(d.from_ledger), static_cast<unsigned long long>(d.healed),
                     static_cast<unsigned long long>(d.walked), static_cast<unsigned long long>(d.guard_trips),
                     static_cast<unsigned long long>(d.restored_built));
            }
            // Gap Q (step B7EG): the PreSimulate queue's part of the records
            // and of every replay, in this process.
            {
                const auto& q = bmmo::game::script_replay::queue_stats();
                logf("cbq: captured=%llu rebuilt=%llu removed=%llu held=%llu holds=%llu unhold_clamped=%llu rebuild_fail=%llu "
                     "hold_fail=%llu no_record=%llu",
                     static_cast<unsigned long long>(q.captured), static_cast<unsigned long long>(q.rebuilt),
                     static_cast<unsigned long long>(q.removed), static_cast<unsigned long long>(q.held),
                     static_cast<unsigned long long>(q.holds), static_cast<unsigned long long>(q.unhold_clamped),
                     static_cast<unsigned long long>(q.rebuild_fail), static_cast<unsigned long long>(q.hold_fail),
                     static_cast<unsigned long long>(q.no_record));
            }
            // Step RK2: the records' written-cell section in this process.
            {
                const auto& w = bmmo::game::script_replay::written_cells_stats();
                logf("cells: captured=%llu columns=%llu rows=%llu restores=%llu restored_rows=%llu skipped=%llu compared=%llu"
                     " differed=%llu",
                     static_cast<unsigned long long>(w.captured), static_cast<unsigned long long>(w.captured_columns),
                     static_cast<unsigned long long>(w.captured_rows), static_cast<unsigned long long>(w.restores),
                     static_cast<unsigned long long>(w.rows), static_cast<unsigned long long>(w.skipped),
                     static_cast<unsigned long long>(w.compared), static_cast<unsigned long long>(w.differed));
            }
            // Step OPB: the written-cell columns' memo (hits, re-walks by
            // cause, verify mismatches, the watch list's size).
            logf("%s", cells_memo_.line().c_str());
            for (const std::string& note: cells_memo_.notes()) logf("%s", note.c_str());
            if (args_.script_replay) {   // step OPC
                const auto& reuse = bmmo::game::script_reuse_totals();
                logf("%s", reuse.line(bmmo::game::script_reuse_mode_from_env()).c_str());
                for (const std::string& note: reuse.notes) logf("%s", note.c_str());
            }
            if (args_.script_replay) {   // T3C e3
                const auto& memo = bmmo::game::slot_memo_totals();
                logf("%s", memo.line(bmmo::game::slot_memo_mode_from_env()).c_str());
                for (const std::string& note: memo.notes) logf("%s", note.c_str());
            }
            {   // T3C: find_entity's name cache, this thread's lookups since the process started
                const bmmo_physics_lookup_totals t = bmmo::physics::entity_lookup_totals();
                static const char* const modes[] = {"off", "on", "verify"};
                logf("lookup_cache: mode=%s hits=%llu fills=%llu shared=%llu verified=%llu mismatches=%llu",
                     t.cache_mode < 3 ? modes[t.cache_mode] : "?", static_cast<unsigned long long>(t.cache_hits),
                     static_cast<unsigned long long>(t.cache_fills), static_cast<unsigned long long>(t.cache_shared),
                     static_cast<unsigned long long>(t.cache_verified), static_cast<unsigned long long>(t.cache_mismatches));
            }
            // Steps RLM / FX1: the restores' membership ledger in this process -
            // registrations, those taken back, settled, and the replayed
            // frames' pending adds a later restore of the same live frame took
            // back (non-zero only with two rewinds in one live frame).
            {
                const auto& m = bmmo::game::script_replay::membership();
                logf("membership: reregistered=%llu flags_kept=%llu unregistered=%llu settled=%llu replayed_adds=%llu"
                     " replayed_removes=%llu replayed_taken_back=%llu replayed_kept=%llu replayed_unrecoverable=%llu"
                     " live_adds_taken=%llu live_adds_kept=%llu",
                     static_cast<unsigned long long>(m.reregistered), static_cast<unsigned long long>(m.flags_kept),
                     static_cast<unsigned long long>(m.unregistered), static_cast<unsigned long long>(m.settled),
                     static_cast<unsigned long long>(m.replayed_adds), static_cast<unsigned long long>(m.replayed_removes),
                     static_cast<unsigned long long>(m.replayed_taken_back),
                     static_cast<unsigned long long>(m.replayed_kept), static_cast<unsigned long long>(m.replayed_unrecoverable),
                     static_cast<unsigned long long>(m.live_adds_taken), static_cast<unsigned long long>(m.live_adds_kept));
                // The restores' delayed links (re-armed, refused, taken out
                // of flight, left in flight).
                const auto& links = bmmo::game::script_replay::link_totals();
                logf("%s", links.line().c_str());
                for (const std::string& note: links.notes) logf("delayed links: %s", note.c_str());
            }
            // Step LFL: what the dump and compare tools could not write or
            // compare: records with no blob or scripts - a light record (an
            // explicit --sparse-capture), or a live tick that took none.
            if (!args_.dump_savestate_dir.empty() || !args_.compare_scripts_dir.empty())
                logf("--dump-savestate / --compare-scripts: ticks skipped (record with none: light, or none taken): final=%u blobs=%u"
                     " scripts=%u compared=%u", dump_skipped_final_, dump_skipped_blobs_, dump_skipped_scripts_,
                     compare_scripts_skipped_);
            // Step RLC: the joint ledger - constraints named by their image in
            // the records, made again or replaced at a restore, in this process.
            {
                const auto& j = bmmo::game::script_replay::joint_stats();
                logf("joints: imaged=%llu recreated=%llu replaced=%llu missing=%llu unmatched=%llu reordered=%llu"
                     " order_failed=%llu",
                     static_cast<unsigned long long>(j.imaged), static_cast<unsigned long long>(j.recreated),
                     static_cast<unsigned long long>(j.replaced), static_cast<unsigned long long>(j.missing),
                     static_cast<unsigned long long>(j.unmatched), static_cast<unsigned long long>(j.reordered),
                     static_cast<unsigned long long>(j.order_failed));
            }
            if (frame_time_count_)
                logf("frame_time: frames=%llu p50=%.1f p99=%.1f p999=%.1f max=%.1f ms",
                     static_cast<unsigned long long>(frame_time_count_), frame_time_quantile(0.5),
                     frame_time_quantile(0.99), frame_time_quantile(0.999), frame_time_max_ms_);
            logf("%s", proximity_.lookup_line().c_str());
            logf("own matrix lookups: hits=%llu scans=%llu verified=%llu mismatches=%llu",
                 static_cast<unsigned long long>(matrix_hits_), static_cast<unsigned long long>(matrix_scans_),
                 static_cast<unsigned long long>(matrix_verified_), static_cast<unsigned long long>(matrix_mismatches_));
            // Step OPA: the journal hash's memo (hits, drops, verify mismatches).
            {
                const std::string memo = bmmo::physics::describe_surface_memo();
                size_t from = 0;
                while (from <= memo.size()) {
                    const size_t end = memo.find('\n', from);
                    logf("%s", memo.substr(from, end == std::string::npos ? std::string::npos : end - from).c_str());
                    if (end == std::string::npos) break;
                    from = end + 1;
                }
            }
        }

        // ------------------------------------------------------------ state
        arguments args_;
        std::unique_ptr<bmmo::sim::headless_engine> engine_;
        bmmo::physics::tick_record record_;
        bmmo::net::connection connection_ = bmmo::net::kInvalidConnection;
        bool in_room_ = false, join_sent_ = false, ready_sent_ = false, start_sent_ = false;
        int list_retries_ = 0;
        clock_type::time_point last_ready_sent_{};
        uint32_t room_id_ = 0;
        bool ended_ = false;
        bool level_finished_ = false;
        bmmo::map session_map_{};
        bool play_frame_seen_ = false, play_limit_failed_ = false;
        std::optional<clock_type::time_point> play_started_;
        size_t notified_ticks_ = 0;
        // --rejoin-at (step M0): done once; the lives this run began after a
        // rejoin (names the next journal).
        bool rejoin_done_ = false;
        uint32_t rejoin_join_delay_ms_ = 0;   // the pending Join's (the log)
        uint32_t journals_opened_ = 0;   // journal_path's calls (one a session)
        // Step F0: a rejoin's Join is out and no SessionStart came yet (a
        // RequestDenied then ends the run).
        bool rejoin_waiting_ = false;
        // Step F0: that Join was refused - exit code 4.
        bool rejoin_refused_ = false;
        // Step F0: the switches were compared with this life's first
        // assigned tick (reset by begin_session).
        bool switches_checked_ = false;
        // --rejoin-at TICK:MS (step TRL): the Join waits until this time.
        bool rejoin_join_pending_ = false;
        clock_type::time_point rejoin_join_due_{};
        // --leave-room-at (step M0): the Leave sent, and when.
        bool room_left_ = false;
        clock_type::time_point room_left_at_{};
        // The real clock until sync_report_clock takes it at report_init (step K1: through the clock entry).
        clock_type::time_point last_report_ = bmmo::session::real_session_clock().now(bmmo::session::clock_site::report_init);
        // --capture-inbound / --replay-inbound (inbound_capture.hpp): the file,
        // the main loop's passes and the steps (load_step() and frame() calls)
        // so far - the frame index of every captured record - and a replay
        // that ended with records left.
        bmmo::sim::inbound_capture inbound_;
        // The clock wall_now / wall_utc_ms read (step K1): the real one, or
        // (step K3) the capture's recording or replaying twin of it.  The
        // frame-time histogram reads the real clock itself.
        std::unique_ptr<bmmo::session::session_clock> inner_clock_;   // step T3: what a recording clock wraps
        std::unique_ptr<bmmo::session::session_clock> clock_owned_;
        bmmo::net::remote_transport* remote_ = nullptr;   // step T1c: through transport_
        size_t link_actions_done_ = 0;                    // step LF
        bmmo::session::session_clock* clock_ = &bmmo::session::real_session_clock();
        uint64_t flow_pass_ = 0;
        uint64_t flow_steps_ = 0;
        bool inbound_failed_ = false;
        std::FILE* send_trace_ = nullptr;   // --trace-sends

        int restore_traces_ = 0;
        VxVector resetpoint_seen_;           // CurrentLevel[0,3]'s position as last seen: a move is an own crossing
        bool checkpoint_held_ = false;       // the level's checkpoint manager run is held
        bmmo::game::checkpoint_activation_hold checkpoint_hold_;   // N3, kept every frame (FULL step N3K)
        CK_ID sector_manager_id_ = 0;
        bmmo::game::script_replay::selection scripts_;       // the script replay's scripts and satellites (game/script_replay.hpp)
        std::vector<CK_ID> script_activations_;              // the selected scripts whose activations are recorded (steps P, A1)
        std::set<std::string> explosion_pieces_;             // the trafo explosion pieces' entities (step P; session_host_support.hpp; T3: every set's too)
        // Step T3 (trafo-replication design 2.4, 2.11): this world's piece
        // sets, the bridge's hooks for them, the hold of the originals, and
        // whether this session runs the trafo as an input here (from the
        // anchor's quiesce to the session's end).
        bmmo::game::trafo_registry trafo_registry_;
        bmmo::game::trafo_set_hooks trafo_hooks_;
        bmmo::game::trafo_hold trafo_hold_;
        bool trafo_on_ = false;
        uint32_t trafo_reference_logs_ = 0;
        // The H8 leave switches' state.
        uint32_t leave_unphys_tick_ = 0, leave_trafo_tick_ = 0;
        bool was_physicalized_ = false;
        uint64_t snapshots_ignored_ = 0;   // --ignore-snapshots
        std::vector<CK_ID> scripts_replayed_;                // the scripts the last restore wrote: active at its anchor
        bmmo::game::script_replay_hooks script_hooks_;
        bmmo::game::checkpoint_phase_split checkpoint_phase_;  // the chain's own phase cell (game/checkpoint_phase.hpp)
        bmmo::game::array_reads::anchor_summary array_reads_;   // step RK2: the anchor's array-read census
        std::vector<bmmo::game::written_column> written_columns_;   // step RK2: the script binding's written-cell columns
        bmmo::game::array_reads::cells_memo cells_memo_;            // step OPB: their memo (BMMO_CELLS_MEMO)
        bmmo::game::sector_reset_guard reset_guard_;         // the retail sector resets, neutralized (game/sector_reset_guard.hpp)
        bmmo::game::level_intent_watch level_intents_;       // step INT: the frame's reset delivery and Menu_Dead (game/level_intents.hpp)
        std::vector<bmmo::game::deactivate_pin> deactivate_pins_;   // N2's pins (game/sector_deactivate_pin.hpp)
        bmmo::game::depth_test_rule depth_test_;             // FULL step PRX: Gameplay_Ingame/DepthTest as a rule (game/depth_test.hpp)
        bmmo::game::trafo_catchup trafo_catchup_;            // step TSK: the Trafo Manager's poll for re-stepped poses (game/trafo_catchup.hpp)
        uint32_t pickup_logs_ = 0;                           // step PCU: Life_Up / Extrapoint lines printed
        bmmo::game::proximity_catchup proximity_catchup_;    // step PCU: the checkpoints' and extra lives' polls (game/proximity_catchup.hpp)
        bmmo::game::sector_cell_split chain_cell_split_;     // the chain's own [0][1] (game/sector_cell_split.hpp, step B2SX)
        bmmo::game::tutorial_exit tutorial_exit_;            // step RK3: the Level 1 tutorial's exit event (found at the anchor)
        bmmo::game::tutorial_factor_hold tutorial_hold_;     // step RK3H: its frame-9 write held (made at the anchor)
        uint32_t script_restore_logs_ = 0;
        uint32_t script_reset_logs_ = 0;
        std::map<CK_ID, uint32_t> script_reset_ticks_;        // the tick each script was last told to reset
        uint64_t script_reset_skips_ = 0;                    // scripts a restore kept live for having been reset after its anchor
        std::string last_ball_forces_;                       // --trace: the last "ball forces" line
        std::string last_ball_contacts_;                     // --trace: the shape of the last "ball contacts" line
        uint32_t contact_restore_logs_ = 0;
        uint32_t contact_made_logs_ = 0;
        uint32_t savestate_get_failures_ = 0;                // the IVP savestate: capture and restore failures (logged once per 8)
        uint32_t savestate_set_failures_ = 0;
        uint32_t savestate_warning_logs_ = 0;
        uint32_t savestate_ambiguous_logs_ = 0;   // step F3X
        bmmo::physics::physics_direct physics_direct_;         // the binding's in-process backend (session/rollback_binding.hpp)
        std::string savestate_clock_before_;                 // describe_clock() just before the last savestate restore (--trace)
        uint32_t savestate_dump_logs_ = 0;                   // --dump-savestate write failures logged (the first 3)                // report warnings logged so far (the first 8)
        uint32_t compare_scripts_ticks_ = 0, compare_scripts_logs_ = 0;
        // Step LFL: the ticks --dump-savestate (its final/ set, the blobs,
        // the scripts) and --compare-scripts skipped, their record having
        // none (recorded light under an explicit --sparse-capture, or a live
        // tick that took none).
        uint32_t dump_skipped_final_ = 0, dump_skipped_blobs_ = 0, dump_skipped_scripts_ = 0, compare_scripts_skipped_ = 0;
        uint32_t recipe_parse_logs_ = 0, recreate_logs_ = 0, replay_birth_logs_ = 0;
        // Every activation of Gameplay_SectorManager the live frames made, by
        // the tick whose frame consumed it, for the replay to re-issue (host
        // support's manager_activations, plan doc 10).
        bmmo::game::manager_activations manager_activations_;
        uint64_t activations_replayed_ = 0;
        uint32_t cell_write_logs_ = 0;   // steps N02R, N01R: the [0][2] / [0][1] writes replayed, logged (the first 8 hook calls that wrote a cell)
        bmmo::session::live_script_order script_order_;   // step RO1: the live frames' script order
        void record_manager_activation(uint32_t tick, bool reset) {
            manager_activations_.record(engine_->context(), tick, reset);
        }
        // `inside`: a replayed tick (an explosion's referential is placed;
        // host support's manager_activations), not the live frame a rewind's
        // end re-issues for.
        void replay_manager_activation(uint32_t tick, bool inside = false) {
            if (args_.park_births) return;
            const uint64_t placed = manager_activations_.referentials_placed();
            const bmmo::game::manager_activation* a = manager_activations_.replay(engine_->context(), sector_manager_id_, tick, inside);
            if (manager_activations_.referentials_placed() != placed && manager_activations_.referentials_placed() <= 8)
                logf("replay: an explosion's referential placed where the live frame had it at tick %u", tick);
            if (!a) return;
            ++activations_replayed_;
            if (args_.trace_restore && recreate_logs_ < 24)
                logf("replay: sector manager activation re-issued at tick %u (activate %d, deactivate %d%s)", tick,
                     a->activate, a->deactivate, a->reset ? ", reset" : "");
        }
        // Every body this world made, by the tick of the record that first
        // carries it (host support's local_birth_log: the event log's
        // "recipe" line, engine change #19).
        bmmo::session::local_birth_log local_births_;
        uint32_t queue_traces_ = 0;                          // --trace-restore PreSimulate queue lines (the first 24)
        std::string compare_scripts_last_;   // the last logged first difference, so only changes are logged
        int contact_traces_ = 0;                            // --trace-restore: contact lines logged around rewinds
        std::set<uint32_t> force_rollback_at_done_;          // close-out step S3: --force-rollback-at ticks already rewound
        bool h1_base_known_ = false;                         // close-out step H1: --reset-level-at / --activate-script
        uint32_t h1_base_ = 0;
        bool h1_reset_done_ = false;
        bool h1_activate_done_ = false;
        // Step OWNB: the own ball's Physicalize block as own_physicalize_hook
        // saw it before the block ran (the live tick, the entity, and the
        // spawn flag of the entity before the birth cell moved it).
        struct {
            bool valid = false;
            uint64_t serial = 0;
            std::string entity;
            bool spawn = false;
        } own_pre_;
        int physicalize_hooked_ = 0;          // the Physicalize blocks own_physicalize_hook is on
        uint32_t live_tick_number_ = 0;       // the session tick of the live tick live_tick_serial_ numbers
        // The own ball's last Physicalize as capture_own_physicalize() saw it
        // before the step: what report_physicalize sends (design 9.10).
        struct {
            bool valid = false;
            uint32_t tick = 0;
            std::string entity;
            VxMatrix pose;
            bool spawn = false;                  // at CurrentLevel[0,3] then: flagged, and kicked
        } own_capture_;
        // The engine_->tick() frame() is running, numbered from 1, and 0
        // outside it - a replayed step runs the PreSimulate pass too, and only
        // the live tick an own_physicalize_callback was armed for may capture.
        uint64_t live_tick_serial_ = 0;
        uint64_t live_ticks_ = 0;
        bool own_group_set_ = false;
        int own_group_logs_ = 0;   // step OWG: the first 64 adoptions logged
        int load_waited_ = 0;
        bmmo::game::sequencer_state level_sequencers_;
        bmmo::game::proximity_countdown_state level_proximities_;   // step Q, as the server's
        clock_type::time_point origin_;
        int rebases_ = 0;
        // Step DX9: the frames run on the pacer's origin since it last
        // (re)started - the old numbering's count when a resync renumbers -
        // and the resyncs whose renumbering kept the phase.
        int64_t paced_frames_ = 0;
        int pacer_phases_kept_ = 0;
        // True from a kept-phase renumbering until the next frame runs (or
        // another numbering restarts the origin): a newer resync assignment
        // meanwhile keeps that phase as well (step DX9's gate round).
        bool phase_kept_unrun_ = false;
        // --join-cue (step DX9): the level loaded ahead (-1 none, or taken by
        // a session), the room found before the cue, and the Join sent.
        int preloaded_level_ = -1;
        uint32_t cue_room_ = 0;
        bool cue_joined_ = false;
        clock_type::time_point run_started_{};   // --join-at-ms's origin
        std::vector<recipe_run> recipe_;          // step T2: --recipe-frames
        size_t lives_begun_ = 0;                  // step T2: --ready-at-ms's index
        uint32_t ready_hold_ms_ = 0;
        unsigned char lane_keys_[256] = {};                  // --keep-lane: this frame's keys with the steer added
        int lane_steers_ = 0;
        int lane_dwell_key_ = -1;                            // --keep-lane-dwell: the steer's held key, -1 none
        int lane_dwell_frames_ = std::numeric_limits<int>::max();   // frames in that state (saturates at N)
        unsigned char brake_keys_[256] = {};                 // --brake-tap: this frame's keys with the tap
        int64_t brake_up_frames_ = 0;                        // --brake-tap: frames whose record held UP
        int lane_tap_key_ = -1;                              // --keep-lane-tap: the key being tapped, -1 none
        int lane_tap_phase_ = 0;                             // --keep-lane-tap: frames into its N + M cycle
        bmmo::game::navigation_graph navigation_;
        bool navigation_known_ = false;
        std::vector<uint32_t> outside_force_blocks_;         // step DX3: Gameplay_Ingame's SetPhysicsForce blocks
        bmmo::physics::force_alias::table force_aliases_;    // FULL step WFA: built at the anchor
        std::vector<ball_row> ball_rows_;
        // The keys frame() set for the step (post_step's observe_input).
        const unsigned char* frame_keyboard_ = nullptr;
        int trace_frames_ = 0;
        bool beam_done_ = false;
        bool beam2_done_ = false;   // --beam2
        std::vector<bool> more_beams_done_;   // a later --beam (step S6)
        std::vector<bool> sector_at_done_;    // --sector-at (step S6)
        // The sector placement (step S6): the copies this process made at
        // its anchor, released before the engine goes (release_placement).
        bmmo::game::sector_placement placement_;
        // The proximity union (step G3): the mechanism blocks this process
        // rewired at its anchor under WORLD_PROXIMITY_UNION, released before
        // the engine goes (release_proximity).
        bmmo::game::proximity_union proximity_;
        // The own entities' matrices by name (entity_matrix, set_entity_matrix:
        // the core's own matrices of every live and replayed tick, two or
        // three entities a tick).  A scan walks every 3D entity: on the
        // public L6 re-drive's client 0 the own matrices took 18 us of the
        // 58 us a replayed tick spends before its step.
        // BMMO_MATRIX_LOOKUP (off | on | verify, on when unset) keeps name ->
        // CK id by the proximity union's candidate_entity rule: a name is
        // entered when one 3D entity alone had it at the fill; a hit is taken
        // while the id still names a 3D entity of that name; anything else
        // scans and fills again.  The premise is the same: no second entity
        // of the name appears before the first in the scan's order (the
        // balls' names are their own).  Verify scans every hit too, returns
        // the scan's answer and counts a difference.
        CK3dEntity* matrix_entity(const std::string& name) {
            CKContext* context = engine_->context();
            const auto scan = [&](CKObject* after) {
                return CK3dEntity::Cast(
                    context->GetObjectByNameAndParentClass(const_cast<CKSTRING>(name.c_str()), CKCID_3DENTITY, after));
            };
            static const int mode = [] {   // 0 off, 1 on, 2 verify
                const char* text = std::getenv("BMMO_MATRIX_LOOKUP");
                if (text && (std::strcmp(text, "off") == 0 || std::strcmp(text, "0") == 0)) return 0;
                return text && std::strcmp(text, "verify") == 0 ? 2 : 1;
            }();
            if (mode == 0) return scan(nullptr);
            const auto it = matrix_ids_.find(name);
            const bool shared = it != matrix_ids_.end() && it->second == 0;
            if (it != matrix_ids_.end() && !shared) {
                CK3dEntity* entity = CK3dEntity::Cast(context->GetObject(it->second));
                const char* entity_name = entity ? entity->GetName() : nullptr;
                if (entity_name && name == entity_name) {
                    ++matrix_hits_;
                    if (mode == 1) return entity;
                    CK3dEntity* scanned = scan(nullptr);
                    ++matrix_verified_;
                    if (scanned != entity) ++matrix_mismatches_;
                    return scanned;
                }
                matrix_ids_.erase(it);
            }
            CK3dEntity* found = scan(nullptr);
            // Unique: the scan resumed after the first finds no other.
            if (found && !shared) matrix_ids_[name] = scan(found) ? 0 : found->GetID();
            ++matrix_scans_;
            return found;
        }
        std::unordered_map<std::string, CK_ID> matrix_ids_;   // 0: the name was shared at the fill
        uint64_t matrix_hits_ = 0, matrix_scans_ = 0, matrix_verified_ = 0, matrix_mismatches_ = 0;
        // (kOwnEchoDeadlineTicks, kOwnEchoUplinkSettleTicks and
        // kOwnRecordKeepTicks moved into the core state at E7.)
        // Step BMX: the mirrors' clones, one per player and ball type
        // (remote_entity), forgotten when the engine reboots.
        bmmo::game::mirror_clones mirror_clones_;
        // --hold-event (FULL step R6H: the shared helper): how many own events
        // of the held type were made, and the ones held back until their
        // release time.
        bmmo::session::event_hold event_hold_;
        bool force_own_move_armed_ = false;   // --force-own-move armed (once)
        bool paused_once_ = false;
        bool resync_at_done_ = false;   // --resync-at fired
        bool have_first_base_ = false;  // --record-by-tick: the first assigned base
        uint32_t first_base_ = 0;
        // The own ball's navigation replica (design 9.6; host support's
        // own_replica since E9): whether it drives the own ball, the entity
        // it was last attached to, and the keys it polls.
        bmmo::game::own_replica own_replica_;
        // Step EL8: the navigations made for revived own lives (the trafo's
        // old ball), destroyed with the body at the replayed death.
        std::set<std::string> revive_navigations_;
        bool body_guard_ = false;
        std::string body_guard_entity_;
        int step_diag_ = 0;
        // The shared session-client core (docs/session-client-core-design.md):
        // its state (design 1.2) is private since step E11.  Last, so it is
        // destroyed first, as the journal was.
        bmmo::session::session_client_core core_{make_platform(), make_capabilities()};
    };

    int own_physicalize_hook(const CKBehaviorContext& context) {
        if (g_physicalize_client) g_physicalize_client->before_physicalize(context.Behavior);
        return g_physicalize_original ? g_physicalize_original(context) : CKBR_GENERICERROR;
    }

    int own_physicalize_callback::Execute() {
        if (!armed_) {
            armed_ = true;
            return 0;
        }
        // Only inside the live tick it was armed for: a rewind's replayed
        // steps run this pass too, and a tick that never reached its
        // Simulate() leaves a stale callback behind.
        if (client_->live_tick_serial_ == serial_) client_->capture_own_physicalize(tick_);
        return 1;
    }
}

int main(int argc, char** argv) {
    // The SimTool has had this since the reset heisenbug; the session client
    // had not, which is why a crash here used to be a bare 0xC0000005 from the
    // harness with no stack at all.
    bmmo::sim::install_crash_reporter();
    bmmo::sim::opt_out_of_power_throttling();
    // Step SIO: the journal, the capture and the log are written by one I/O
    // thread from here on; a crash drains them (best effort, bounded).
    start_session_io();
    bmmo::sim::set_crash_drain(drain_session_io);
    arguments args;
    if (!parse(argc, argv, args)) { usage(); return 1; }
    set_log_flush(args.io_flush.log);   // step IOF
    // The engine changes the working directory to the game's Bin while it
    // boots: a relative dump directory means the one the client was started
    // in (the harness gives every client its own).
    for (std::string* dir: {&args.dump_savestate_dir, &args.compare_scripts_dir}) {
        if (dir->empty()) continue;
        std::error_code ec;
        const auto absolute = std::filesystem::absolute(*dir, ec);
        if (!ec) *dir = absolute.string();
    }
    role::init_process();
#if BMMO_WITHOUT_GNS
    if (args.coordinator.empty()) {
        logf("this build has no GameNetworkingSockets (BMMO_WITHOUT_GNS): it runs only coordinated (--coordinator)");
        return 1;
    }
#else
    if (args.coordinator.empty()) bmmo::net::gns::start(bmmo::DebugOutput);
#endif
    session_client client(args);
    {
        std::string command_line;
        for (int i = 0; i < argc; ++i) command_line += (i ? " " : "") + std::string(argv[i]);
        if (!client.open_inbound(command_line)) return 1;
    }
    if (!client.boot()) return 1;
    // A replay has no network: the capture is its server.
    if (!client.replaying_inbound() && !client.connect()) { logf("connect failed"); return 1; }
    client.run();
    const int code = client.exit_code();
    logf("exit code %d", code);
    return code;
}

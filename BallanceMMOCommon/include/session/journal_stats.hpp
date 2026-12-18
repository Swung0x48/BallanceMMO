#pragma once

// Step JNL: the journal's typed records of what the analyses read - the
// data the logs used to be the only home of (input delay, members, resyncs,
// lead, rewinds, the window and status counters, the server's step time and
// the members' telemetry).  Logs are for people; every number a report,
// gate or criterion reads is in the journal (docs/realtime-design.md
// 'Built (the journal carries what the analyses read, step JNL)').
//
// One table: each kind has a name, a class and its fields.  A journal
// describes itself - its SCHEMA record (tag 10, written with the HEADER)
// lists the kinds this writer records, with their ids, classes and field
// names - so a reader keeps no copy of this table, and a kind absent from a
// file's SCHEMA means "not recorded", never 0.
//
//   SCHEMA (tag 10) = u32 first_tick , u16 n ,
//                     n x ( u16 id , str name , u8 class , u8 nfields , nfields x ( str name , u8 type ) )
//   STAT   (tag 11) = u32 tick , u16 kind , the values in the kind's field order
//   CLOCK  (tag 12) = the same payload, for a kind of class 1 or 2
//
// type 'i' = a signed integer as zigzag LEB128, 'f' = f64, 's' = a str of up
// to kJournalMaxText (65 535) bytes - one of exactly that size was cut.
// Class 0 (logical) values follow from the ticks alone: STAT, compared byte
// for byte between two runs.  Class 1 is a clock read at a recorded clock
// site (session/clock_site.hpp: exact under the virtual clock and a capture
// replay), class 2 a raw clock read or a link's status (neither): both are
// CLOCK, which a run-to-run compare skips (scripts/journal_compare.py).
// Nothing here reads a clock: a record carries a value its site already had.

#include <cstddef>
#include <cstdint>

namespace bmmo::session {
    enum class stat_class : uint8_t { logical = 0, clock_site = 1, raw = 2 };

    // The writer a kind belongs to (a SCHEMA lists its own side's kinds).
    constexpr uint8_t STAT_SERVER = 1;
    constexpr uint8_t STAT_CLIENT = 2;

    struct stat_field {
        const char* name;
        char type;   // 'i', 'f' or 's'
    };

    struct stat_kind_info {
        const char* name;
        stat_class klass;
        uint8_t side;
        const stat_field* fields;
        uint8_t field_count;
    };

    // The ids are the table's order and never change meaning: a new kind
    // goes at the end.
    enum class stat_kind : uint16_t {
        // server
        server_config = 0,   // at the open: the switches the criteria read
        ready,               // the members were ready, the first step
        resync_state,        // a resync state emitted (the note's numbers and the request's)
        resync_cost,         // its capture and coding time
        resync_wire,         // what the server put on the wire for it
        lead,                // a SessionLead decided and sent (the plan, never recomputed)
        lateness,            // a raise or lower and what became of it
        s1,                  // an S1 line of the lateness meter, as key=value text
        step,                // the step time over a window of ticks
        link,                // a member's round trip at the start (it sized the input delay)
        telemetry,           // a member's SessionTelemetry as received
        s5,                  // a lifecycle event's intake-to-send delay
        // client
        rewind,              // one rewind of the rollback engine: what was asked (its base and depth: rewind_base)
        window,              // the 60-tick window counters (the window: line)
        status,              // the session's counters at its end (the status: line's logical part)
        status_clock,        // the status line's clock values and the whole line (each headless report's too)
        stall,               // a stall the headless client was told to make (--stall-ms)
        resync_request,      // server: a resync request as the runner took it (the log's "P resynced at tick B")
        ghost,               // server: a ball's spawn ghost made or gone solid (the world's spawn ghost lines)
        own_death,           // client: what became of an own death the server applied late (its line)
        rewind_base,         // client: the base a rewind restored and the ticks it re-simulated (after its rewind)
        s1_quorum,           // server: an S1 quorum summary or arrival line (clock-derived quantiles)
        // Step JNL2 (server only: the client's table, and so every client
        // journal's SCHEMA, is unchanged).
        boot,                // server: the world's ready instant from the boot request (the load time)
        leave,               // server: a member out of the session, and why
        session_end,         // server: the session's end counters (the end line's)
        base_due,            // server: a late joiner's start correction (when its base was due)
        // Step INT (session/intent.hpp): the player intents.
        intent,              // client: an intent of this member, at the session tick it applies at
        member_intent,       // server: a member's SessionIntent as received
        room_intent,         // server: a room or legacy request about a running session (restart votes, requests)
        // Fork detection step FD1 (session/world_check.hpp; the fork detection design, 14.4): report only.
        world_report,        // client: the terms of a retired sample tick, as reported (or held back)
        fork_notice,         // client: a SessionWorldFork as received
        world_agree,         // server: a member's report and the compare's result
        fork_open,           // server: an episode opened
        fork_detail,         // server: the member's DETAIL report against the server's rows
        fork_decision,       // server: the would-heal tier and tick (nothing heals in FD1)
        fork_close,          // server: an episode closed
        fork_blind,          // server: a member not compared for 660 ticks, and its end
        world_check_end,     // server: the session's world-check counters
        fork_heal,           // server: a fork heal sent (in place, or the fallback re-assign)
        fork_verify,         // server: a heal verified (healed, re_fork, heal_failed)
        fork_kick,           // server: a member taken out of the physics session after 6 heals that did not hold
        fork_reopen,         // server: a difference within 3960 ticks of a close reopened its episode
        heal_apply,          // client: an in-place heal's state applied, missed or dropped
        count
    };

    namespace stat_fields {
        constexpr stat_field server_config[] = {{"lead_adjust", 'i'}, {"patience", 'i'}};
        constexpr stat_field ready[] = {{"players", 'i'}, {"first_tick", 'i'}};
        constexpr stat_field resync_state[] = {
            {"player", 'i'}, {"tick", 'i'}, {"base", 'i'}, {"rows", 'i'}, {"script_bytes", 'i'},
            {"savestate_bytes", 'i'}, {"raw_bytes", 'i'}, {"frame_bytes", 'i'}, {"ref_tick", 'i'},
            {"last_full", 'i'}, {"counted_through", 'i'}, {"error", 's'}, {"path_first", 'i'}, {"path_ticks", 'i'}};
        constexpr stat_field resync_cost[] = {{"player", 'i'}, {"tick", 'i'}, {"capture_us", 'i'}, {"code_us", 'i'}};
        constexpr stat_field resync_wire[] = {{"player", 'i'}, {"tick", 'i'}, {"frame_bytes", 'i'}, {"wire_bytes", 'i'},
                                              {"sent", 'i'}};
        constexpr stat_field lead[] = {
            {"player", 'i'}, {"id", 'i'}, {"k", 'i'}, {"decided", 'i'}, {"cap", 's'}, {"binding", 's'}, {"at", 'i'},
            {"held_from", 'i'}, {"effective", 'i'}, {"dropped", 'i'}, {"epoch", 'i'}, {"sector_bound", 'i'}};
        constexpr stat_field lateness[] = {{"player", 'i'}, {"tick", 'i'}, {"raise", 'i'}, {"k", 'i'}, {"rule", 's'},
                                           {"streak", 'i'}, {"offset", 'i'}, {"route", 's'}};
        constexpr stat_field s1[] = {{"kind", 's'}, {"text", 's'}};
        constexpr stat_field s1_quorum[] = {{"kind", 's'}, {"text", 's'}};
        constexpr stat_field step[] = {{"first", 'i'}, {"last", 'i'}, {"p50_us", 'i'}, {"p99_us", 'i'}, {"max_us", 'i'}};
        constexpr stat_field link[] = {{"player", 'i'}, {"ping_ms", 'i'}, {"worst_ms", 'i'}, {"input_delay", 'i'}};
        constexpr stat_field telemetry[] = {
            {"player", 'i'}, {"host", 'i'}, {"tick", 'i'}, {"ticks", 'i'}, {"frames", 'i'}, {"interval_p50", 'i'},
            {"interval_p99", 'i'}, {"interval_p999", 'i'}, {"interval_max", 'i'}, {"over_33", 'i'}, {"over_50", 'i'},
            {"over_100", 'i'}, {"work_p99", 'i'}, {"work_max", 'i'}, {"rewinds", 'i'}, {"replayed", 'i'},
            {"resyncs", 'i'}, {"holds", 'i'}, {"starved", 'i'}, {"behind_max", 'i'}, {"inbound_p50", 'i'},
            {"inbound_p99", 'i'}, {"inbound_max", 'i'}, {"ping_ms", 'i'}};
        constexpr stat_field s5[] = {{"player", 'i'}, {"type", 's'}, {"origin", 'i'}, {"applied", 'i'},
                                     {"delay_us", 'i'}, {"to", 'i'}, {"flag", 's'}};
        constexpr stat_field rewind[] = {{"anchor", 'i'}, {"at", 'i'}, {"cause", 'i'}, {"body", 's'}};
        constexpr stat_field rewind_base[] = {{"at", 'i'}, {"base", 'i'}, {"depth", 'i'}};
        constexpr stat_field window[] = {
            {"tick", 'i'}, {"inrew", 'i'}, {"inrew_depth", 'i'}, {"life", 'i'}, {"life_depth", 'i'},
            {"forced", 'i'}, {"forced_depth", 'i'}, {"snaprb", 'i'}, {"snaprb_depth", 'i'}, {"snaps", 'i'},
            {"resyncs_sent", 'i'}, {"resyncs_done", 'i'}, {"rebases", 'i'}, {"relay", 'i'}, {"late", 'i'},
            {"covered", 'i'}, {"subst_recv", 'i'}, {"subst_diff", 'i'}, {"subst_same", 'i'},
            {"subst_bodiless", 'i'}, {"subst_late", 'i'}, {"substrew", 'i'}, {"substrew_depth", 'i'},
            {"subst_deferred", 'i'}, {"subst_unseen", 'i'}, {"subst_subsumed", 'i'}, {"subst_saved", 'i'},
            {"lead_adj", 'i'}, {"lead", 'i'}, {"slew", 'i'}, {"moved", 'i'}, {"echo_acked", 'i'},
            {"echo_moved", 'i'}, {"echo_superseded", 'i'}, {"echo_rejected", 'i'}, {"echo_missing", 'i'},
            {"own_moved", 'i'}, {"own_removed", 'i'}, {"own_resynced", 'i'}, {"superseded", 'i'},
            {"replaced", 'i'}, {"lag", 's'}, {"inrew_src", 's'}, {"sector_margin", 's'}};
        constexpr stat_field status[] = {
            {"tick", 'i'}, {"frames", 'i'}, {"mism", 'i'}, {"rb", 'i'}, {"unmatched", 'i'},
            {"hard", 'i'}, {"mech_hard", 'i'}, {"max_err", 'f'}, {"mech_max_err", 'f'}, {"starved", 'i'},
            {"worst", 'i'}, {"rebases", 'i'}, {"resyncs_sent", 'i'}, {"resyncs_done", 'i'},
            {"snapshots_received", 'i'}, {"snapshots_applied", 'i'}, {"snapshots_stale", 'i'},
            {"relay_new", 'i'}, {"relay_dup", 'i'}, {"relay_parked", 'i'}, {"relay_late", 'i'},
            {"relay_covered", 'i'}, {"lag_max", 'i'}, {"lag_p99", 'i'}, {"mechanisms_known", 'i'},
            {"mechanisms_resolved", 'i'}, {"subst_recv", 'i'}, {"subst_diff", 'i'}, {"subst_same", 'i'},
            {"subst_bodiless", 'i'}, {"subst_rew", 'i'}, {"subst_late", 'i'}, {"lead_adj", 'i'},
            {"echo_acked", 'i'}, {"echo_moved", 'i'}, {"echo_superseded", 'i'}, {"echo_rejected", 'i'},
            {"echo_missing", 'i'}, {"own_moved", 'i'}, {"own_removed", 'i'}, {"own_resynced", 'i'},
            {"own_remakes", 'i'}, {"own_other", 'i'}, {"scr_restores", 'i'}, {"scr_failures", 'i'},
            {"scr_mismatches", 'i'}, {"scr_float", 'i'}, {"scr_reset_skips", 'i'}, {"holds", 'i'},
            {"input_rewinds", 'i'}, {"life_rewinds", 'i'}, {"forced_rollbacks", 'i'}, {"sdiff_on", 'i'},
            {"sdiff_queued", 'i'}, {"sdiff_classified", 'i'}, {"sdiff_forced", 'i'}, {"sdiff_unclassified", 'i'},
            {"sdiff_max", 'i'}, {"sdiff_rewound", 'i'}};
        constexpr stat_field status_clock[] = {{"resim", 'i'}, {"t_rest", 'f'}, {"t_rep", 'f'}, {"t_max", 'f'}, {"t_cap", 'f'},
                                               {"lead", 'f'}, {"hold_max", 'f'}, {"text", 's'}};
        constexpr stat_field stall[] = {{"ms", 'i'}, {"tick", 'i'}};
        // `why`: "resync" (the member's SessionResync), "start" (the start
        // handshake's), "again" (a base the runner stepped first, re-answered)
        // or "join" (a late joiner's state); `state`: 1 when the server's state
        // follows to the member alone, 0 for the legacy full snapshot.
        constexpr stat_field resync_request[] = {{"player", 'i'}, {"base", 'i'}, {"last_full", 'i'},
                                                 {"counted_through", 'i'}, {"why", 's'}, {"state", 'i'},
                                                 {"reason", 's'}};
        constexpr stat_field ghost[] = {{"player", 'i'}, {"tick", 'i'}, {"solid", 'i'}};
        constexpr stat_field own_death[] = {{"origin", 'i'}, {"applied", 'i'}, {"at", 'i'}, {"line", 's'}};
        // Microseconds from the boot request (server_boot_requested) to the
        // world being ready (runner_world_ready): the log's load time.  The
        // phases' starts are not recorded: the boot blocks the runner, whose
        // instant() does not move inside it, so a phase's time would need a
        // new clock read.
        constexpr stat_field boot[] = {{"ready_us", 'i'}, {"players", 'i'}};
        // `why`: the operator line's reason ("left the room", "disconnected",
        // "kicked from the room", "finished the level", "did not report
        // ready") or, where the caller printed its own line, its category
        // ("refused", "start too late", "stalled", "not added").
        constexpr stat_field leave[] = {{"player", 'i'}, {"why", 's'}, {"resyncs", 'i'}};
        constexpr stat_field session_end[] = {{"ticks", 'i'}, {"lives", 'i'}, {"resyncs", 'i'}, {"flagged", 'i'},
                                              {"rejected", 'i'}, {"restamped", 'i'}, {"superseded", 'i'}};
        constexpr stat_field base_due[] = {{"player", 'i'}, {"base", 'i'}, {"due_us", 'i'}, {"rtt_us", 'i'},
                                           {"offset_us", 'i'}};
        // Step INT.  `tick`: the live session tick the intent applies at (a
        // reset: the tick whose frame delivered "Reset Level" to Level; a game
        // over: the tick Menu_Dead became active in; a pause edge: the frame
        // whose observed pause changed; an exit: the core's tick at the
        // request, a label - the exit takes effect at the server's removal);
        // `request`: the live tick a BMMO trigger asked at, -1 for a menu;
        // `arg`: the requester's / countdown sender's connection, or -1;
        // `kind` / `source`: intent_kind_name / intent_source_name.
        constexpr stat_field intent[] = {{"tick", 'i'}, {"request", 'i'}, {"life", 'i'}, {"kind", 's'},
                                         {"source", 's'}, {"arg", 'i'}};
        // `player`: the sender; `arg` mapped to that session's player id (-1:
        // none, or not a member; -2: the server console).  A session's
        // player ids are its members' connections, so a member's arg equals
        // the client record's.
        constexpr stat_field member_intent[] = {{"player", 'i'}, {"life", 'i'}, {"kind", 's'}, {"source", 's'},
                                                {"tick", 'i'}, {"request", 'i'}, {"arg", 'i'}};
        // `what`: level_restarted, restart_request, restart_request_failed,
        // vote, unvote, restart, countdown; players are the session's (-1:
        // not a member, -2: the server console); `detail`: the votes after
        // the change ("votes/needed"), a countdown's switches.
        constexpr stat_field room_intent[] = {{"player", 'i'}, {"what", 's'}, {"other", 'i'}, {"detail", 's'}};
        // Fork detection step FD1.  The client's two: `verdict` 0 confirmed /
        // 1 not; `why` world_check::why; `latched` the owners latched in the
        // airship zone at the step of T; `fold` world_check::terms_fold in
        // hex; `sent` 0 when held back (a resync pending, under 660 ticks);
        // the window's tallies since the previous sample: `rewinds`, the
        // `deepest` one's re-stepped ticks, `resyncs` asked.  A notice's
        // `folds` (opened only): the per-tick fold ring from `fold_first`,
        // 16 hex digits a tick (mechanisms half, balls half).
        constexpr stat_field world_report[] = {
            {"tick", 'i'}, {"epoch", 'i'}, {"verdict", 'i'}, {"why", 'i'}, {"rows", 'i'}, {"unkeyed", 'i'},
            {"dup", 'i'}, {"latched", 's'}, {"fold", 's'}, {"sent", 'i'}, {"rewinds", 'i'}, {"deepest", 'i'},
            {"resyncs", 'i'}};
        constexpr stat_field fork_notice[] = {
            {"episode", 'i'}, {"tick", 'i'}, {"action", 's'}, {"kinds", 'i'}, {"owners", 's'}, {"buckets", 'i'},
            {"tier", 's'}, {"rule", 's'}, {"tick2", 'i'}, {"outcome", 's'}, {"differing", 'i'}, {"worst", 's'},
            {"worst_m", 'f'}, {"own_m", 'f'}, {"fold_first", 'i'}, {"folds", 's'}};
        constexpr stat_field world_agree[] = {
            {"player", 'i'}, {"tick", 'i'}, {"epoch", 'i'}, {"result", 's'}, {"flags", 'i'}, {"why", 'i'},
            {"rows", 'i'}, {"unkeyed", 'i'}, {"dup", 'i'}, {"kinds", 'i'}, {"owners", 's'}};
        constexpr stat_field fork_open[] = {
            {"player", 'i'}, {"episode", 'i'}, {"tick", 'i'}, {"kinds", 'i'}, {"owners", 's'}, {"buckets", 'i'},
            {"rows", 'i'}, {"unkeyed", 'i'}, {"dup", 'i'}, {"last_equal", 'i'}, {"server_latched", 's'},
            {"client_latched", 's'}};
        constexpr stat_field fork_detail[] = {
            {"player", 'i'}, {"episode", 'i'}, {"tick", 'i'}, {"differing", 'i'}, {"worst", 's'}, {"worst_m", 'f'},
            {"own_m", 'f'}, {"near_m", 'f'}, {"presence", 's'}, {"same", 's'}, {"folds", 's'}, {"rewinds", 's'}};
        constexpr stat_field fork_decision[] = {
            {"player", 'i'}, {"episode", 'i'}, {"tick", 'i'}, {"tier", 's'}, {"rule", 's'}, {"would_heal", 'i'},
            {"gap_wait", 'i'}, {"final", 'i'}};
        constexpr stat_field fork_close[] = {
            {"player", 'i'}, {"episode", 'i'}, {"outcome", 's'}, {"first", 'i'}, {"last", 'i'}, {"samples", 'i'},
            {"forked_ticks", 'i'}, {"own_ticks", 'i'}};
        constexpr stat_field fork_blind[] = {{"player", 'i'}, {"cause", 's'}, {"first", 'i'}, {"ticks", 'i'}, {"ended", 'i'}};
        constexpr stat_field world_check_end[] = {
            {"members", 'i'}, {"samples", 'i'}, {"compared", 'i'}, {"differing", 'i'}, {"episodes", 'i'},
            {"leads", 'i'}, {"would_heals", 'i'}, {"blind_max_ticks", 'i'}, {"heals_in_place", 'i'},
            {"heals_reassign", 'i'}, {"heals_failed", 'i'}, {"heals_shared", 'i'}, {"kicks", 'i'}};
        // Step FD3b.  `kind`: in_place / reassign; `tick`: the runner's tick
        // the state was captured after (X; a re-assign's: its base - 1);
        // `wait`: the ticks from due to the capture (the stagger, k);
        // `count`: the member's heals in a row that did not hold, before it.
        constexpr stat_field fork_heal[] = {
            {"player", 'i'}, {"episode", 'i'}, {"kind", 's'}, {"x", 'i'}, {"due", 'i'}, {"wait", 'i'}, {"bytes", 'i'},
            {"coded", 'i'}, {"count", 'i'}};
        // `outcome`: healed / re_fork / heal_failed; `keys` the episode's keys
        // still differing at `tick`; `shared` per key "key same/others" (the
        // other members reporting the same term at that sample: the Q9 data);
        // `counted` 1 when the heal_failed counted toward the kick; `count`
        // after it.
        constexpr stat_field fork_verify[] = {
            {"player", 'i'}, {"episode", 'i'}, {"x", 'i'}, {"tick", 'i'}, {"outcome", 's'}, {"keys", 's'},
            {"shared", 's'}, {"counted", 'i'}, {"count", 'i'}, {"cause", 's'}};
        constexpr stat_field fork_kick[] = {
            {"player", 'i'}, {"episode", 'i'}, {"heals", 's'}, {"keys", 's'}, {"shared", 's'}, {"count", 'i'}};
        constexpr stat_field fork_reopen[] = {{"player", 'i'}, {"episode", 'i'}, {"tick", 'i'}, {"after", 'i'}};
        // `result`: applied / missed / dropped; `reason` the
        // session_world_report_msg::missed_name ("" applied); `depth` the
        // ticks re-stepped (now - x), `reach` the resync reach then.
        constexpr stat_field heal_apply[] = {
            {"episode", 'i'}, {"x", 'i'}, {"at", 'i'}, {"result", 's'}, {"reason", 's'}, {"depth", 'i'}, {"reach", 'i'}};
    }

#define BMMO_STAT_KIND(name, klass, side) \
    {#name, stat_class::klass, side, stat_fields::name, static_cast<uint8_t>(sizeof(stat_fields::name) / sizeof(stat_field))}
    constexpr stat_kind_info kStatKinds[] = {
        BMMO_STAT_KIND(server_config, logical, STAT_SERVER),
        BMMO_STAT_KIND(ready, logical, STAT_SERVER),
        BMMO_STAT_KIND(resync_state, logical, STAT_SERVER),
        BMMO_STAT_KIND(resync_cost, raw, STAT_SERVER),
        BMMO_STAT_KIND(resync_wire, raw, STAT_SERVER),
        BMMO_STAT_KIND(lead, logical, STAT_SERVER),
        BMMO_STAT_KIND(lateness, logical, STAT_SERVER),
        // The meter's decisions, resets, lead acks, patience and clock-skew
        // lines: their values follow the runner's clock sites (a capture
        // replay gives them again); the quorum summary is s1_quorum.
        BMMO_STAT_KIND(s1, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(step, raw, STAT_SERVER),
        BMMO_STAT_KIND(link, raw, STAT_SERVER),
        BMMO_STAT_KIND(telemetry, raw, STAT_SERVER),
        // Written on the runner's thread as the event is relayed
        // (on_event_accepted): its delay is a clock site's.
        BMMO_STAT_KIND(s5, clock_site, STAT_SERVER),
        // What a rewind was asked for and every counter of the window and the
        // status are logical; the base a rewind restored and so its depth and
        // the status's resim= follow a raw wall-clock gate (step LVR: a heavy
        // frame - steady_clock, no clock site - records its live tick light,
        // and a later rewind rebases to the whole record before it): those
        // are rewind_base and status_clock, which a run-to-run compare skips.
        // (Step K7G: a headless capture holds that gate's verdict, so a
        // replay gives rewind_base - and the asked anchor an input merge
        // takes from its base - again; two live runs can still differ.)
        BMMO_STAT_KIND(rewind, logical, STAT_CLIENT),
        BMMO_STAT_KIND(window, logical, STAT_CLIENT),
        BMMO_STAT_KIND(status, logical, STAT_CLIENT),
        // Also at each headless 5 s report, whose instant is the wall clock's.
        BMMO_STAT_KIND(status_clock, raw, STAT_CLIENT),
        BMMO_STAT_KIND(stall, logical, STAT_CLIENT),
        // At the tick the runner takes the command, which thread timing sets: raw.
        BMMO_STAT_KIND(resync_request, raw, STAT_SERVER),
        BMMO_STAT_KIND(ghost, logical, STAT_SERVER),
        BMMO_STAT_KIND(own_death, logical, STAT_CLIENT),
        BMMO_STAT_KIND(rewind_base, raw, STAT_CLIENT),
        BMMO_STAT_KIND(s1_quorum, raw, STAT_SERVER),
        // Two clock sites' difference, written at world ready on the runner.
        BMMO_STAT_KIND(boot, clock_site, STAT_SERVER),
        // Written on the runner (every network handler runs there, through
        // post_input, since K4b-iii) at the tick it simulates next: raw, since
        // a handler's tick follows when its message arrived.
        BMMO_STAT_KIND(leave, raw, STAT_SERVER),
        BMMO_STAT_KIND(session_end, raw, STAT_SERVER),
        BMMO_STAT_KIND(base_due, raw, STAT_SERVER),
        // Step INT.  The client's at the tick it names, live only (a replayed
        // tick writes none).  The server's two are written where the message
        // is handled, at the tick the runner simulates next (raw, as leave):
        // their `tick` field is the member's, which a recipe reads.
        BMMO_STAT_KIND(intent, logical, STAT_CLIENT),
        BMMO_STAT_KIND(member_intent, raw, STAT_SERVER),
        BMMO_STAT_KIND(room_intent, raw, STAT_SERVER),
        // Fork detection step FD1.  The client's at a retirement in the live
        // frame or at a notice's receipt, as its other message records; the
        // server's at the runner's tick of the compare, which follows the
        // report's arrival stamp (the fork detection design, 5.5).
        BMMO_STAT_KIND(world_report, logical, STAT_CLIENT),
        BMMO_STAT_KIND(fork_notice, logical, STAT_CLIENT),
        BMMO_STAT_KIND(world_agree, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(fork_open, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(fork_detail, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(fork_decision, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(fork_close, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(fork_blind, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(world_check_end, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(fork_heal, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(fork_verify, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(fork_kick, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(fork_reopen, clock_site, STAT_SERVER),
        BMMO_STAT_KIND(heal_apply, logical, STAT_CLIENT),
    };
#undef BMMO_STAT_KIND
    static_assert(sizeof(kStatKinds) / sizeof(kStatKinds[0]) == static_cast<size_t>(stat_kind::count),
                  "one table row per stat_kind, in its order");

    inline const stat_kind_info& stat_info(stat_kind kind) { return kStatKinds[static_cast<size_t>(kind)]; }

    // rewind `cause` (the record's code; the log line's reason text is built
    // only while a host's log is open, step DCL).  scripts/classify_rollbacks.py
    // CAUSES names these codes in this order: change both together.
    enum class rewind_cause : uint8_t {
        input = 0,          // a remote's relayed frame corrected (body: the first corrected ball)
        own_input = 1,      // our own frame the server substituted
        calibration = 2,
        forced = 3,         // the headless --force-rollback
        sector = 4,
        spawn_forget = 5,
        lifecycle = 6,      // a late lifecycle event (one, or a batch)
        own_move = 7,       // our own event the server applied elsewhere
        resync = 8,         // an exact resync's re-step from the server's state
    };
}

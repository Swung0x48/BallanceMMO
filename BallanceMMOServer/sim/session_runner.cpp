#include "session_runner.hpp"
#include <net/transport.hpp>
#include "late_tick.hpp"
#include "crash_report.hpp"

#include "CKAll.h"

#include <physics/physics_state.hpp>
#include <session/lifecycle.hpp>
#include <session/member_lives.hpp>
#include <message/session_resync_state_msg.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <ctime>
#include <system_error>

namespace bmmo::sim {
    using clock = std::chrono::steady_clock;

    namespace {
        // Step K4b: the stamp of the posts this thread makes (input_stamp).
        thread_local std::optional<clock::time_point> t_input_stamp;
        // Step K4b (the user's choice): the step rule's instants - a tick's
        // deadline, a member's patience - are honoured this late.  Before K4b
        // the runner woke up to ~2 ms past them (1 ms timer resolution, set
        // by GNS, and a whole-millisecond sleep) and took what had come in
        // meanwhile; the grace keeps that leniency as a rule instead of luck.
        constexpr auto kStepGrace = std::chrono::milliseconds(2);

        double ms_of(clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

        std::string lead_sector_text(const bmmo::session::lead_player& lead, uint32_t tick) {
            std::string text, late;
            for (const auto& [sender, margin]: lead.sector_margins) {
                const auto worst = margin.worst(tick);
                if (!worst) continue;
                const auto path = margin.worst(tick, true, false), event = margin.worst(tick, false, true);
                text += " sector[" + std::to_string(sender) + "]=" + std::to_string(*worst)
                    + "/" + (path ? std::to_string(*path) : "?") + "/" + (event ? std::to_string(*event) : "?");
                if (*worst <= 0) late += (late.empty() ? "" : ",") + std::to_string(sender);
            }
            return text + " sector-late=" + (late.empty() ? "none" : late);
        }

        // session_<id>_level<N>_<UTC yyyymmddhhmmss>.bmjs.  The same instant
        // (utc_ms, the clock's runner_journal_utc read) goes into the header:
        // file name and wall clock must agree, or a journal cannot be lined up
        // with a player's "it broke at 21:37".
        std::string journal_file_name(uint32_t session, int level, uint64_t utc_ms) {
            const std::time_t seconds = static_cast<std::time_t>(utc_ms / 1000);
            std::tm parts{};
#ifdef _WIN32
            gmtime_s(&parts, &seconds);
#else
            gmtime_r(&seconds, &parts);
#endif
            char stamp[16] = {};
            std::strftime(stamp, sizeof(stamp), "%Y%m%d%H%M%S", &parts);
            return "session_" + std::to_string(session) + "_level" + std::to_string(level)
                 + "_" + stamp + bmmo::session::kServerJournalExtension;
        }

        // The server's lifecycle_event as the journal stores it: a plain field
        // copy plus the player it belongs to (journal.hpp cannot include the
        // server's headers, so the conversion lives here).  `applied` is the
        // tick the world consumed it at, which is the one a replay has to feed
        // it back at; `e.tick` is the tick the world was handed in the event
        // (the applied tick too since protocol 9: the spawn impulse index
        // comes from it), and `origin` the tick the client stamped it for,
        // older when the event arrived late (journal v3).
        bmmo::session::journal_event to_journal_event(uint32_t player, const lifecycle_event& e, uint32_t applied,
                                                      uint32_t origin) {
            bmmo::session::journal_event out;
            out.tick = applied;
            out.event_tick = e.tick;
            out.origin_tick = origin;
            out.id = player;
            out.type = e.type;
            out.ball_type = e.ball_type;
            out.flags = e.flags;
            for (int k = 0; k < 3; ++k) out.position[k] = e.position[k];
            for (int k = 0; k < 9; ++k) out.rotation[k] = e.rotation[k];
            out.sector = e.sector;
            out.name = e.name;
            out.recipe = e.recipe;
            out.release = e.release;
            return out;
        }

        std::string fixed2(double value) {
            char text[32];
            std::snprintf(text, sizeof(text), "%.2f", value);
            return text;
        }

        // Step B2SW: BMMO_SESSION_STALL=TICK:MS[,TICK:MS...] (the harness's
        // server-side stall); a malformed entry is skipped.
        std::map<uint32_t, uint32_t> parse_session_stalls(const char* text) {
            std::map<uint32_t, uint32_t> out;
            if (!text) return out;
            const std::string spec = text;
            size_t from = 0;
            while (from < spec.size()) {
                const size_t comma = spec.find(',', from);
                const std::string item = spec.substr(from, comma == std::string::npos ? std::string::npos : comma - from);
                const size_t colon = item.find(':');
                if (colon != std::string::npos && colon > 0 && colon + 1 < item.size()) {
                    const unsigned long tick = std::strtoul(item.substr(0, colon).c_str(), nullptr, 10);
                    const unsigned long ms = std::strtoul(item.substr(colon + 1).c_str(), nullptr, 10);
                    if (ms > 0 && ms <= 10000) out[static_cast<uint32_t>(tick)] = static_cast<uint32_t>(ms);
                }
                if (comma == std::string::npos) break;
                from = comma + 1;
            }
            return out;
        }
    }

    session_runner::session_runner(runner_config config, session_callbacks callbacks)
        : config_(std::move(config)), callbacks_(std::move(callbacks)),
          clock_(config_.clock ? config_.clock : &bmmo::session::real_session_clock()) {
        debug_stalls_ = parse_session_stalls(std::getenv("BMMO_SESSION_STALL"));
        if (const char* jitter = std::getenv("BMMO_RUNNER_JITTER")) {
            unsigned long long seed = 0;
            unsigned max_us = 0;
            if (std::sscanf(jitter, "%llu:%u", &seed, &max_us) == 2 && max_us > 0) {
                jitter_state_ = seed * 0x9E3779B97F4A7C15ull + 1;
                jitter_max_us_ = max_us;
                log("debug: BMMO_RUNNER_JITTER sleeps up to " + std::to_string(max_us)
                    + " us before each command and step (seed " + std::to_string(seed) + "; a test knob, unset in deployments)");
            }
        }
        for (const auto& [tick, ms]: debug_stalls_)
            log("debug: BMMO_SESSION_STALL holds the step of tick " + std::to_string(tick) + " for " + std::to_string(ms)
                + " ms (a harness stall; unset in deployments)");
        // An exception nothing catches here ends the server: the reporter's
        // terminate handler names it (MSVC: per thread, crash_report.hpp).
        thread_ = std::thread([this] {
            install_thread_crash_reporter();
            run();
        });
    }

    session_runner::~session_runner() {
        {
            std::lock_guard lk(mutex_);
            stopping_ = true;
        }
        clock_->notify(bmmo::session::clock_site::runner_wait, wake_);
        if (thread_.joinable()) thread_.join();
    }

    void session_runner::log(const std::string& text) {
        s1_record(text);
        if (callbacks_.log) callbacks_.log(text);
    }

    void session_runner::s1_record(const std::string& text) {
        constexpr std::string_view session_tag = "[session ", s1_tag = "] S1 ";
        if (text.compare(0, session_tag.size(), session_tag) != 0 || !on_thread()) return;
        const size_t close = text.find(s1_tag);
        if (close == std::string::npos) return;
        const auto it = sessions_.find(static_cast<uint32_t>(std::strtoul(text.c_str() + session_tag.size(), nullptr, 10)));
        if (it == sessions_.end() || !it->second->world) return;
        const size_t body = close + s1_tag.size();
        const size_t space = text.find(' ', body);
        const std::string kind = text.substr(body, space == std::string::npos ? std::string::npos : space - body);
        // The quorum summary's quantiles and the arrival trace are raw clock
        // reads (s1_quorum); every other S1 line replays (s1).
        const bool raw = kind == "arrival" || text.compare(body, 12, "quorum tick=") == 0;
        it->second->journal.stat(it->second->world->tick_index(),
                                 raw ? bmmo::session::stat_kind::s1_quorum : bmmo::session::stat_kind::s1,
                                 {kind, std::string_view(text).substr(body)});
    }

    void session_runner::warn(const std::string& text) {
        if (callbacks_.warn) callbacks_.warn(text);
        else log(text);
    }

    session_runner::input_stamp::input_stamp(clock::time_point at) : outer_(t_input_stamp) { t_input_stamp = at; }
    session_runner::input_stamp::~input_stamp() { t_input_stamp = outer_; }

    void session_runner::post(std::function<void()> command) {
        // Step K4b-iii: from a handler the runner runs, the command belongs to
        // the input being applied - right after it, at its instant.
        if (on_thread()) {
            deferred_.push_back(std::move(command));
            return;
        }
        {
            std::lock_guard lk(mutex_);
            // Stamps never go backwards in the queue: a pass's timers are
            // stamped with its poll instant, at or after its arrivals.
            auto stamp = t_input_stamp ? *t_input_stamp : clock_->now(bmmo::session::clock_site::runner_post_unstamped);
            stamp = std::max(stamp, last_stamp_);
            last_stamp_ = stamp;
            commands_.push_back(stamped_command{stamp, std::move(command)});
            ++changes_;
        }
        clock_->notify(bmmo::session::clock_site::runner_wait, wake_);
    }

    void session_runner::jitter() {
        if (!jitter_max_us_) return;
        jitter_state_ ^= jitter_state_ << 13;
        jitter_state_ ^= jitter_state_ >> 7;
        jitter_state_ ^= jitter_state_ << 17;
        std::this_thread::sleep_for(std::chrono::microseconds(jitter_state_ % (jitter_max_us_ + 1)));
    }

    void session_runner::settle(clock::time_point at) {
        // A command stamped just after `at`: the runner gets to it once every
        // command and step up to `at` is done (one queued after a step
        // instant is what lets that step go).
        std::mutex done_mutex;
        std::condition_variable done_cv;
        bool done = false;
        {
            input_stamp stamp(at + std::chrono::microseconds(1));
            post([&] {
                {
                    std::lock_guard lk(done_mutex);
                    done = true;
                }
                done_cv.notify_all();
            });
        }
        std::unique_lock lk(done_mutex);
        done_cv.wait(lk, [&] { return done; });
    }

    void session_runner::run_deferred() {
        while (!deferred_.empty()) {
            auto batch = std::move(deferred_);
            deferred_.clear();
            for (auto& command: batch) command();
        }
    }

    void session_runner::mark(clock::time_point at) {
        {
            std::lock_guard lk(mutex_);
            mark_ = std::max(mark_, at);
            ++changes_;
        }
        clock_->notify(bmmo::session::clock_site::runner_wait, wake_);
    }

    void session_runner::publish_state(const session_state& s) {
        std::lock_guard lk(view_mutex_);
        auto& v = views_[s.id];
        v.next_tick = s.world ? s.world->tick_index() : 0;
        v.running = s.running;
        // Step M1 (J4): the largest removal tick of a leaving life.
        uint32_t horizon = 0;
        for (const auto& [player, leaving]: s.leaving) {
            (void) player;
            if (horizon == 0 || static_cast<int32_t>(leaving.remove_at - horizon) > 0) horizon = leaving.remove_at;
        }
        v.leaving_horizon = horizon;
    }

    uint32_t session_runner::leaving_horizon(uint32_t session) const {
        std::lock_guard lk(view_mutex_);
        auto it = views_.find(session);
        return it == views_.end() ? 0 : it->second.leaving_horizon;
    }

    uint32_t session_runner::current_tick(uint32_t session) const {
        std::lock_guard lk(view_mutex_);
        auto it = views_.find(session);
        return it == views_.end() ? 0 : it->second.next_tick;
    }

    bool session_runner::running(uint32_t session) const {
        std::lock_guard lk(view_mutex_);
        auto it = views_.find(session);
        return it != views_.end() && it->second.running;
    }

    uint32_t session_runner::reanchor_tick(uint32_t session, uint32_t lead, bool resync_state, const std::string& who, uint32_t* assigned_lead) const {
        return reanchor(session, lead, resync_state, who, assigned_lead, true);
    }

    uint32_t session_runner::reanchor_base(uint32_t session, uint32_t lead, bool resync_state, uint32_t* assigned_lead) const {
        return reanchor(session, lead, resync_state, "", assigned_lead, false);
    }

    uint32_t session_runner::reanchor(uint32_t session, uint32_t lead, bool resync_state, const std::string& who, uint32_t* assigned_lead,
                                      bool log) const {
        if (assigned_lead) *assigned_lead = lead;
        bmmo::sim::reanchor_parts p;
        uint32_t first_tick = 0, next_tick = 0;
        const uint32_t margin = bmmo::sim::reanchor_margin_ticks(resync_state);
        {
            std::lock_guard lk(view_mutex_);
            auto it = views_.find(session);
            if (it == views_.end()) return lead;
            const auto& v = it->second;
            if (!v.scheduled) return v.next_tick + lead;
            first_tick = v.first_tick;
            next_tick = v.next_tick;
            const auto now = v.clock_fault.nominal_time(on_thread() ? logical_ : clock_->now(bmmo::session::clock_site::runner_reanchor));
            p = bmmo::sim::reanchor_on_schedule_parts(v.schedule_start, v.first_tick, now, lead, v.next_tick, margin);
        }
        // Step DX9 (H3's harness item): the rule's parts in the server's log,
        // so a re-anchor's budget is read, not fitted from the journal - the
        // time from the schedule's start (negative before it: the first
        // start_base periods after the all-ready moment, RL1-e), the signed
        // schedule tick, the floor and the base.
        if (log && callbacks_.log) {
            char line[512];
            std::snprintf(line, sizeof(line),
                          "[session %u] re-anchor%s%s: %+.1f ms from the schedule start (%s it), signed schedule tick %lld "
                          "(first %u %+lld), lead %u -> %u, floor %u (next tick %u + margin %u), base %u (%s)",
                          session, who.empty() ? "" : " of ", who.c_str(), static_cast<double>(p.elapsed_us) / 1000.0,
                          p.elapsed_us < 0 ? "before" : "after", static_cast<long long>(p.schedule_tick), first_tick,
                          static_cast<long long>(p.schedule_tick - first_tick), lead, p.scheduled, p.floor, next_tick, margin,
                          p.base, p.floored() ? "the floor" : "the schedule");
            callbacks_.log(line);
        }
        if (assigned_lead) *assigned_lead = static_cast<uint32_t>(static_cast<int64_t>(p.base) - p.schedule_tick);
        return p.base;
    }

    // Both start paths (the last unready member left, the last member became
    // ready) start the deadline schedule here, so the cross-thread view's
    // copy of it (reanchor_tick) cannot be left out of either (step RL1b).
    void session_runner::start_ticking(session_state& s) {
        // Design 9.26: the first step (tick start_base) is due start_base
        // periods from now - where a world counting from 0 reached it - so
        // the members keep the wall-clock lead the base gives them.
        // FULL step SAXH: from the start instant the handshake fixed instead
        // of now (the members' frames are scheduled from the same instant).
        const auto now = s.start_scheduled ? s.start_origin : logical_;
        const auto schedule_start = now + std::chrono::duration_cast<clock::duration>(
                std::chrono::duration<double>(static_cast<double>(s.start_base) / bmmo::session::TICK_RATE));
        s.scheduler.start(schedule_start, s.world->tick_index(), s.input_delay);
        for (auto& [player, entry]: s.arrivals)
            entry.baseline.settled(entry.baseline.epoch(), now);
        s.running = true;
        // Step JNL: who started it, and from which tick (the log's "all N
        // players ready, ticking from T").
        s.journal.stat(s.world->tick_index(), bmmo::session::stat_kind::ready, {s.players.size(), s.world->tick_index()});
        {
            std::lock_guard lk(view_mutex_);
            auto& v = views_[s.id];
            v.start = now;
            v.first_tick = s.world->tick_index();
            v.schedule_start = schedule_start;
            v.scheduled = true;
        }
        publish_state(s);
    }

    size_t session_runner::session_count() const {
        std::lock_guard lk(view_mutex_);
        return views_.size();
    }

    std::string session_runner::journal_path(uint32_t session) const {
        std::lock_guard lk(view_mutex_);
        auto it = views_.find(session);
        return it == views_.end() ? std::string{} : it->second.journal;
    }

    // Opens this session's black box and writes its header.  Any failure is
    // logged once and the session runs on without a journal: the recorder must
    // never be able to break a simulation.
    void session_runner::open_journal(session_state& s, float spawn_impulse, uint64_t anchor_hash,
                                      uint64_t anchor_surfaces, uint32_t first_tick, uint64_t anchor_placement) {
        if (config_.journal_dir.empty()) return;
        const std::string prefix = "[session " + std::to_string(s.id) + "] journal: ";
        // Step IOX: with the I/O strand the directory is created and the file
        // opened by the writer, never on this (the runner) thread; a failure
        // there is logged once, from the next record (journal_writer's
        // report).  Without one (a sim-only build) both run here as before.
        bmmo::session::io_poster poster = config_.io_strand ? config_.io_strand() : bmmo::session::io_poster{};
        if (!poster) {
            std::error_code ec;
            std::filesystem::create_directories(config_.journal_dir, ec);
            if (ec) {
                warn(prefix + config_.journal_dir.string() + ": " + ec.message());
                return;
            }
        }
        bmmo::session::journal_header header;
        header.kind = bmmo::session::journal_kind::server;
        header.session = s.id;
        header.level = s.level;
        header.seed = config_.seed;
        header.spawn_impulse = spawn_impulse;
        header.input_delay = s.input_delay;
        header.checkpoint_ticks = config_.journal_checkpoint_ticks;
        header.first_tick = first_tick;
        header.anchor_hash = anchor_hash;
        header.anchor_surfaces = anchor_surfaces;
        header.build_id = bmmo::physics::build_id();
        header.world_options = s.world_options;
        header.anchor_placement = anchor_placement;   // journal v6 (sector placement step S5)
        header.mechanism_slots = s.mechanism_slots;   // journal v8 (world agreement step Q7)
        header.utc_ms = s.journal_utc_ms ? s.journal_utc_ms : clock_->utc_ms(bmmo::session::clock_site::runner_journal_utc);
        const auto path = config_.journal_dir / journal_file_name(s.id, s.level, header.utc_ms);
        s.journal_start = logical_;
        std::string error;
        s.journal.set_compressed(true);   // a zstd stream (session/zstd_stream.hpp)
        s.journal.set_stats(true);        // step JNL: the typed records
        if (!s.journal.open(path, header, config_.journal_max_bytes, error, std::move(poster),
                            bmmo::session::kJournalMaxQueued, config_.journal_flush, {},
                            [this, prefix](const std::string& text) { warn(prefix + text); })) {
            warn(prefix + error);
            return;
        }
        // Step JNL: the switches the criteria read (the log's "Physics
        // sessions enabled (..., patience P, lead adjust L, ...)").
        s.journal.stat(first_tick, bmmo::session::stat_kind::server_config,
                       {config_.lead_adjust ? 1 : 0, config_.patience ? 1 : 0});
        {
            std::lock_guard lk(view_mutex_);
            views_[s.id].journal = path.string();
        }
        log(prefix + path.string());
    }

    void session_runner::create_session(uint32_t session, int level,
                                        const std::vector<std::pair<uint32_t, uint8_t>>& players,
                                        uint32_t input_delay, uint32_t start_base, float spawn_impulse,
                                        const std::string& note, std::vector<std::string> names,
                                        uint32_t sector_lead, uint32_t world_option_bits, uint8_t mechanism_slots,
                                        std::filesystem::path map_file, uint64_t journal_utc_ms) {
        post([this, session, level, players, input_delay, start_base, spawn_impulse, note,
              names = std::move(names), sector_lead, world_option_bits, mechanism_slots, map_file = std::move(map_file),
              journal_utc_ms] {
            auto& s = sessions_[session];
            s = std::make_unique<session_state>();
            s->id = session;
            s->journal_utc_ms = journal_utc_ms;
            s->level = level;
            s->input_delay = input_delay ? input_delay : config_.input_delay;
            s->sector_lead = sector_lead;
            s->world_options = world_option_bits;
            s->mechanism_slots = (world_option_bits & bmmo::session::WORLD_PLAYER_MECHANISMS) ? mechanism_slots : 0;
            {
                // Fork detection step FD1: the world check's records go into
                // this session's journal at the tick it simulates next, its
                // notices and lines to the server.
                session_state* st = s.get();
                world_watch::sink sink;
                sink.record = [st](bmmo::session::stat_kind kind, std::initializer_list<bmmo::session::journal_value> v) {
                    if (st->world && st->journal.is_open() && !st->journal.capped()) st->journal.stat(st->world->tick_index(), kind, v);
                };
                sink.rows = [st](uint32_t tick, uint8_t flags, const std::vector<bmmo::session::body_state>& rows, uint32_t member) {
                    if (st->journal.is_open() && !st->journal.capped()) st->journal.checkpoint(tick, flags, rows, member);
                };
                sink.out = [this, session](const world_watch::notice& n) {
                    if (callbacks_.on_world_fork) callbacks_.on_world_fork(session, n);
                    else if (!n.line.empty()) log("[session " + std::to_string(session) + "] world check: " + n.line);
                };
                sink.reassign = [this, session](uint32_t player, uint32_t episode, uint32_t last_full, bool guard) {
                    return callbacks_.on_fork_reassign ? callbacks_.on_fork_reassign(session, player, episode, last_full, guard) : 0u;
                };
                sink.calm = [st](uint32_t player) {
                    if (!st->world) return 0;
                    return !st->world->player_physicalized(player) ? 1 : st->world->player_finished(player) ? 2 : 0;
                };
                s->watch.set_sink(std::move(sink));
                s->watch.set_heal(config_.fork_heal);   // step FD3b: fork_heal with snapshots off
            }
            {
                std::lock_guard lk(view_mutex_);
                views_[session] = view{};
            }
            world_options options;
            options.game_root = config_.game_root;
            options.level = level;
            options.map_file = map_file;   // step CMAP
            options.seed = config_.seed;
            options.trace = config_.trace;
            options.spawn_impulse = spawn_impulse;
            options.trafo_inputs = (world_option_bits & bmmo::session::WORLD_TRAFO_INPUTS) != 0;
            // Protocol 12 (sector placement design 2.4, step S5).
            options.placement_clones = (world_option_bits & bmmo::session::WORLD_PLACEMENT_CLONES) != 0;
            // Step G2 (world-agreement-gaps-design.md §2.4): the proximity
            // union's rules (always, since step UOFF: the server sets
            // WORLD_PROXIMITY_UNION in every session); place_probes() runs
            // first in every step.  Step Q7 (§2.10): the units copied K
            // times at the anchor (K is 0 without WORLD_PLAYER_MECHANISMS).
            options.mechanism_slots = s->mechanism_slots;
            // Step RK3: the Level 1 tutorial's exit at frame 10 (physics_world::tick).
            options.session_clock = (world_option_bits & bmmo::session::WORLD_SESSION_CLOCK) != 0;
            options.trafo_seed_join_order = (world_option_bits & bmmo::session::WORLD_TRAFO_SEED_JOIN_ORDER) != 0;
            options.log = [this, session](const std::string& text) {
                log("[session " + std::to_string(session) + "] " + text);
            };
            options.warn = [this, session](const std::string& text) {
                warn("[session " + std::to_string(session) + "] " + text);
            };
            options.progress = [this, session](bmmo::session::boot_phase phase) {
                if (callbacks_.on_boot_progress) callbacks_.on_boot_progress(session, phase);
            };
            std::string error;
            log("[session " + std::to_string(session) + "] booting level " + std::to_string(level) + " from "
                + config_.game_root.string() + (map_file.empty() ? std::string() : " with the custom map " + map_file.string()));
            s->world = physics_world::create(options, error);
            world_ready_info info;
            info.session = session;
            if (!s->world) {
                s->failed = true;
                info.error = error;
                warn("[session " + std::to_string(session) + "] world boot failed: " + error);
                // A session that never reached the anchor is exactly when the
                // box is wanted: the header (anchor fields 0), who was in the
                // room and why it died, then close.
                open_journal(*s, spawn_impulse, 0, 0, 0);
                if (!note.empty()) s->journal.note(0, "start: " + note);
                s->journal.note(0, "boot failed: " + error);
                s->journal.close();
                if (callbacks_.on_world_ready) callbacks_.on_world_ready(info);
                return;
            }
            // Design 9.25 phase alignment: the world's first simulated tick is
            // the members' start base, not 0.  Set before anything reads
            // tick_index() - the journal header's first_tick, the PLAYER
            // records, the input buffers and the cross-thread view all take
            // their number from here, so a journal still says where its first
            // TICK record is and replays without a hole.
            if (start_base != 0) s->world->set_tick_index(start_base);
            s->start_base = start_base;
            const uint32_t first_tick = s->world->tick_index();
            open_journal(*s, spawn_impulse, s->world->anchor_hash(), s->world->anchor_surfaces(), first_tick,
                         s->world->anchor_placement());
            if (!note.empty()) s->journal.note(first_tick, "start: " + note);
            // An explicit signal for a reader that only has the file: the world
            // is at its anchor and its first step is numbered `first_tick`.
            s->journal.note(first_tick, "start base " + std::to_string(first_tick)
                    + ": the world's first simulated tick (design 9.25 phase alignment)");
            for (size_t i = 0; i < players.size(); ++i) {
                const auto [player, join_order] = players[i];
                std::string add_error;
                if (!s->world->add_player(player, join_order, add_error, 1)) {
                    warn("[session " + std::to_string(session) + "] add_player failed: " + add_error);
                    if (s->world->trafo_failed()) {
                        // Fail closed (trafo-replication design 2.4): a set
                        // that fails its invariants ends the session.
                        s->failed = true;
                        info.error = add_error;
                        s->journal.note(first_tick, "end: " + add_error);
                        s->journal.close();
                        if (callbacks_.on_world_ready) callbacks_.on_world_ready(info);
                        return;
                    }
                    continue;
                }
                s->players.insert(player);
                s->join_orders[player] = join_order;
                s->lives[player] = 1;   // step M1: a member present at the start is in its first life
                s->inputs[player].reset(first_tick);
                s->arrivals.try_emplace(player);
                s->journal.player(first_tick, player, join_order, true,
                                  i < names.size() ? names[i] : std::string{});
            }
            s->cadence.interval = config_.snapshot_interval;
            s->cadence.full_interval = config_.full_snapshot_interval;
            publish_state(*s);
            info.ok = true;
            info.anchor_hash = s->world->anchor_hash();
            info.anchor_surfaces = s->world->anchor_surfaces();
            info.anchor_placement = s->world->anchor_placement();
            info.anchor_probes = s->world->probe_signature();   // step G3
            info.ball_rows = s->world->ball_rows();
            info.trafo_points = s->world->trafo_points();
            {
                const VxMatrix& spawn = s->world->spawn_matrix();
                VxQuaternion rotation;
                rotation.FromMatrix(spawn);
                for (int k = 0; k < 3; ++k) info.spawn_position[k] = spawn[3][k];
                info.spawn_rotation[0] = rotation.x;
                info.spawn_rotation[1] = rotation.y;
                info.spawn_rotation[2] = rotation.z;
                info.spawn_rotation[3] = rotation.w;
            }
            info.resetpoints = s->world->resetpoints();
            info.ready_at = clock_->now(bmmo::session::clock_site::runner_world_ready);
            if (callbacks_.on_world_ready) callbacks_.on_world_ready(info);
        });
    }

    void session_runner::destroy_session(uint32_t session, const std::string& reason) {
        post([this, session, reason] {
            if (auto it = sessions_.find(session); it != sessions_.end()) {
                auto& s = *it->second;
                if (config_.patience && s.running && s.world)
                    report_patience(s, s.world->tick_index(), "session end");
                if (s.world) {   // step G2
                    const auto& u = s.world->proximity();
                    const std::string text = "proximity union: skipped " + std::to_string(u.skipped()) + ", relatched "
                        + std::to_string(u.relatched()) + ", candidate set drift " + std::to_string(s.probe_set_drift);
                    log("[session " + std::to_string(s.id) + "] " + text);
                    log("[session " + std::to_string(s.id) + "] " + u.lookup_line());
                    s.journal.note(s.world->tick_index(), text);
                }
                if (s.world) {   // step M1 (J2): the slot fallbacks, 0 by the server's join orders
                    const std::string text = "member lives: join orders taken in the world "
                        + std::to_string(s.world->join_orders_taken());
                    log("[session " + std::to_string(s.id) + "] " + text);
                    s.journal.note(s.world->tick_index(), text);
                }
                if (s.world) s.watch.end(s.world->tick_index());   // step FD1: open episodes close `ended`, the counters
                s.journal.note(s.world ? s.world->tick_index() : 0,
                               "end: " + (reason.empty() ? std::string("session destroyed") : reason));
                if (s.journal.asynchronous())   // step SIO: the writer queue's high-water mark
                    log("[session " + std::to_string(s.id) + "] journal writer queue peak "
                        + std::to_string(s.journal.peak_queued()) + " bytes");
                s.journal.close();
            }
            sessions_.erase(session);
            std::lock_guard lk(view_mutex_);
            views_.erase(session);
        });
    }

    void session_runner::add_player(uint32_t session, uint32_t player, uint8_t join_order, uint16_t life,
                                    const std::string& name) {
        post([this, session, player, join_order, life, name] {
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) return;
            auto& s = *it->second;
            // Step M1 (J-f): back before its old life was taken out.  The old
            // life keeps every event it has queued (they were relayed, every
            // member applies them); this add runs right after its removal,
            // so the new life's J is the old life's R.
            if (const auto l = s.leaving.find(player); l != s.leaving.end()) {
                l->second.rejoin = true;
                l->second.rejoin_order = join_order;
                l->second.rejoin_life = life;
                l->second.rejoin_name = name;
                log("[session " + std::to_string(session) + "] player " + std::to_string(player) + " rejoined (life "
                    + std::to_string(life) + ", join order " + std::to_string(join_order)
                    + ") while its old life is leaving: added at its removal, tick " + std::to_string(l->second.remove_at));
                s.journal.note(s.world->tick_index(), "rejoin: p" + std::to_string(player) + " life " + std::to_string(life)
                               + " waits for its old life's removal at tick " + std::to_string(l->second.remove_at));
                return;
            }
            add_now(s, player, join_order, life, name);
        });
    }

    void session_runner::add_now(session_state& s, uint32_t player, uint8_t join_order, uint16_t life,
                                 const std::string& name) {
        member_change change;
        change.session = s.id;
        change.player = player;
        change.life = life;
        change.join_order = join_order;
        change.tick = s.world->tick_index();
        std::string error;
        if (!s.world->add_player(player, join_order, error, life)) {
            warn("[session " + std::to_string(s.id) + "] add_player failed: " + error);
            change.in_world = false;
            if (s.world->trafo_failed()) {
                s.failed = true;
                s.running = false;
                s.journal.note(s.world->tick_index(), "end: " + error);
                if (callbacks_.on_failed) callbacks_.on_failed(s.id, error);
            }
            // Step M1: the member gets SessionEnd, not a SessionStart for a
            // world with no slot for it.
            if (!s.failed && callbacks_.on_player_add_failed) callbacks_.on_player_add_failed(change, error);
            return;
        }
        s.players.insert(player);
        s.join_orders[player] = join_order;
        s.lives[player] = life;
        s.inputs[player].reset(s.world->tick_index());
        s.arrivals.try_emplace(player);
        s.cadence.force_full();
        s.journal.player(s.world->tick_index(), player, join_order, true, name, life);
        if (callbacks_.on_player_added) callbacks_.on_player_added(change);
    }

    void session_runner::finish_leave(session_state& s, uint32_t player, uint32_t tick) {
        // Step M1: what on_player_removed reports, read before the entries
        // go; and a rejoin that waited for this removal (J-f).
        member_change removed;
        removed.session = s.id;
        removed.player = player;
        removed.tick = tick;
        const auto held = s.join_orders.find(player);
        removed.in_world = held != s.join_orders.end();
        removed.join_order = removed.in_world ? held->second : 0;
        if (const auto l = s.lives.find(player); l != s.lives.end()) removed.life = l->second;
        session_state::leaving_player rejoin;
        if (const auto l = s.leaving.find(player); l != s.leaving.end() && l->second.rejoin) rejoin = l->second;
        // Join order is the world's business at add time only; a removal
        // needs the player id alone.
        s.journal.player(tick, player, 0, false, {});
        if (s.world) s.world->remove_player(player);
        s.join_orders.erase(player);
        s.last_physicalize_tick.erase(player);
        s.last_frames.erase(player);
        s.stall_released.erase(player);
        s.leaving.erase(player);
        // Its Trafo events stay (trafo-replication design 2.4): they act on
        // the player's piece set, which outlives its slot, and every member
        // was relayed them - a rejoin before the old self's removal must not
        // drop the final resets the others apply.
        s.events.erase(std::remove_if(s.events.begin(), s.events.end(),
                [player](const pending_event& e) {
                    return e.player == player && e.event.type != bmmo::session::event_type::Trafo;
                }), s.events.end());
        s.cadence.force_full();
        if (removed.in_world && callbacks_.on_player_removed) callbacks_.on_player_removed(removed);
        if (rejoin.rejoin && s.world) add_now(s, player, rejoin.rejoin_order, rejoin.rejoin_life, rejoin.rejoin_name);
    }

    void session_runner::remove_player(uint32_t session, uint32_t player) {
        post([this, session, player] {
            auto it = sessions_.find(session);
            if (it == sessions_.end()) return;
            auto& s = *it->second;
            if (s.world) s.watch.leave(player, s.world->tick_index());   // step FD1: its episode closes `ended`
            // Step M1: a player the world does not hold - its add failed, or
            // it rejoined while its old life was leaving and left again
            // before that add ran.  The waiting add is dropped (its join
            // order released by on_player_removed, in_world false); nothing
            // of it is in the world, so nothing is relayed or queued.
            if (!s.players.count(player)) {
                if (const auto l = s.leaving.find(player); l != s.leaving.end() && l->second.rejoin) {
                    member_change dropped;
                    dropped.session = s.id;
                    dropped.player = player;
                    dropped.life = l->second.rejoin_life;
                    dropped.join_order = l->second.rejoin_order;
                    dropped.tick = s.world ? s.world->tick_index() : 0;
                    dropped.in_world = false;
                    l->second.rejoin = false;
                    log("[session " + std::to_string(s.id) + "] player " + std::to_string(player) + " left again before"
                        " its rejoin (life " + std::to_string(dropped.life) + ") was added: the rejoin is dropped");
                    if (callbacks_.on_player_removed) callbacks_.on_player_removed(dropped);
                }
                s.ready.erase(player);
                s.inputs.erase(player);
                s.resync_requests.erase(player);   // protocol 34: its state slot goes with it
                s.resync_sent.erase(player);
                s.arrivals.erase(player);
                return;
            }
            // Its last patience counts, before the entry goes.
            if (config_.patience && s.running && s.world && s.inputs.count(player))
                report_patience(s, s.world->tick_index(), "player left", &player);
            // Late-player design 3.2: the others still mirror the leaver's
            // ball, so an Unphysicalize goes to them on its behalf - from
            // here, at the runner's own next tick, where the tick is exact,
            // instead of stamped from the network thread's view of it.
            //
            // Its events accepted and relayed but not applied yet (a birth or
            // a Sector stamped ahead) are applied by every receiver at their
            // applied ticks, and the Unphysicalize after them, so the server
            // keeps the player in its world until the tick after the last of
            // them and applies them too (review of step 16): dropped here, the
            // others would make a ball the server never has, or start a
            // sector the server never runs, and the sector union would break.
            // The Unphysicalize then goes through the queue like any event and
            // is an EVENT record; out at once (nothing queued, the usual case)
            // the world drops the ball with the player, and the journal's
            // PLAYER record is what a replay removes it by, so it is a note.
            if (s.world) {
                bmmo::session::lifecycle_acceptance::leaver_event gone;
                const uint32_t next = s.world->tick_index();
                const bool has_ball = s.acceptance.leaver_unphysicalize(player, next, gone);
                // Trafo-replication design 2.2 "Leavers": with the trafo as
                // an input the leaver always gets its three final resets
                // queued below, so its Unphysicalize is queued as it is when
                // other events are (and applied before them).
                const bool queued = s.trafo_on() || std::any_of(s.events.begin(), s.events.end(),
                        [player](const pending_event& e) { return e.player == player; });
                // Step M1 (J-e): every leave with a ball goes through the
                // queue, so the server applies the Unphysicalize at `next`
                // inside the events loop, in the leaver's rank, as every
                // client does, and takes the player out at next + 1.
                if (has_ball) {
                    lifecycle_event death;
                    death.type = bmmo::session::event_type::Unphysicalize;
                    death.tick = gone.applied;
                    pending_event pe{player, gone.origin, gone.applied, std::move(death), logical_};
                    auto pos = std::upper_bound(s.events.begin(), s.events.end(), gone.applied,
                        [](uint32_t t, const pending_event& e) { return static_cast<int32_t>(t - e.applied) < 0; });
                    s.events.insert(pos, std::move(pe));
                    log("[session " + std::to_string(s.id) + "] player " + std::to_string(player)
                        + " left with a ball: Unphysicalize relayed for tick " + std::to_string(gone.applied)
                        + " (next tick " + std::to_string(next) + ")");
                    s.journal.note(next, "leaver: p" + std::to_string(player) + " Unphysicalize relayed for tick "
                                   + std::to_string(gone.applied));
                    if (callbacks_.on_event_accepted) {
                        accepted_event a;
                        a.session = s.id;
                        a.player = player;
                        a.origin = gone.origin;
                        a.applied = gone.applied;
                        a.type = bmmo::session::event_type::Unphysicalize;
                        a.intake = logical_;
                        a.life = life_of(s, player);
                        callbacks_.on_event_accepted(a);
                    }
                }
                if (s.trafo_on()) {
                    // After the Unphysicalize: F counts every queued event of
                    // the player, an explosion accepted at E > next included.
                    // Every live type set is reset at >= its explosion + 1,
                    // the quiet ones at F; all three TRAFO_FINAL (no more
                    // inputs for this set: every world retires it).
                    const uint32_t F = bmmo::session::lifecycle_leaver_removal_tick(s.events, player, next);
                    const float none[3] = {};
                    // Step TRL: the leaving life's set (a rejoin, added at
                    // this life's removal, is another life with its own).
                    for (const auto& d: s.trafo.leaver(player, life_of(s, player), F))
                        queue_trafo(s, d, none, logical_, 0, "leaver");
                }
                if (bmmo::session::leaver_stays(has_ball, queued)) {
                    auto& leaving = s.leaving[player];
                    leaving.remove_at = bmmo::session::lifecycle_leaver_removal_tick(s.events, player, next);
                    if (const auto f = s.last_frames.find(player); f != s.last_frames.end()) leaving.frame = f->second;
                    log("[session " + std::to_string(s.id) + "] player " + std::to_string(player)
                        + " left with events queued: it stays in the world until tick "
                        + std::to_string(leaving.remove_at) + " (next tick " + std::to_string(next) + ")");
                    s.journal.note(next, "leaver: p" + std::to_string(player) + " stays in the world until tick "
                                   + std::to_string(leaving.remove_at) + " for its queued events");
                }
            }
            s.acceptance.forget(player);
            if (!s.leaving.count(player)) finish_leave(s, player, s.world ? s.world->tick_index() : 0);
            s.players.erase(player);
            s.ready.erase(player);
            s.inputs.erase(player);
            s.resync_requests.erase(player);   // protocol 34: its state slot goes with it
            s.resync_sent.erase(player);
            s.arrivals.erase(player);
            s.lateness.erase(player);
            s.patience.erase(player);
            bmmo::session::lead_sector_forget(s.leads, player);
            s.leads.erase(player);
            s.acked.erase(player);
            s.own_paths.erase(player);
            s.waits.erase(player);
            s.waits_journalled.erase(player);
            s.bodiless.forget(player);
            publish_state(s);   // step M1: the leaving horizon (J4)
            // A session waiting for readiness may now be complete.
            if (!s.running && !s.failed && s.world && !s.players.empty()
                    && (!config_.scheduled_start || s.start_scheduled)
                    && std::includes(s.ready.begin(), s.ready.end(), s.players.begin(), s.players.end())) {
                start_ticking(s);
                log_patience_on(s);
            }
        });
    }

    void session_runner::player_ready(uint32_t session, uint32_t player, uint32_t first_tick, uint32_t assigned_lead) {
        post([this, session, player, first_tick, assigned_lead] {
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) return;
            auto& s = *it->second;
            if (!s.players.count(player)) return;
            s.watch.ready(player, first_tick, s.world->tick_index());   // step FD1: the epoch its reports carry
            auto& arrivals = s.arrivals[player];
            const bool keep_absolute = s.ready.count(player) && shared_absolute(s);
            const int lead = static_cast<int>(assigned_lead) - s.lateness[player].meter.offset();
            if (s.ready.count(player)) arrivals.baseline.rebase(lead - arrivals.lead);
            arrivals.lead = lead;
            s.ready.insert(player);
            arrivals.ring = {};
            arrivals.waived = false;
            arrivals.sampled = false;
            arrivals.baseline.assigned(first_tick, !s.running, s.world->tick_index());
            // A resync or a late join re-anchors a buffer that may already hold
            // frames: reset() keeps everything at or after first_tick and
            // refuses to move the cursor backwards, so the batch the client
            // sent right after it was told the base survives the re-anchor.
            // A lead reset's range still ahead (lead_adjust) is cut back to
            // the new base: the client on it knows nothing of the range.
            auto& buffer = s.inputs[player];
            const uint32_t hold_until_before = buffer.hold_until();
            buffer.reset(first_tick);
            const uint32_t hold_until_after = buffer.hold_until();
            auto& lateness = s.lateness[player];
            {
                const auto& m = lateness.meter;
                std::string text = "[session " + std::to_string(s.id) + "] S1 reset player=" + std::to_string(player)
                    + " tick=" + std::to_string(s.world->tick_index()) + " base=" + std::to_string(first_tick)
                    + " offset=" + std::to_string(m.offset()) + " samples=" + std::to_string(m.samples_total())
                    + " streak=" + std::to_string(m.raise_streak()) + "/" + std::to_string(m.lower_streak());
                if (m.state() == bmmo::session::lateness_state::pending)
                    text += std::string(" dropped=")
                          + (m.pending_action() == bmmo::session::lateness_action::raise ? "would-raise" : "would-lower")
                          + " k=" + std::to_string(m.pending_k());
                if (const auto l = s.leads.find(player); l != s.leads.end() && l->second.outstanding)
                    text += " lead-dropped=" + std::to_string(l->second.id);
                if (hold_until_after != hold_until_before)
                    text += " hold-released=[" + std::to_string(hold_until_after) + "," + std::to_string(hold_until_before) + ")";
                log(text);
            }
            lateness.meter.reset(first_tick, keep_absolute);
            // The decision sent under the old base goes with it (design 2.8:
            // the client drops it by its epoch), and so does the newest tick
            // of the old numbering.  The caps and the assigned lead stay.
            bmmo::session::lead_sector_forget(s.leads, player);
            if (auto l = s.leads.find(player); l != s.leads.end()) l->second.reassigned();
            // Measured anew, waived anew (design 2.8): an episode of the old
            // assignment ends, and its cut ticks lie below the new base where
            // nothing will come for them.  The counters stay.
            if (auto p = s.patience.find(player); p != s.patience.end()) {
                p->second.waiver.reassigned();
                p->second.cut.clear();
            }
            if (s.running) return;
            // FULL step SAXH: with a scheduled start, ready is not enough -
            // start_at names the instant once the handshake is through.
            if (config_.scheduled_start && !s.start_scheduled) return;
            if (std::includes(s.ready.begin(), s.ready.end(), s.players.begin(), s.players.end())) {
                start_ticking(s);
                log("[session " + std::to_string(session) + "] all " + std::to_string(s.players.size())
                    + " players ready, ticking from " + std::to_string(s.world->tick_index()));
                log_patience_on(s);
            }
            wake_.notify_all();
        });
    }

    void session_runner::player_start_settled(uint32_t session, uint32_t player, uint32_t epoch) {
        post([this, session, player, epoch] {
            const auto s = sessions_.find(session);
            if (s == sessions_.end()) return;
            const auto p = s->second->arrivals.find(player);
            if (p == s->second->arrivals.end() || !s->second->running) return;
            p->second.baseline.settled(epoch, logical_);
        });
    }

    void session_runner::start_at(uint32_t session, std::chrono::steady_clock::time_point origin) {
        post([this, session, origin] {
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) return;
            auto& s = *it->second;
            if (s.failed) return;
            if (s.running) {
                // A start committed after the schedule started (a member
                // reported an earlier start late): the schedule keeps its
                // origin; the members catch up among themselves.
                log("[session " + std::to_string(session) + "] start instant "
                    + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(origin - s.start_origin).count())
                    + " ms from the one the schedule started at: ignored (already ticking)");
                return;
            }
            s.start_scheduled = true;
            s.start_origin = origin;
            const auto ahead = std::chrono::duration_cast<std::chrono::milliseconds>(origin - logical_).count();
            if (s.players.empty()
                    || !std::includes(s.ready.begin(), s.ready.end(), s.players.begin(), s.players.end())) {
                log("[session " + std::to_string(session) + "] start instant set (" + std::to_string(ahead)
                    + " ms ahead); waiting for every player to be ready");
                return;
            }
            start_ticking(s);
            // ("players ready, ticking from": the harness's join cue reads it.)
            log("[session " + std::to_string(session) + "] all " + std::to_string(s.players.size())
                + " players ready, ticking from " + std::to_string(s.world->tick_index())
                + " at the start handshake's scheduled instant (" + std::to_string(ahead) + " ms ahead)");
            log_patience_on(s);
            wake_.notify_all();
        });
    }

    void session_runner::set_player_lead(uint32_t session, uint32_t player, uint32_t caps, uint32_t assigned_lead) {
        post([this, session, player, caps, assigned_lead] {
            auto it = sessions_.find(session);
            if (it == sessions_.end()) return;
            auto& lead = it->second->leads[player];
            lead.cap_lead = (caps & bmmo::session::CAP_LEAD) != 0;
            // Resync step B2: a client that applies the resync state is a
            // session core with the rollback on, which rewinds a late remote
            // Sector (step B1); its raises are bounded by its reach.
            lead.rewinds_sectors = (caps & bmmo::session::CAP_RESYNC_STATE) != 0;
            lead.assigned_lead = assigned_lead;
        });
    }

    void session_runner::world_check_member(uint32_t session, uint32_t player, uint32_t caps, const std::string& name) {
        post([this, session, player, caps, name] {
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) return;
            it->second->watch.member(player, caps, name, it->second->world->tick_index());
        });
    }

    void session_runner::world_report(uint32_t session, world_report_in report) {
        post([this, session, report = std::move(report)]() mutable {
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) return;
            it->second->watch.report(std::move(report), it->second->world->tick_index());
        });
    }

    void session_runner::set_player_rtt(uint32_t session, uint32_t player, uint32_t rtt_ms) {
        post([this, session, player, rtt_ms] {
            auto it = sessions_.find(session);
            if (it == sessions_.end()) return;
            auto lead = it->second->leads.find(player);
            if (lead == it->second->leads.end()) return;
            lead->second.rtt_ms = rtt_ms;
            lead->second.have_rtt = true;
        });
    }

    void session_runner::acknowledge_lead(uint32_t session, uint32_t player, uint32_t id, int applied) {
        post([this, session, player, id, applied] {
            auto it = sessions_.find(session);
            if (it == sessions_.end()) return;
            auto& s = *it->second;
            auto lead = s.leads.find(player);
            auto meter = s.lateness.find(player);
            if (lead == s.leads.end() || meter == s.lateness.end()) return;
            const uint32_t effective = lead->second.effective;
            const uint32_t tick = s.world ? s.world->tick_index() : 0;
            const std::string prefix = "[session " + std::to_string(s.id) + "] S1 lead-ack player=" + std::to_string(player)
                + " id=" + std::to_string(id) + " applied=" + std::to_string(applied) + " tick=" + std::to_string(tick);
            int counted = 0;
            if (!bmmo::session::lead_acknowledge(lead->second, meter->second.meter, id, applied, &counted)) {
                log(prefix + ": not the outstanding decision, ignored");
                return;
            }
            bmmo::session::lead_sector_forget(s.leads, player);
            const auto& m = meter->second.meter;
            log(prefix + (counted != applied ? " counted=" + std::to_string(counted) : std::string())
                + " effective=" + std::to_string(effective) + " offset=" + std::to_string(m.offset())
                + " cooldown-until=" + std::to_string(m.cooldown_until()) + (m.at_cap() ? " at-cap" : ""));
            if (s.journal.is_open() && !s.journal.capped())
                s.journal.note(tick, "lead ack: p" + std::to_string(player) + " id " + std::to_string(id)
                               + " applied " + std::to_string(counted) + ", offset " + std::to_string(m.offset()));
        });
    }

    void session_runner::submit_input(uint32_t session, uint32_t player, uint32_t first_tick,
                                      std::vector<bmmo::session::input_frame> frames, clock::time_point arrival) {
        post([this, session, player, first_tick, arrival, frames = std::move(frames)] {
            const auto seen = logical_;
            auto it = sessions_.find(session);
            if (it == sessions_.end()) return;
            auto& s = *it->second;
            auto buffer = s.inputs.find(player);
            if (buffer == s.inputs.end()) return;
            // The lookahead the buffer judges this datagram by is the one
            // before it is stored.
            const uint32_t cursor = buffer->second.next_tick();
            auto& observed = s.arrivals.at(player);
            bool sampled = false;
            for (size_t i = 0; i < frames.size(); ++i) {
                const uint32_t t = first_tick + static_cast<uint32_t>(i);
                if (t >= cursor + bmmo::session::input_buffer::kMaxLookahead) continue;
                const bool newest = i + 1 == frames.size()
                    && (!observed.sampled || static_cast<int32_t>(t - observed.newest) > 0);
                if (!observed.ring.record(t, arrival, seen, newest)) continue;
                if (newest) { observed.sampled = true; observed.newest = t; }
                if (!s.running || !s.scheduler.started() || t < s.scheduler.first_tick()) continue;
                if (newest) {
                    const double slack = bmmo::session::lateness_slack_ticks(s.scheduler.deadline(t), arrival);
                    observed.baseline.sample(t, slack, arrival);
                    if (observed.baseline.frozen())
                        sampled = s.lateness.at(player).meter.sample_absolute(t, slack, observed.baseline.value());
                    observed.slack.push_back(slack);
                    if (observed.baseline.frozen()) observed.n.push_back(observed.baseline.value() - slack);
                    s.arrival_queue.push_back(bmmo::session::lateness_slack_ticks(clock::now(), arrival));   // real lag, diagnostic
                }
                observe_quorum_arrival(s, player, t);
                observe_relative(s, t, seen);
            }
            // Step B2SX: the arrival goes with the frames, so the step judges
            // each by its own tick's deadline (input_buffer::take's cutoff).
            buffer->second.submit(first_tick, frames, arrival);
            // One lateness sample per datagram, from its newest frame
            // (design 2.1).  Only once the scheduler has deadlines, and never
            // for a frame the buffer drops as garbage: a far-future tick
            // would be "newest" for good and block every real sample after it.
            if (frames.empty() || !s.running || !s.scheduler.started()) return;
            const uint32_t newest = first_tick + static_cast<uint32_t>(frames.size()) - 1;
            if (newest < s.scheduler.first_tick()
                    || newest >= cursor + bmmo::session::input_buffer::kMaxLookahead) return;
            if (config_.patience) {
                // Patience's cost (design 2.6), for the S1 patience line: a
                // frame of a tick the session stepped early without it, that
                // still beat that tick's deadline, is one the deadline would
                // have taken.  A cut tick whose deadline this arrival is past
                // can no longer be taken by anything later.
                if (auto p = s.patience.find(player); p != s.patience.end()) {
                    auto& cut = p->second.cut;
                    while (!cut.empty() && s.scheduler.deadline(cut.front().first) <= arrival) cut.pop_front();
                    for (auto c = cut.begin(); c != cut.end();) {
                        if (c->first < first_tick || c->first > newest) { ++c; continue; }
                        ++(c->second ? p->second.taken_waiver : p->second.taken_patience);
                        c = cut.erase(c);
                    }
                }
            }
            auto meter = s.lateness.find(player);
            if (meter == s.lateness.end()) return;
            // E's c_est (design 2.3) is measured from the newest uplink tick
            // and the session tick it arrived at.
            if (config_.lead_adjust && s.world) {
                const uint32_t now_tick = s.world->tick_index();
                if (sampled)
                    if (auto lead = s.leads.find(player); lead != s.leads.end()) lead->second.received(newest, now_tick);
                for (auto& [other, lead]: s.leads)
                    if (other != player) bmmo::session::lead_sector_path_sample(lead, player, newest, s.sector_lead, now_tick);
            }
        });
    }

    void session_runner::submit_event(uint32_t session, uint32_t player, uint32_t tick, lifecycle_event event,
                                      uint64_t token) {
        post([this, session, player, tick, token, event = std::move(event)]() mutable {
            const auto arrival = logical_;
            // Not taken: the server still lets go of the message it parked.
            const auto dropped = [&] {
                if (!callbacks_.on_event_accepted) return;
                accepted_event a;
                a.session = session;
                a.player = player;
                a.origin = tick;
                a.applied = tick;
                a.type = event.type;
                a.dropped = true;
                a.token = token;
                a.intake = arrival;
                if (const auto found = sessions_.find(session); found != sessions_.end()) a.life = life_of(*found->second, player);
                callbacks_.on_event_accepted(a);
            };
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) { dropped(); return; }
            auto& s = *it->second;
            // A player removed before its event got here: the world has no
            // slot for it, and its leaver's Unphysicalize is already out.
            if (!s.players.count(player)) { dropped(); return; }
            auto& events = s.events;
            // Late-player design 3.1: accepted here, where the session's next
            // tick N is exact, at applied = max(stamp, N) - never before its
            // stamp, and never behind the session, so every side applies it at
            // the same tick.  A birth overtaken by a newer accepted event of
            // its player is superseded: not queued, not relayed to the others.
            const uint32_t next = s.world->tick_index();
            const auto type = event.type;
            const auto verdict = s.acceptance.accept(player, type, tick, next);
            if (verdict.rejected) {
                if (callbacks_.on_event_accepted) {
                    accepted_event refused;
                    refused.session = session;
                    refused.player = player;
                    refused.origin = refused.applied = tick;
                    refused.type = type;
                    refused.rejected = true;
                    refused.token = token;
                    refused.intake = arrival;
                    refused.life = life_of(s, player);
                    callbacks_.on_event_accepted(refused);
                }
                return;
            }
            // Step F3 (LCM, diagnostic only): how far ahead of the session
            // the event got here, for the S5 line.  deadline() is defined
            // from the scheduler's first tick on (a stamp below it wraps).
            const auto timing = [&](accepted_event& a) {
                a.margin = static_cast<int32_t>(tick - next);
                a.timed = s.scheduler.started() && static_cast<int32_t>(tick - s.scheduler.first_tick()) >= 0;
                if (a.timed) a.slack = bmmo::session::lateness_slack_ticks(s.scheduler.deadline(tick), arrival);
            };
            if (type == bmmo::session::event_type::Trafo) {
                // Trafo-replication design 2.2: through the ledger per
                // (player, piece type), not the lifecycle acceptance.
                const auto handed = [&](uint32_t applied, bool superseded, bool rejected) {
                    if (!callbacks_.on_event_accepted) return;
                    accepted_event a;
                    a.session = s.id;
                    a.player = player;
                    a.origin = tick;
                    a.applied = applied;
                    a.type = type;
                    a.superseded = superseded;
                    a.rejected = rejected;
                    a.ball_type = event.ball_type;
                    a.flags = event.flags;
                    for (int k = 0; k < 3; ++k) a.position[k] = event.position[k];
                    a.token = token;
                    a.intake = arrival;
                    a.life = life_of(s, player);
                    a.join_order = s.world->join_order_of(player, a.life);
                    timing(a);
                    callbacks_.on_event_accepted(a);
                };
                if (!s.trafo_on() || event.ball_type >= bmmo::session::kTrafoTypes) {
                    // The network side refuses these first; never applied.
                    ++s.trafo_rejected;
                    log("[session " + std::to_string(s.id) + "] Trafo from " + std::to_string(player) + " stamped "
                        + std::to_string(tick) + " refused: " + (s.trafo_on() ? "bad piece type" : "the session has no trafo inputs"));
                    handed(tick, false, true);
                    return;
                }
                const uint8_t piece = event.ball_type;
                if (bmmo::session::trafo_is_reset(event.flags)) {
                    const auto d = s.trafo.reset(player, life_of(s, player), piece, tick, next);
                    if (d.superseded) {
                        ++s.trafo_superseded;
                        log("[session " + std::to_string(s.id) + "] Trafo reset of " + bmmo::session::trafo_type_name(piece)
                            + " from " + std::to_string(player) + " stamped " + std::to_string(tick)
                            + " is older than its newest explosion: superseded, never applied");
                        if (s.journal.is_open() && !s.journal.capped())
                            s.journal.note(next, "superseded: p" + std::to_string(player) + " Trafo reset of "
                                           + bmmo::session::trafo_type_name(piece) + " stamped " + std::to_string(tick));
                        handed(tick, true, false);
                        return;
                    }
                    if (d.applied != tick) ++s.restamped_events;
                    queue_trafo(s, d, event.position, arrival, token, nullptr);
                    handed(d.applied, false, false);
                    return;
                }
                for (const auto& d: s.trafo.explode(player, life_of(s, player), piece, tick, next)) {
                    if (d.flags & bmmo::session::TRAFO_SERVER) {
                        const float none[3] = {};
                        queue_trafo(s, d, none, arrival, 0, "re-explosion of a live type set");
                        continue;
                    }
                    if (d.applied != tick) ++s.restamped_events;
                    queue_trafo(s, d, event.position, arrival, token, nullptr);
                    handed(d.applied, false, false);
                }
                return;
            }
            const auto accepted = [&](bool superseded) {
                if (!callbacks_.on_event_accepted) return;
                accepted_event a;
                a.session = s.id;
                a.player = player;
                a.origin = tick;
                a.applied = verdict.applied;
                a.type = type;
                a.superseded = superseded;
                a.token = token;
                a.intake = arrival;
                a.life = life_of(s, player);
                timing(a);
                callbacks_.on_event_accepted(a);
            };
            if (verdict.superseded) {
                ++s.superseded_births;
                if (s.superseded_births <= 50)
                    log("[session " + std::to_string(s.id) + "] Physicalize from " + std::to_string(player)
                        + " stamped " + std::to_string(tick) + " would apply at " + std::to_string(verdict.applied)
                        + " after its newer " + (verdict.by_type == bmmo::session::event_type::Physicalize
                                                 ? "Physicalize" : "Unphysicalize")
                        + " stamped " + std::to_string(verdict.by_origin) + " (applied "
                        + std::to_string(verdict.by_applied) + "): superseded, never applied");
                // Design 4: a superseded birth is never applied, so the box
                // has it as a note only.
                if (s.journal.is_open() && !s.journal.capped())
                    s.journal.note(next, "superseded: p" + std::to_string(player) + " Physicalize stamped "
                                   + std::to_string(tick) + " (by origin " + std::to_string(verdict.by_origin) + ")");
                accepted(true);
                return;
            }
            if (verdict.applied != tick) ++s.restamped_events;
            // Every other member's Sector margin (design 2.9): the server
            // relays the event the moment it takes it, so it reaches member
            // q at about q's c_est, and the stamp less that is how far ahead
            // of q's clock it lands.  A raise of q must leave that positive,
            // or, for a q that rewinds a late remote Sector (resync step B2),
            // within its rewind reach (lead_sector_bound).  An
            // event already late at the server is the sender's lateness, not
            // q's path, and is no sample (lead_sector_sample).
            if (config_.lead_adjust && type == bmmo::session::event_type::Sector) {
                for (auto& [other, lead]: s.leads)
                    if (other != player) bmmo::session::lead_sector_sample(lead, player, tick, next);
            }
            const uint32_t applied = verdict.applied;
            pending_event pe{player, tick, applied, std::move(event), arrival};
            auto pos = std::upper_bound(events.begin(), events.end(), applied,
                [](uint32_t t, const pending_event& e) { return static_cast<int32_t>(t - e.applied) < 0; });
            events.insert(pos, std::move(pe));
            accepted(false);
        });
    }

    void session_runner::queue_trafo(session_state& s, const bmmo::session::trafo_decision& d, const float position[3],
                                     clock::time_point arrival, uint64_t token, const char* why) {
        lifecycle_event event;
        event.type = bmmo::session::event_type::Trafo;
        event.ball_type = d.type;
        event.flags = d.flags;
        if (!bmmo::session::trafo_is_reset(d.flags))
            for (int k = 0; k < 3; ++k) event.position[k] = position[k];
        event.tick = d.applied;
        pending_event pe{d.player, d.origin, d.applied, std::move(event), arrival};
        pe.life = d.life;
        auto pos = std::upper_bound(s.events.begin(), s.events.end(), d.applied,
            [](uint32_t t, const pending_event& e) { return static_cast<int32_t>(t - e.applied) < 0; });
        s.events.insert(pos, std::move(pe));
        if (token != 0) return;
        // The server's own: relayed to every member (the owner included,
        // for which it is a remote input), an EVENT record when applied.
        ++s.trafo_server_resets;
        const uint32_t next = s.world ? s.world->tick_index() : 0;
        const std::string text = std::string("trafo: server ") + bmmo::session::trafo_type_name(d.type) + " reset of p"
            + bmmo::session::trafo_life_label(d.player, d.life) + " for tick " + std::to_string(d.applied) + " (" + (why ? why : "?") + ")"
            + ((d.flags & bmmo::session::TRAFO_FINAL) ? ", final" : "");
        log("[session " + std::to_string(s.id) + "] " + text + " (next tick " + std::to_string(next) + ")");
        if (s.journal.is_open() && !s.journal.capped()) s.journal.note(next, text);
        if (callbacks_.on_event_accepted) {
            accepted_event a;
            a.session = s.id;
            a.player = d.player;
            a.origin = d.origin;
            a.applied = d.applied;
            a.type = bmmo::session::event_type::Trafo;
            a.ball_type = d.type;
            a.flags = d.flags;
            a.intake = arrival;
            a.life = d.life;   // step TRL: the life whose set it acts on (a leaver's: the old one)
            callbacks_.on_event_accepted(a);
        }
    }

    void session_runner::request_full_snapshot(uint32_t session) {
        post([this, session] {
            auto it = sessions_.find(session);
            if (it != sessions_.end()) it->second->cadence.force_full();
        });
    }

    void session_runner::request_resync_state(uint32_t session, uint32_t player, uint32_t base,
                                              bmmo::session::resync_ref_id claim, uint32_t last_full,
                                              uint32_t counted_through, const char* why, std::string reason) {
        post([this, session, player, base, claim, last_full, counted_through, why, reason = std::move(reason)] {
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) return;
            auto& s = *it->second;
            const uint32_t next = s.world->tick_index();
            s.journal.stat(next, bmmo::session::stat_kind::resync_request,
                           {player, base, last_full, counted_through, why, 1, reason});
            // base - 1 stepped already (next = tick_index(), the tick the
            // runner steps next, is past it: next >= base): nothing is sent
            // for a base the runner has passed - the client's check
            // tick == base-1 never refuses a valid answer - and the server
            // re-answers.  (next == base is a miss too: emit_resync_states
            // runs after the step of base - 1, which has already happened.)
            if (static_cast<int32_t>(next - base) >= 0) {
                s.resync_requests.erase(player);
                log("[session " + std::to_string(s.id) + "] resync base " + std::to_string(base) + " for player "
                    + std::to_string(player) + " was stepped before the request reached the runner (next tick "
                    + std::to_string(next) + ")");
                if (s.journal.is_open() && !s.journal.capped())
                    s.journal.note(next, "resync: base " + std::to_string(base) + " for player " + std::to_string(player)
                                         + " missed (stepped before the request)");
                if (callbacks_.on_resync_base_missed) callbacks_.on_resync_base_missed(s.id, player, base);
                return;
            }
            s.resync_requests[player] = {base, claim, last_full, counted_through};
        });
    }

    // Protocol 34: `out`'s sections as one zstd frame - against the body this
    // runner sent the player last when the member claims exactly that one
    // (resync_state_codec.hpp), else plain - and that slot replaced by this
    // body.  Here, on the sim thread, where the state is captured and handed
    // to the server: nothing else reaches the member in between, so the
    // message order to it is what it was.
    // Step GAP (protocol 44): `player`'s ball over the ticks after its last
    // own input up to `tick`, from the ring (empty when `tick` had its own
    // input, or the ring holds none of them).
    void session_runner::take_own_path(session_state& s, uint32_t player, uint32_t tick, physics_world::resync_state& state) {
        state.own_path_first = 0;
        state.own_path.clear();
        const auto ring = s.own_paths.find(player);
        if (ring == s.own_paths.end() || ring->second.places.empty()) return;
        const auto acked = s.acked.find(player);
        uint32_t first = acked == s.acked.end() ? ring->second.first : acked->second + 1;
        if (static_cast<int32_t>(first - ring->second.first) < 0) first = ring->second.first;
        const uint32_t end = ring->second.first + static_cast<uint32_t>(ring->second.places.size());   // one past the last
        if (static_cast<int32_t>(tick + 1 - end) < 0 || static_cast<int32_t>(first - tick) > 0) return;
        // From the first tick with a body (a joiner's ticks before its ball: nothing to say).
        while (first != end && static_cast<int32_t>(first - tick) <= 0 && std::isnan(ring->second.places[first - ring->second.first].x))
            ++first;
        state.own_path_first = first;
        for (uint32_t t = first; t != end && static_cast<int32_t>(t - tick) <= 0; ++t)
            state.own_path.push_back(ring->second.places[t - ring->second.first]);
        if (state.own_path.empty()) state.own_path_first = 0;
    }

    void session_runner::encode_resync_state(session_state& s, const bmmo::session::resync_ref_id& claim,
                                             resync_state_out& out) {
        const auto started = clock::now();
        // The sections lent to the message for its body, and given back (the
        // server's log line reads their sizes): no copy of ~430 KB here.
        bmmo::session_resync_state_msg body;
        body.rows.swap(out.state.rows);
        body.clones.swap(out.state.clones);
        body.navs.swap(out.state.navs);
        body.union_state.swap(out.state.union_state);
        body.scripts.swap(out.state.scripts);
        body.savestate.swap(out.state.savestate);
        body.trafo_ledger.swap(out.state.trafo_ledger);
        body.own_path_first = out.state.own_path_first;
        body.own_path = out.state.own_path;
        std::string raw = body.body_bytes();
        body.rows.swap(out.state.rows);
        body.clones.swap(out.state.clones);
        body.navs.swap(out.state.navs);
        body.union_state.swap(out.state.union_state);
        body.scripts.swap(out.state.scripts);
        body.savestate.swap(out.state.savestate);
        body.trafo_ledger.swap(out.state.trafo_ledger);
        const auto slot = s.resync_sent.find(out.player);
        const bool against = claim.held && slot != s.resync_sent.end() && slot->second.id == claim;
        bool coded = against && resync_codec_.encode(raw, &slot->second.body, out.frame);
        if (coded) {
            out.ref_kind = bmmo::session::RESYNC_REF_PREVIOUS;
            out.ref_tick = slot->second.id.tick;
            out.ref_check = slot->second.id.check;
        } else {
            coded = resync_codec_.encode(raw, nullptr, out.frame);
        }
        if (!coded) {
            out.frame.clear();
            if (out.state.error.empty()) out.state.error = "the state does not compress";
        }
        out.raw_size = static_cast<uint32_t>(raw.size());
        if (coded) s.resync_sent[out.player] = {{out.tick, bmmo::session::resync_frame_check(out.frame), true}, std::move(raw)};
        out.encode_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - started).count());
    }

    bool session_runner::emit_resync_states(session_state& s, uint32_t tick, bool recording) {
        bool emitted = false;
        for (auto r = s.resync_requests.begin(); r != s.resync_requests.end();) {
            if (r->second.base - 1 != tick) {
                ++r;
                continue;
            }
            const auto started = clock::now();
            resync_state_out out;
            out.session = s.id;
            out.player = r->first;
            out.tick = tick;
            out.base = r->second.base;
            s.world->capture_resync_state(out.player, out.state);
            take_own_path(s, out.player, tick, out.state);
            out.emit_us = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - started).count());
            encode_resync_state(s, r->second.claim, out);
            // Step JNL: the note's numbers, and the state's, as a record; the
            // capture and coding times (raw clock reads) in a CLOCK record of
            // their own, which a run-to-run compare skips.
            if (recording) {
                s.journal.note(tick, "resync state for player " + std::to_string(out.player) + ": tick "
                                     + std::to_string(tick) + " base " + std::to_string(out.base) + ", "
                                     + std::to_string(out.state.rows.size()) + " rows, "
                                     + std::to_string(out.state.scripts.size()) + " script bytes, "
                                     + std::to_string(out.state.savestate.size()) + " savestate bytes"
                                     + (out.state.error.empty() ? std::string() : " (" + out.state.error + ")"));
                s.journal.stat(tick, bmmo::session::stat_kind::resync_state,
                               {out.player, tick, out.base, out.state.rows.size(), out.state.scripts.size(),
                                out.state.savestate.size(), out.raw_size, out.frame.size(),
                                out.ref_kind == bmmo::session::RESYNC_REF_PREVIOUS ? out.ref_tick : 0u,
                                r->second.last_full, r->second.counted_through, out.state.error,
                                out.state.own_path_first, out.state.own_path.size()});
                s.journal.stat(tick, bmmo::session::stat_kind::resync_cost, {out.player, tick, out.emit_us, out.encode_us});
            }
            r = s.resync_requests.erase(r);
            emitted = true;
            if (callbacks_.on_resync_state) callbacks_.on_resync_state(out);
        }
        return emitted;
    }

    // Step FD3b (fork detection 7.1, 7.3): the state of X = `tick` for the
    // first member world_watch has due a heal whose X this can be (a tick it
    // records whole), unless another state went out at `tick` or the member
    // has a resync pending here.  Captured and coded as every resync state
    // (against the reference its reports say it holds), its `healing` notice
    // first, then the state on the same reliable channel.  Nothing else: no
    // assignment, buffer reset or lead reset - the member's frames before and
    // after X are applied as they arrive.
    void session_runner::emit_fork_heal(session_state& s, uint32_t tick, bool other_state, bool recording) {
        const auto order = s.watch.next_heal(tick, other_state, [&s](uint32_t player) {
            return s.resync_requests.count(player) != 0;
        });
        if (!order) return;
        const auto started = clock::now();
        resync_state_out out;
        out.session = s.id;
        out.player = order->player;
        out.tick = tick;
        out.base = order->base;
        out.flags = bmmo::session_resync_state_msg::FLAG_IN_PLACE;
        out.episode = order->episode;
        s.world->capture_resync_state(out.player, out.state);
        take_own_path(s, out.player, tick, out.state);
        out.emit_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - started).count());
        encode_resync_state(s, order->held, out);
        if (recording)
            s.journal.stat(tick, bmmo::session::stat_kind::resync_cost, {out.player, tick, out.emit_us, out.encode_us});
        s.watch.heal_sent(*order, tick, out.frame.size(), out.ref_kind == bmmo::session::RESYNC_REF_PREVIOUS,
                          s.world->tick_index());
        if (callbacks_.on_resync_state) callbacks_.on_resync_state(out);
    }

    void session_runner::journal_note(uint32_t session, const std::string& text) {
        post([this, session, text] {
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) return;
            it->second->journal.note(it->second->world->tick_index(), text);
        });
    }

    void session_runner::journal_clock(uint32_t session, bmmo::session::stat_kind kind,
                                       std::vector<bmmo::session::journal_stat_value> values) {
        if (bmmo::session::stat_info(kind).klass == bmmo::session::stat_class::logical) return;   // STAT is tick-placed only
        // Now on the runner's thread when the session is there (a callback's:
        // s5); else posted, after what is queued (a session a command is
        // still creating: the start's link records).
        const auto write = [this, session, kind](const std::vector<bmmo::session::journal_stat_value>& v) {
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) return false;
            it->second->journal.stat(it->second->world->tick_index(), kind, v);
            return true;
        };
        if (on_thread() && write(values)) return;
        post([write, values = std::move(values)] { write(values); });
    }

    void session_runner::describe(uint32_t session, std::function<void(const std::string&)> out) {
        post([this, session, out = std::move(out)] {
            const auto say = [&](const std::string& text) { if (out) out(text); else log(text); };
            auto it = sessions_.find(session);
            if (it == sessions_.end() || !it->second->world) {
                say("[session " + std::to_string(session) + "] no such session");
                return;
            }
            auto& s = *it->second;
            std::string text = s.world->describe() + " running=" + (s.running ? "1" : "0")
                + " ready=" + std::to_string(s.ready.size()) + "/" + std::to_string(s.players.size())
                + " pending_events=" + std::to_string(s.events.size())
                + " restamped=" + std::to_string(s.restamped_events)
                + " superseded=" + std::to_string(s.superseded_births) + "/" + std::to_string(s.superseded_events)
                + (s.trafo_on() ? " trafo: server_resets=" + std::to_string(s.trafo_server_resets) + " superseded="
                                  + std::to_string(s.trafo_superseded) + " refused=" + std::to_string(s.trafo_rejected)
                                : std::string())
                + " bodiless=" + std::to_string(s.bodiless.runs()) + "/" + std::to_string(s.bodiless.open_runs())
                + "/" + std::to_string(s.bodiless_short);
            for (auto& [player, buffer]: s.inputs)
                text += " in[" + std::to_string(player) + "]=" + std::to_string(buffer.pending())
                      + "@" + std::to_string(buffer.last_fresh_tick())
                      + " next=" + std::to_string(buffer.next_tick())
                      + " rx=" + std::to_string(buffer.received())
                      + " kept=" + std::to_string(buffer.stored())
                      + " late=" + std::to_string(buffer.stale());
            say("[session " + std::to_string(session) + "] " + text);
        });
    }

    void session_runner::emit_snapshot(session_state& s, bool full, bool body_set) {
        session_snapshot snapshot;
        snapshot.session = s.id;
        snapshot.tick = s.world->tick_index() - 1;  // the tick just simulated
        snapshot.full = full;
        snapshot.body_set = body_set;
        s.world->snapshot(full, snapshot.bodies);
        for (const auto& [player, tick]: s.acked) snapshot.acked_inputs.emplace_back(player, tick);
        if (callbacks_.on_snapshot) callbacks_.on_snapshot(snapshot);
    }

    // S4 (late-player design 3.2, plan step 20).  The lifecycle barrier used
    // to hold the whole session up to a second here, waiting for the
    // Physicalize of a frame that claimed a ball; a late event is re-stamped
    // at acceptance instead (design 3.1), so every receiver applies it at the
    // same later tick and the tick is stepped without the ball - the world
    // never reads INPUT_FLAG_PHYSICALIZED.  Only the record is left: one
    // line per run of such ticks longer than input_delay + 1 when it ends,
    // one while it is still open after a second (a dropped birth never
    // ends), capped per session, and a journal note for each, so a run is
    // visible beside the substitutions and the re-stamped event that explain
    // it; the short runs every birth makes are only counted.
    void session_runner::note_bodiless(session_state& s, uint32_t tick,
                                       const std::vector<bmmo::session::applied_input>& applied, bool recording) {
        using change = bmmo::session::bodiless_tracker::change;
        static constexpr uint32_t kBodilessLogCap = 50;
        for (const auto& a: applied) {
            const bool claimed = (a.frame.flags & bmmo::session::INPUT_FLAG_PHYSICALIZED) != 0;
            // Cheap first: a frame that claims nothing and no open run is
            // the common case, and asks the world nothing.
            if (!claimed && !s.bodiless.open(a.player)) continue;
            bmmo::session::bodiless_tracker::run run;
            const auto what = s.bodiless.step(a.player, tick, claimed, s.world->player_physicalized(a.player), run);
            if (what == change::none) continue;
            // A run no longer than input_delay + 1 comes with every birth
            // (its stamp trails the first flagged frame by up to that): only
            // counted (describe), so the cap is spent on the runs a late or
            // lost Physicalize makes, the ones the measurement looks for.
            if (what == change::ended && run.ticks() <= s.input_delay + 1) {
                ++s.bodiless_short;
                continue;
            }
            const std::string range = std::to_string(run.first) + ".." + std::to_string(run.last);
            const std::string text = what == change::ended
                ? "S4 bodiless player=" + std::to_string(a.player) + " ticks=" + range + " n=" + std::to_string(run.ticks())
                : "S4 bodiless player=" + std::to_string(a.player) + " ticks=" + range + " n=" + std::to_string(run.ticks())
                  + " open";
            if (s.bodiless_logs < kBodilessLogCap) {
                ++s.bodiless_logs;
                log("[session " + std::to_string(s.id) + "] " + text
                    + (s.bodiless_logs == kBodilessLogCap ? " (S4 lines capped here)" : ""));
            }
            if (recording) s.journal.note(tick, text);
        }
    }

    // One simulated tick of a running session: inputs, due events, physics,
    // snapshot.
    void session_runner::step(session_state& s) {
        const uint32_t tick = s.world->tick_index();
        // Everything the journal costs hangs off this: a capped or absent box
        // does not even capture a hash.
        const bool recording = s.journal.is_open() && !s.journal.capped();
        // Step G2 (world-agreement-gaps-design.md §2.2, §2.4): the union is
        // placed first, from the balls with a body at the end of the
        // previous step - before the leavers below and the tick's events,
        // the point every world can place at.  Nothing between two steps may
        // change that set (the guard).
        {
            std::vector<uint32_t> now;
            for (const auto& c: s.world->probe_candidates()) now.push_back(c.player);
            if (s.have_probe_set && now != s.probe_set) {
                ++s.probe_set_drift;
                std::string was, is;
                for (uint32_t id: s.probe_set) was += (was.empty() ? "" : ",") + std::to_string(id);
                for (uint32_t id: now) is += (is.empty() ? "" : ",") + std::to_string(id);
                const std::string text = "proximity union: the candidate set changed between two steps ({" + was
                    + "} after the last, {" + is + "} at " + std::to_string(tick) + ")";
                if (s.probe_set_drift <= 20) warn("[session " + std::to_string(s.id) + "] " + text);
                if (recording) s.journal.note(tick, text);
            }
            s.world->place_probes();
        }
        // Leavers whose queued events are all applied go before this step,
        // which is where the PLAYER record at this tick puts them in a replay.
        for (auto l = s.leaving.begin(); l != s.leaving.end();) {
            const uint32_t player = l->first;
            const bool due = static_cast<int32_t>(l->second.remove_at - tick) <= 0;
            ++l;
            if (due) finish_leave(s, player, tick);
        }
        // Step K4b: the take judges each frame by its arrival against the
        // step instant.  The commands run in stamp order before the step
        // that follows them, so every frame applied arrived by it; a straggler
        // of an earlier tick is released by the same cutoff (step B2SX's
        // rule, which only a catch-up step used to apply).
        const auto cutoff = logical_;
        if (s.scheduler.started() && tick >= s.scheduler.first_tick()) {
            const auto deadline = s.scheduler.deadline(tick);
            for (const auto& [player, buffer]: s.inputs) {
                const auto at = buffer.arrival_of(tick);
                if (buffer.has(tick) && at != bmmo::session::input_buffer::kOnTime && at > deadline)
                    s.after_deadline_ms.push_back(ms_of(at - deadline));
            }
        }
        std::vector<bmmo::session::applied_input> applied;
        applied.reserve(s.inputs.size());
        size_t member_index = 0;
        for (auto& [player, buffer]: s.inputs) {
            // Step R12 (protocol 13): this member's wait at this step into
            // its meter; the relay header carries the meter's value.
            auto& wait_meter = s.waits[player];
            wait_meter.sample(tick, member_index < s.step_waits.size() ? s.step_waits[member_index] : 0.0);
            ++member_index;
            const uint8_t wait = wait_meter.value();
            if (recording) {
                const auto journalled = s.waits_journalled.find(player);
                if (journalled == s.waits_journalled.end() || journalled->second != wait) {
                    s.waits_journalled[player] = wait;
                    s.journal.wait(tick, player, wait);
                }
            }
            bool fresh = false;
            uint32_t source = bmmo::session::INPUT_SOURCE_DEFAULT;
            // Before take() moves the cursor past it.
            const bool settled = buffer.settled(tick);
            // A lead hold's ticks are never released (stall_policy.hpp): the
            // SessionLead gave the owner their frozen frame as final, and it
            // drops the held records of that range as already learned.
            const bool lead_held = buffer.held(tick);
            const auto& taken = buffer.take(tick, fresh, source, cutoff);
            bool released = false;
            const bmmo::session::input_frame frame = fresh ? taken : stall_frame(taken, tick, source, lead_held, released);
            // Said once a stall: the frames a resumed client sends next are for
            // its old ticks, each a new (still too old) substitute.
            if (released) {
                if (s.stall_released.emplace(player, tick).second) {
                    const std::string text = "stall: p" + std::to_string(player) + " has sent no frame since tick "
                                           + std::to_string(source) + ": its keys released from tick " + std::to_string(tick);
                    log("[session " + std::to_string(s.id) + "] " + text);
                    if (recording) s.journal.note(tick, text);
                }
            } else if (const auto r = s.stall_released.find(player); r != s.stall_released.end()) {
                const std::string text = "stall: p" + std::to_string(player) + " keys released over ticks "
                                       + std::to_string(r->second) + ".." + std::to_string(tick - 1);
                log("[session " + std::to_string(s.id) + "] " + text);
                if (recording) s.journal.note(tick, text);
                s.stall_released.erase(r);
            }
            if (fresh) s.acked[player] = tick;
            // The streak waiver (design 2.6) starts at a substitution of a
            // frame the step had to do without.  A tick below a re-anchored
            // cursor was never going to get a frame, so its substitute is not
            // lateness and waives nothing.
            if (config_.patience && !fresh && !settled) s.patience[player].waiver.substituted();
            s.world->set_input(player, frame);
            s.last_frames[player] = frame;
            applied.push_back(bmmo::session::applied_input{player, frame, !fresh, source, wait});
            // What the world consumed, not what arrived on the wire: the wire
            // can lose, duplicate and reorder, the world cannot.  The source
            // of a substitute is not recorded: the applied bytes are what a
            // replay needs, and the server's S2 log lines carry the source.
            if (recording)
                s.journal.input(tick, player, frame, fresh ? bmmo::session::JOURNAL_INPUT_FRESH : 0);
        }
        // A leaver still in the world is driven with the last frame applied
        // for it, which is the last one relayed - what every member's mirror
        // of it goes on with - and is not relayed (it is no member).
        for (const auto& [player, leaving]: s.leaving) {
            s.world->set_input(player, leaving.frame);
            if (recording) s.journal.input(tick, player, leaving.frame, 0);
        }
        // Every step, one player or several: the relay's header and held
        // section are the owner's, and a solo player needs them as much as
        // anyone (late-player design 1.2).
        if (callbacks_.on_inputs && !applied.empty()) {
            // Protocol 37: after the takes, each cursor is at the tick after
            // this one unless a re-anchor or a lead reset holds it ahead -
            // then that member's next ticks get no frame of its own, and
            // nothing is said about them.
            std::vector<bmmo::session::hint_entry> queued;
            if (config_.input_hints)
                for (const auto& [player, buffer]: s.inputs) {
                    if (buffer.next_tick() != tick + 1) continue;
                    bmmo::session::hint_entry entry{player, {}};
                    for (const auto& frame: buffer.queued(cutoff, bmmo::session::kHintMaxTicks))
                        entry.ticks.push_back(bmmo::session::hint_of(frame));
                    if (!entry.ticks.empty()) queued.push_back(std::move(entry));
                }
            callbacks_.on_inputs(s.id, tick, applied, std::move(queued));
        }
        // Every event due this tick, in the members' JOIN ORDER - not in the
        // order the network happened to deliver them.  The order two events of
        // the same tick are applied in changes the world (two balls
        // physicalized in one tick are created in that order), so it is part of
        // the determinism contract now, and join order is the one order a
        // client's own journal can reproduce offline: nobody but the server
        // knows who got there first, but every member knows every join order.
        // An unknown player (its removal raced the event) sorts after all known
        // ones; stable_sort keeps arrival order within one rank.
        //
        // Within one player, by ORIGIN and then type rank (late-player design
        // 3.1): events re-stamped into one tick by an outage keep the order
        // their owner made them in - a birth and the death stamped after it
        // leave no ball, the other way round they would leave one.
        size_t due_count = 0;
        while (due_count < s.events.size() && static_cast<int32_t>(s.events[due_count].applied - tick) <= 0) ++due_count;
        std::vector<pending_event> due(std::make_move_iterator(s.events.begin()),
                                       std::make_move_iterator(s.events.begin() + due_count));
        s.events.erase(s.events.begin(), s.events.begin() + due_count);
        const auto join_rank = [&s](uint32_t player) {
            const auto it = s.join_orders.find(player);
            return it == s.join_orders.end() ? 256u : static_cast<uint32_t>(it->second);
        };
        std::stable_sort(due.begin(), due.end(), [&join_rank](const pending_event& a, const pending_event& b) {
            return bmmo::session::lifecycle_apply_before(join_rank(a.player), a.origin, a.event.type,
                                                         join_rank(b.player), b.origin, b.event.type);
        });
        for (pending_event& e: due) {
            // Protocol 6: the copies of a stamp's events can overtake each
            // other, so an Unphysicalize stamped at or before the player's
            // last applied Physicalize is one that lost its place; applied, it
            // would take the newer ball out.  Compared on origins (design
            // 3.1), as every receiver does.
            if (e.event.type == bmmo::session::event_type::Unphysicalize) {
                const auto last = s.last_physicalize_tick.find(e.player);
                if (bmmo::session::lifecycle_unphysicalize_superseded(e.origin, last != s.last_physicalize_tick.end(),
                                                                      last == s.last_physicalize_tick.end() ? 0 : last->second)) {
                    if (++s.superseded_events <= 20)
                        log("[session " + std::to_string(s.id) + "] Unphysicalize from " + std::to_string(e.player)
                            + " stamped " + std::to_string(e.origin) + " is older than its Physicalize stamped "
                            + std::to_string(last->second) + ": superseded");
                    continue;
                }
            } else if (e.event.type == bmmo::session::event_type::Physicalize) {
                s.last_physicalize_tick[e.player] = e.origin;
            }
            // An event that arrived after its stamp tick was simulated was
            // re-stamped at acceptance (design 3.1): applied now, and relayed
            // with this tick, so every receiver applies it here too and the
            // late arrival is no divergence any more.  Still said once per
            // event, capped, as a diagnostic: a journal reader sees the stamp
            // beside the applied tick in the EVENT record as well.
            //
            // With patience on, one whose stamp tick was stepped early with a
            // member unsettled, but which arrived before that tick's deadline,
            // is one patience made late (the deadline schedule would have
            // waited longer for that tick): counted for the S1 patience line
            // and noted in the box.
            bool by_patience = false;
            if (config_.patience && static_cast<int32_t>(e.origin - tick) < 0
                    && std::find(s.early_ticks.begin(), s.early_ticks.end(), e.origin) != s.early_ticks.end()
                    && e.arrival < s.scheduler.deadline(e.origin)) {
                by_patience = true;
                ++s.patience[e.player].late_events;
                if (recording)
                    s.journal.note(tick, "patience: event type " + std::to_string(static_cast<int>(e.event.type))
                                   + " from " + std::to_string(e.player) + " stamped " + std::to_string(e.origin)
                                   + " arrived before its deadline but after its early step");
            }
            if (static_cast<int32_t>(e.origin - tick) < 0 && ++s.late_events <= 50)
                log("[session " + std::to_string(s.id) + "] event type " + std::to_string(static_cast<int>(e.event.type))
                    + " from " + std::to_string(e.player) + " stamped " + std::to_string(e.origin) + " applied at tick "
                    + std::to_string(tick) + " (late by " + std::to_string(tick - e.origin) + "), re-stamped"
                    + (by_patience ? ", stepped early by patience" : ""));
            // The applied tick, not the stamp (design 3.1): the spawn impulse
            // direction is derived from this field, and every receiver makes
            // the ball at the applied tick with the index of that tick.  The
            // record is filed under the tick the world consumes it at, with
            // the origin beside it.
            e.event.tick = e.applied;
            if (recording) s.journal.event(to_journal_event(e.player, e.event, tick, e.origin));
            // Step TRL (review 3): the world runs a Trafo event on the set of
            // the id's newest life; the runner decided it for d.life (the
            // relay tells the clients that one).  J3 makes them equal (a
            // leaver's final resets are applied before its rejoin's add); a
            // path that broke it would act on another set here than on the
            // clients, so it is logged and noted, never silently run.
            if (e.event.type == bmmo::session::event_type::Trafo && e.life != 0 && e.life != s.world->life_of(e.player)) {
                ++s.trafo_life_mismatches;
                const std::string text = "trafo: event of p" + bmmo::session::trafo_life_label(e.player, e.life)
                    + " applied at tick " + std::to_string(tick) + " while the id's newest life here is "
                    + std::to_string(s.world->life_of(e.player)) + ": the world runs it on that life's set ("
                    + std::to_string(s.trafo_life_mismatches) + " so far)";
                warn("[session " + std::to_string(s.id) + "] " + text);
                if (recording) s.journal.note(tick, text);
            }
            std::string error;
            if (!s.world->apply_event(e.player, e.event, error)) {
                warn("[session " + std::to_string(s.id) + "] event from " + std::to_string(e.player)
                    + " stamped " + std::to_string(e.origin) + " at tick " + std::to_string(tick) + " failed: " + error);
                if (recording) s.journal.note(tick, "event failed: " + error);
            } else if (e.event.type == bmmo::session::event_type::Physicalize
                       || e.event.type == bmmo::session::event_type::AirshipRelease) {
                s.watch.life(e.player, tick);   // step FD3b: a difference of this ball after a heal is a re-fork
            }
        }
        // After the events: a Physicalize due this tick has made its ball.
        note_bodiless(s, tick, applied, recording);
        std::string error;
        if (!s.world->tick(error)) {
            s.failed = true;
            s.running = false;
            warn("[session " + std::to_string(s.id) + "] tick " + std::to_string(tick) + " failed: " + error);
            if (recording)
                s.journal.note(tick, "end: tick " + std::to_string(tick) + " failed: " + error);
            if (callbacks_.on_failed) callbacks_.on_failed(s.id, error);
            return;
        }
        // Step GAP: where every member's ball is after this tick.
        for (const auto& [player, buffer]: s.inputs) {
            auto& ring = s.own_paths[player];
            // One place a tick, without a gap: a member that was out of the
            // inputs for some ticks (a leave and a rejoin) starts over.
            if (!ring.places.empty() && ring.first + static_cast<uint32_t>(ring.places.size()) != tick) ring.places.clear();
            if (ring.places.empty()) ring.first = tick;
            float place[3];
            const float none = std::numeric_limits<float>::quiet_NaN();
            if (s.world->ball_place(player, place)) ring.places.push_back({place[0], place[1], place[2]});
            else ring.places.push_back({none, none, none});
            if (ring.places.size() > bmmo::session::kMaxOwnPath) {
                ring.places.pop_front();
                ++ring.first;
            }
        }
        {   // step G2: the candidates of the next step, for its guard
            s.probe_set.clear();
            for (const auto& c: s.world->probe_candidates()) s.probe_set.push_back(c.player);
            s.have_probe_set = true;
        }
        // Step BALA: the balls that entered the airship zone in this step
        // (ghosts from here, out of the sync) - in the journal.
        for (const auto& g: s.world->take_spawn_ghost_changes())   // step JNL
            s.journal.stat(tick, bmmo::session::stat_kind::ghost, {g.player, g.tick, g.solid ? 1 : 0});
        for (const auto& [player, zone_tick]: s.world->take_airship_entries()) {
            s.watch.life(player, zone_tick);   // step FD3b
            if (recording)
                s.journal.note(tick, "airship: p" + std::to_string(player) + " in the airship zone at tick "
                                     + std::to_string(zone_tick) + ", a ghost from here");
        }
        if (recording) {
            bmmo::physics::world_hash hash;
            std::string hash_error;
            // A hash the engine will not produce leaves the tick without a
            // record; a replay reports those as not compared instead of failing.
            // The TICK record carries no surfaces: no surface signature (T3C S1).
            if (bmmo::physics::capture_world_hash(s.world->physics(), hash, hash_error, false))
                s.journal.tick(tick, hash, static_cast<uint32_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(logical_ - s.journal_start).count()));
        }
        s.scheduler.advance();
        // Trafo-replication design 2.2, the deadline (decision 9.6): after
        // each tick, every live type set whose 20 s ends within the lead of
        // the next tick N gets the server's reset at max(N, explosion +
        // kTrafoLife), in every world - Game Over and an owner that never
        // resets included.
        if (s.trafo_on()) {
            const float none[3] = {};
            for (const auto& d: s.trafo.deadline(s.world->tick_index(), s.sector_lead))
                queue_trafo(s, d, none, logical_, 0, "deadline");
        }
        const bool changed = s.world->body_set_changed();
        const int decision = s.cadence.decide(tick, changed);
        if (decision != 0) emit_snapshot(s, decision >= 2, decision == 3);
        // Step A3: the resync states due after this step (base - 1 == tick),
        // after the snapshot so its numbering of new bodies comes first.
        const bool state_sent = !s.resync_requests.empty() && emit_resync_states(s, tick, recording);
        // The box's own checkpoint, last and through the read-only path:
        // snapshot() would recompute body_set_changed_ against its own call and
        // number mechanisms the server has not numbered yet, and the journal
        // must not change one byte of what the server sends.
        // Fork detection step FD1: the world check's sample of T takes the
        // same rows (journal or not), then the reports held for T and the
        // check's deadlines.
        const bool full_due = recording && config_.journal_checkpoint_ticks != 0
                && tick % config_.journal_checkpoint_ticks == 0;
        const bool sample_due = s.watch.active() && tick % bmmo::session::world_check::kSampleTicks == 0;
        if (full_due || sample_due) {
            std::vector<bmmo::session::body_state> bodies;
            s.world->snapshot_for_journal(bodies);
            if (full_due) s.journal.checkpoint(tick, bmmo::session::JOURNAL_CHECKPOINT_FULL, bodies);
            if (sample_due) s.watch.sample(tick, std::move(bodies), s.world->latched_players(), full_due, s.world->tick_index());
        }
        s.watch.step(s.world->tick_index());
        if (s.watch.heal_queued()) emit_fork_heal(s, tick, state_sent, recording);   // step FD3b
    }

    // Late-player design 2.1, observe only (plan step 7): every stepped tick
    // advances each player's lateness meter; what it would decide is logged as
    // an S1 line and changes nothing.  A decision is never acknowledged here,
    // so the meter stays pending and says it at most once per assignment -
    // which is what the closing measurement counts (would-raise exactly once
    // in A5u, never in the burst arms).
    //
    // Every 660 ticks one summary line per player, so a run shows the meter's
    // view of each member's arrivals without a decision having to happen.
    static constexpr uint32_t kLatenessSummaryTicks = 10 * bmmo::session::TICK_RATE;

    void session_runner::observe_relative(session_state& s, uint32_t tick, clock::time_point now) {
        const auto past = std::find_if(s.quorum_history.rbegin(), s.quorum_history.rend(),
            [tick](const auto& entry) { return entry.tick == tick; });
        if (past == s.quorum_history.rend()) return;
        std::vector<uint32_t> players;
        std::vector<double> normalized;
        for (const auto& member: past->members) {
            if (!member.ready || !member.has_baseline || member.exempt) continue;
            const auto entry = s.arrivals.find(member.player);
            if (entry == s.arrivals.end()) continue;
            const auto* frame = entry->second.ring.find(tick);
            players.push_back(member.player);
            normalized.push_back(member.baseline - bmmo::session::lateness_slack_ticks(
                s.scheduler.deadline(tick), frame ? frame->at : now));
        }
        if (players.size() < 2) return;
        for (size_t index = 0; index < players.size(); ++index) {
            auto& entry = s.arrivals.at(players[index]);
            const auto* frame = entry.ring.find(tick);
            if (!frame || !frame->as_newest) continue;
            // A rejoin not ready yet has arrivals (add_now) but no meter,
            // while an older tick's view still names its old life as ready.
            const auto meter = s.lateness.find(players[index]);
            if (meter == s.lateness.end()) continue;
            const auto relative = bmmo::session::relative_lateness(normalized, index);
            meter->second.meter.sample_relative(tick, relative.first, relative.second);
        }
    }

    // Design 2.1: more than half of at least two counted members hold an
    // absolute majority.  A member exempt from the quorum (a resync gap, a
    // pending lead) still counts by its kept evidence (step LBF1).  A member
    // that left since the last step is not counted: player_ready of a resync
    // in the same gap as a leave reads a view that still names the leaver,
    // whose meter remove_player has already dropped (the 2026-11-08
    // map::at crash).
    bool session_runner::shared_absolute(const session_state& s) {
        return !s.quorum_history.empty()
            && bmmo::session::shared_absolute_majority(s.quorum_history.back().members, s.lateness);
    }

    void session_runner::observe_lateness(session_state& s, uint32_t tick) {
        using bmmo::session::lateness_action;
        // Built for a line only (step DCL: this runs every tick).
        const auto prefix = [&s] { return "[session " + std::to_string(s.id) + "] S1 "; };
        const bool shared = shared_absolute(s);
        for (auto& [player, entry]: s.lateness) {
            auto& meter = entry.meter;
            const auto decision = meter.on_tick(tick, shared);
            if (decision.action == lateness_action::raise || decision.action == lateness_action::lower) {
                const bool raise = decision.action == lateness_action::raise;
                const std::string text = std::string(raise ? "raise" : "lower")
                    + " player=" + std::to_string(player) + " tick=" + std::to_string(tick)
                    + " k=" + std::to_string(decision.k)
                    + " rule=" + decision.rule
                    + " streak=" + std::to_string(decision.streak)
                    + " offset=" + std::to_string(meter.offset());
                // Step JNL: the decision as a record (its route: the lead
                // record, or the lateness note, says what became of it).
                s.journal.stat(tick, bmmo::session::stat_kind::lateness,
                               {player, tick, raise ? 1 : 0, decision.k, decision.rule, decision.streak, meter.offset(),
                                config_.lead_adjust ? "lead" : "observe"});
                if (config_.lead_adjust) {
                    apply_lead_decision(s, player, decision, text);
                } else {
                    log(prefix() + text + " (observe only: nothing sent)");
                    // The box keeps it too, so a journal read offline shows where
                    // the lead would have moved.  A note changes no replay.
                    if (s.journal.is_open() && !s.journal.capped()) s.journal.note(tick, "lateness: " + text);
                }
            } else if (decision.action == lateness_action::give_up) {
                log(prefix() + "gave-up player=" + std::to_string(player) + " tick=" + std::to_string(tick)
                    + ": two raises did not restore its arrivals; no decision until its next assignment");
            }
        }
        if (tick % kLatenessSummaryTicks != 0) return;
        for (const auto& [player, entry]: s.lateness) {
            const auto& meter = entry.meter;
            std::string text = "lateness player=" + std::to_string(player) + " tick=" + std::to_string(tick)
                + " state=" + bmmo::session::lateness_state_name(meter.state())
                + " samples=" + std::to_string(meter.samples_total())
                + " offset=" + std::to_string(meter.offset())
                + " streak=" + std::to_string(meter.raise_streak()) + "/" + std::to_string(meter.lower_streak());
            const auto& arrival = s.arrivals.at(player);
            text += " baseline=" + (arrival.baseline.frozen() ? fixed2(arrival.baseline.value()) : "none")
                + " L-q50=" + fixed2(meter.relative_quantile(.5)) + " L-q90=" + fixed2(meter.relative_quantile(.9))
                + " Lprime-q50=" + fixed2(meter.minority_quantile(.5)) + " Lprime-q90=" + fixed2(meter.minority_quantile(.9))
                + " slack-q10=" + fixed2(meter.slack_quantile(.1)) + " slack-q50=" + fixed2(meter.slack_quantile(.5))
                + " misses=" + std::to_string(meter.relative_misses()) + "/" + std::to_string(meter.minority_misses())
                + "/" + std::to_string(meter.absolute_misses()) + " shared=" + (shared ? "yes" : "no");
            if (config_.lead_adjust) {
                const auto l = s.leads.find(player);
                if (l != s.leads.end()) {
                    const auto& lead = l->second;
                    text += std::string(" lead: caps=") + (lead.cap_lead ? "lead" : "none")
                          + (lead.rewinds_sectors ? "+sector-rewind" : "")
                          + " assigned=" + std::to_string(lead.assigned_lead)
                          + " rtt=" + (lead.have_rtt ? std::to_string(lead.rtt_ms) : std::string("?"))
                          + " sent=" + std::to_string(lead.sent) + " acked=" + std::to_string(lead.acked)
                          + " observed=" + std::to_string(lead.observed) + " capped=" + std::to_string(lead.capped)
                          + " declined=" + std::to_string(lead.declined)
                          + (lead.outstanding ? " outstanding=" + std::to_string(lead.id) : std::string())
                          + lead_sector_text(lead, s.world->tick_index())
                          + " sector-bound=" + std::to_string(bmmo::session::lead_sector_bound(lead, bmmo::session::kLeadCapTicks,
                              s.world->tick_index(), s.players.size(), s.union_complete()))
                          + " union=" + std::to_string(s.requested_sector_count()) + "/" + std::to_string(s.world->level_sector_count())
                          + (meter.at_cap() ? " at-cap" : "");
                }
            }
            log(prefix() + text);
        }
    }

    // Late-player design 2.2-2.3 (runner_config::lead_adjust).  A decision for
    // a client that declared CAP_LEAD is sent: a raise first resets the
    // player's input buffer over [N, E) with the substitute frozen, which
    // changes nothing in the world (those ticks are substituted the way a
    // missing frame always is) and so nothing a journal replay needs to know.
    // Without CAP_LEAD the decision stays pending, unacknowledged, so the
    // player gets this one logged decision per assignment and nothing is
    // sent.
    void session_runner::apply_lead_decision(session_state& s, uint32_t player,
                                             const bmmo::session::lateness_decision& d, const std::string& text) {
        using bmmo::session::lead_route;
        const std::string prefix = "[session " + std::to_string(s.id) + "] S1 ";
        auto meter = s.lateness.find(player);
        auto buffer = s.inputs.find(player);
        if (meter == s.lateness.end() || buffer == s.inputs.end() || !s.world) return;
        auto& lead = s.leads[player];
        const uint32_t next_tick = s.world->tick_index();
        const bool complete = s.union_complete();
        const int64_t sector_bound = bmmo::session::lead_sector_bound(lead, d.k, next_tick, s.players.size(), complete);
        const std::string sector_text = lead_sector_text(lead, next_tick)
            + " sector-bound=" + std::to_string(sector_bound)
            + " union=" + std::to_string(s.requested_sector_count()) + "/" + std::to_string(s.world->level_sector_count());
        const auto plan = bmmo::session::lead_decide(true, lead, meter->second.meter, d, next_tick, buffer->second,
                                                   s.players.size(), complete);
        const bool recording = s.journal.is_open() && !s.journal.capped();
        if (plan.route == lead_route::observe) {
            log(prefix + text + " (no CAP_LEAD from this client: nothing sent)");
            if (recording) s.journal.note(next_tick, "lateness: " + text + " (no CAP_LEAD)");
            return;
        }
        if (plan.route == lead_route::declined || plan.route == lead_route::deferred) {
            const bool declined = plan.route == lead_route::declined;
            log(prefix + text + (declined ? " declined" : " deferred") + ": the " + (plan.binding ? plan.binding : "?")
                + " cap leaves nothing of it (caps " + (plan.cap ? plan.cap : "?")
                + ", assigned " + std::to_string(lead.assigned_lead)
                + ", offset " + std::to_string(meter->second.meter.offset())
                + sector_text
                + (declined ? "); no further raise this assignment"
                            : "); no decision before tick " + std::to_string(meter->second.meter.cooldown_until())));
            if (recording)
                s.journal.note(next_tick, "lateness: " + text + (declined ? " declined at the cap" : " deferred by the sector margin"));
            return;
        }
        if (plan.route != lead_route::send) return;
        std::string line = "lead player=" + std::to_string(player) + " id=" + std::to_string(d.id)
            + " k=" + std::to_string(plan.k) + (plan.k != plan.decided_k ? " decided=" + std::to_string(plan.decided_k) : std::string())
            + (plan.cap ? std::string(" cap=") + plan.cap + " binding=" + plan.binding : std::string())
            + " N=" + std::to_string(next_tick) + " held-from=" + std::to_string(plan.held_from)
            + " E=" + std::to_string(plan.effective)
            + " c-est=" + (plan.have_client_tick ? std::to_string(plan.client_tick) : std::string("?"))
            + " rtt=" + (lead.have_rtt ? std::to_string(lead.rtt_ms) : std::string("?"))
            + " held-source=" + (plan.held_source == bmmo::session::INPUT_SOURCE_DEFAULT ? std::string("default")
                                                                                      : std::to_string(plan.held_source))
            + " dropped=" + std::to_string(plan.dropped) + " epoch=" + std::to_string(meter->second.meter.base());
        log(prefix + text + "; " + line + sector_text);
        if (recording)
            s.journal.stat(next_tick, bmmo::session::stat_kind::lead,
                           {player, d.id, plan.k, plan.decided_k, plan.cap ? plan.cap : "", plan.binding ? plan.binding : "",
                            next_tick, plan.held_from, plan.effective, plan.dropped, meter->second.meter.base(),
                            sector_bound});
        // Design 2.3 (S3): the reset is in the box as a note only; the
        // range's frames are journaled with flag 0 as every substitute is.
        if (recording)
            s.journal.note(next_tick, "lead: p" + std::to_string(player) + " " + (plan.k > 0 ? "+" : "")
                           + std::to_string(plan.k) + " at " + std::to_string(next_tick) + ", effective "
                           + std::to_string(plan.effective) + "; buffer reset dropped " + std::to_string(plan.dropped)
                           + " frames");
        if (callbacks_.on_lead) {
            lead_notice notice;
            notice.session = s.id;
            notice.player = player;
            notice.id = d.id;
            notice.k = plan.k;
            notice.held_from = plan.held_from;
            notice.effective = plan.effective;
            notice.held = plan.held;
            notice.held_source = plan.held_source;
            notice.epoch = meter->second.meter.base();
            callbacks_.on_lead(notice);
        }
    }

    std::vector<bmmo::session::quorum_member> session_runner::quorum_members(const session_state& s,
                                                                          uint32_t tick) const {
        std::vector<bmmo::session::quorum_member> members;
        for (const auto& [player, buffer]: s.inputs) {
            const auto& entry = s.arrivals.at(player);
            bmmo::session::quorum_member m;
            m.player = player;
            m.ready = s.ready.count(player) != 0;
            m.has_baseline = entry.baseline.frozen();
            m.baseline = entry.baseline.value();
            m.has = buffer.has(tick);
            m.settled = buffer.settled(tick);
            m.held = buffer.held(tick) || buffer.reanchored(tick);
            m.exempt = m.held || (m.settled && !m.has);
            const auto patience = s.patience.find(player);
            m.waived = config_.patience
                ? patience != s.patience.end() && patience->second.waiver.waived() : entry.waived;
            m.counted = m.ready && m.has_baseline && !m.exempt && !m.waived;
            if (const auto* frame = entry.ring.find(tick)) {
                m.has = true;
                m.ns = m.baseline - bmmo::session::lateness_slack_ticks(s.scheduler.deadline(tick), frame->seen);
            }
            members.push_back(m);
        }
        return members;
    }

    void session_runner::observe_quorum_arrival(session_state& s, uint32_t player, uint32_t tick) {
        auto& entry = s.arrivals.at(player);
        const auto patience = s.patience.find(player);
        if (config_.patience ? patience == s.patience.end() || !patience->second.waiver.waived() : !entry.waived)
            return;
        if (tick < entry.baseline.epoch()) return;
        for (const auto& past: s.quorum_history) {
            if (past.tick != tick) continue;
            auto members = past.members;
            size_t p = members.size();
            double latest = 0;
            for (size_t i = 0; i < members.size(); ++i) {
                auto& m = members[i];
                if (m.player == player) {
                    p = i;
                    m.waived = false;
                    m.counted = m.ready && m.has_baseline && !m.exempt;
                }
                const auto other = s.arrivals.find(m.player);
                if (other == s.arrivals.end()) continue;
                if (const auto* frame = other->second.ring.find(tick)) {
                    m.has = true;
                    m.ns = m.baseline - bmmo::session::lateness_slack_ticks(s.scheduler.deadline(tick), frame->seen);
                }
                if (m.has) latest = std::max(latest, m.ns - m.baseline);
            }
            if (p < members.size() && members[p].has) {
                const double lead = bmmo::session::quorum_patience(members, p, latest).lead();
                const double slack = members[p].baseline - members[p].ns;
                if (config_.patience) patience->second.waiver.sample(slack, lead);
                else if (slack >= lead) entry.waived = false;
            }
            return;
        }
    }

    void session_runner::observe_quorum(session_state& s, uint32_t tick,
                                       const std::vector<bmmo::session::quorum_member>& members, clock::time_point at) {
        const double stepped = config_.patience
            ? -bmmo::session::lateness_slack_ticks(s.scheduler.deadline(tick), at)
            : bmmo::session::quorum_step_time(members);
        std::vector<double> normalized;
        // The --arrival-trace line, built only under it (step DCL: every tick).
        std::string trace = config_.arrival_trace ? "[session " + std::to_string(s.id) + "] S1 arrival tick=" + std::to_string(tick)
                                                  : std::string();
        size_t counted = 0;
        for (size_t i = 0; i < members.size(); ++i) {
            const auto& m = members[i];
            if (m.counted) ++counted;
            if (!m.ready || m.exempt) continue;
            ++s.quorum_member_ticks;
            if (m.has_baseline && m.has) normalized.push_back(m.ns);
            if ((!m.has || m.ns - m.baseline > stepped) && stepped < 0) {
                const auto timer = bmmo::session::quorum_patience(members, i, stepped);
                if (m.waived) ++s.quorum_waived;
                else if (timer.last >= timer.wide) ++s.quorum_last;
                else ++s.quorum_wide;
                if (config_.patience) {
                    auto& patience = s.patience[m.player];
                    patience.timer = m.waived ? "waiver" : (timer.last >= timer.wide ? "M" : "M2");
                    if (!m.waived) ++(timer.last >= timer.wide ? patience.cut_last : patience.cut_wide);
                }
                if (!config_.patience) s.arrivals.at(m.player).waived = true;
            } else if (!config_.patience && (!m.has || m.ns > m.baseline)) {
                s.arrivals.at(m.player).waived = true;
            }
            if (config_.arrival_trace)
                trace += " player=" + std::to_string(m.player) + " slack="
                    + (m.has ? std::to_string(m.baseline - m.ns) : "missing")
                    + " baseline=" + std::to_string(m.baseline) + " waived=" + std::to_string(m.waived);
        }
        s.quorum_history.push_back({tick, members});
        if (s.quorum_history.size() > 256) s.quorum_history.pop_front();
        for (const auto& m: members) if (m.has) observe_quorum_arrival(s, m.player, tick);
        if (normalized.size() >= 2) {
            std::sort(normalized.begin(), normalized.end());
            s.quorum_gap.push_back(normalized.back() - normalized[normalized.size() - 2]);
        }
        if (config_.arrival_trace) log(trace + " counted=" + std::to_string(counted));
        if (++s.quorum_ticks % (10 * bmmo::session::TICK_RATE) != 0) return;
        const auto quantiles = [](const std::vector<double>& values) {
            return std::to_string(bmmo::session::lateness_quantile(values, .5)) + "/"
                + std::to_string(bmmo::session::lateness_quantile(values, .95)) + "/"
                + std::to_string(bmmo::session::lateness_quantile(values, .99)) + "/"
                + std::to_string(bmmo::session::lateness_quantile(values, 1));
        };
        log("[session " + std::to_string(s.id) + "] S1 quorum tick=" + std::to_string(tick)
            + " counted=" + std::to_string(counted) + " member-ticks=" + std::to_string(s.quorum_member_ticks)
            + (config_.patience ? " cut-M=" : " would-cut-M=") + std::to_string(s.quorum_last)
            + (config_.patience ? " cut-M2=" : " would-cut-M2=") + std::to_string(s.quorum_wide)
            + (config_.patience ? " cut-waiver=" : " would-cut-waiver=") + std::to_string(s.quorum_waived)
            + " gap=" + quantiles(s.quorum_gap)
            + " seen-at=" + quantiles(s.arrival_queue)
            + " step-lag-ms=" + quantiles(s.step_lag_ms)
            + " after-deadline-ms=" + quantiles(s.after_deadline_ms) + " after-deadline=" + std::to_string(s.after_deadline_ms.size())
            + " quantiles=p50/p95/p99/max");
        for (auto& [player, entry]: s.arrivals) {
            log("[session " + std::to_string(s.id) + "] S1 quorum player=" + std::to_string(player)
                + " tick=" + std::to_string(tick) + " baseline=" + std::to_string(entry.baseline.value())
                + " samples=" + std::to_string(entry.baseline.samples()) + " slack-q50="
                + std::to_string(bmmo::session::lateness_quantile(entry.slack, .5))
                + " n-q50=" + std::to_string(bmmo::session::lateness_quantile(entry.n, .5))
                + " n-q90=" + std::to_string(bmmo::session::lateness_quantile(entry.n, .9)));
            entry.n.clear();
            entry.slack.clear();
        }
        s.quorum_member_ticks = s.quorum_last = s.quorum_wide = s.quorum_waived = 0;
        s.quorum_gap.clear();
        s.arrival_queue.clear();
        s.step_lag_ms.clear();
        s.after_deadline_ms.clear();
    }

    std::vector<bmmo::session::patience_member> session_runner::patience_members(const session_state& s,
                                                                               uint32_t tick) const {
        std::vector<bmmo::session::patience_member> members;
        members.reserve(s.inputs.size());
        if (config_.patience) {
            const auto quorum = quorum_members(s, tick);
            members.assign(quorum.begin(), quorum.end());
            return members;
        }
        for (const auto& [player, buffer]: s.inputs) {
            bmmo::session::patience_member m;
            m.has = buffer.has(tick);
            // A lead reset's held range (lead_adjust), or ticks a resync's
            // or a late joiner's base skipped (plan step 20): nothing comes
            // for either, so the session does not wait for their
            // deadlines while another member's frame paces it.  Without
            // either this is false and the test is the old has-only rule.
            m.held = buffer.held(tick) || buffer.reanchored(tick);
            members.push_back(m);
        }
        return members;
    }

    // Every 660 ticks with patience on, one line per player: the quorum,
    // whether it is waived, and what patience cost it -
    // the ticks it was substituted because the session stepped early without
    // it, how many of those frames then beat the deadline, i.e. would have
    // been taken fresh without patience (split by patience proper and the
    // waiver), and how many of its events patience made late.  The A0j arm
    // reads deadline-would-take to judge the margin.  The counters are
    // cumulative; a `final=` line closes them when the player leaves or the
    // session ends, so nothing after the last 660-tick line is lost.
    void session_runner::report_patience(session_state& s, uint32_t tick, const char* final_reason,
                                         const uint32_t* only) {
        if (final_reason == nullptr && tick % kLatenessSummaryTicks != 0) return;
        const auto members = !s.quorum_history.empty() && s.quorum_history.back().tick == tick
            ? s.quorum_history.back().members : quorum_members(s, tick);
        const auto counted = std::count_if(members.begin(), members.end(), [](const auto& member) { return member.counted; });
        const session_state::patience_entry none{};
        for (const auto& [player, buffer]: s.inputs) {
            if (only != nullptr && *only != player) continue;
            const auto it = s.patience.find(player);
            const auto& e = it == s.patience.end() ? none : it->second;
            log("[session " + std::to_string(s.id) + "] S1 patience player=" + std::to_string(player)
                + " tick=" + std::to_string(tick) + " M=" + fixed2(bmmo::session::kQuorumLastMargin)
                + " M2=" + fixed2(bmmo::session::kQuorumWideMargin) + " counted=" + std::to_string(counted)
                + " timer=" + e.timer + " cut-M=" + std::to_string(e.cut_last)
                + " cut-M2=" + std::to_string(e.cut_wide)
                + " waived=" + (e.waiver.waived() ? "1" : "0")
                + " waivers=" + std::to_string(e.waiver.episodes())
                + " cut=" + std::to_string(e.cut_patience + e.cut_waiver)
                + " (patience " + std::to_string(e.cut_patience) + ", waiver " + std::to_string(e.cut_waiver) + ")"
                + " deadline-would-take=" + std::to_string(e.taken_patience + e.taken_waiver)
                + " (patience " + std::to_string(e.taken_patience) + ", waiver " + std::to_string(e.taken_waiver) + ")"
                + " late-events=" + std::to_string(e.late_events)
                + " early-steps=" + std::to_string(s.early_steps)
                + (final_reason != nullptr ? std::string(" final=") + final_reason : std::string()));
        }
    }

    // Once per session when it starts ticking, on either start path (the last
    // member ready, or the last unready member gone).
    void session_runner::log_patience_on(const session_state& s) {
        if (!config_.patience) return;
        log("[session " + std::to_string(s.id) + "] S1 patience on: a player is waited for until "
            "the quorum, M=" + fixed2(bmmo::session::kQuorumLastMargin)
            + " M2=" + fixed2(bmmo::session::kQuorumWideMargin)
            + ", with the streak waiver and the pacing floor (late-player design 2.6)");
    }

    bmmo::session::patience_verdict session_runner::step_verdict(const session_state& s,
                                                                 const std::vector<bmmo::session::patience_member>& members,
                                                                 uint32_t tick, clock::time_point at) const {
        const auto judged = at - kStepGrace;
        const auto deadline = s.scheduler.deadline(tick);
        return bmmo::session::patience_step_test(members, judged >= deadline,
                config_.patience ? bmmo::session::lateness_slack_ticks(deadline, judged) : 0.0,
                config_.patience, bmmo::session::kQuorumLastMargin, bmmo::session::kQuorumWideMargin);
    }

    std::optional<clock::time_point> session_runner::step_instant(const session_state& s) const {
        if (!s.running || s.failed || !s.world || !s.scheduler.started()) return std::nullopt;
        const uint32_t tick = s.world->tick_index();
        const auto verdict = step_verdict(s, patience_members(s, tick), tick, logical_);
        if (verdict.step) return logical_;
        const auto deadline = s.scheduler.deadline(tick) + kStepGrace;
        if (!verdict.wait) return std::max(deadline, logical_);
        // A microsecond past the threshold, so the test there passes.
        const auto patience = logical_ + std::chrono::microseconds(
                static_cast<int64_t>(std::ceil(verdict.wait_ticks * bmmo::session::TICK_MICROS)) + 1);
        return std::min(patience, std::max(deadline, logical_));
    }

    void session_runner::step_session(session_state& s) {
        const uint32_t tick = s.world->tick_index();
        const auto at = logical_;
        // With patience off this is the rule the runner always had: every
        // buffer has its frame, or the deadline passed.
        const auto members = patience_members(s, tick);
        for (auto& [player, entry]: s.arrivals)
            if (entry.baseline.timeout(tick, at))
                log("[session " + std::to_string(s.id) + "] S1 quorum player=" + std::to_string(player)
                    + " baseline-start=timeout epoch=" + std::to_string(entry.baseline.epoch()));
        if (config_.test_clock_skew.enabled() && !s.skew_ended) {
            const auto& fault = config_.test_clock_skew;
            const std::string prefix = "[session " + std::to_string(s.id) + "] S1 clock-skew ";
            if (!s.skew_began && tick >= fault.tick) {
                s.skew_began = true;
                s.skew_started = at;
                s.scheduler.inject_clock_skew(at, fault);
                {
                    std::lock_guard lk(view_mutex_);
                    views_[s.id].clock_fault.begin(at, fault);
                }
                log(prefix + "begin tick=" + std::to_string(tick) + " ms=" + std::to_string(fault.ms)
                    + " percent=" + std::to_string(fault.percent));
            }
            if (s.skew_began && !s.skew_peaked && at - s.skew_started >= std::chrono::milliseconds(fault.ms)) {
                s.skew_peaked = true;
                log(prefix + "recover tick=" + std::to_string(tick));
            }
            if (s.skew_began && !s.skew_ended && at - s.skew_started >= std::chrono::milliseconds(2 * fault.ms)) {
                s.skew_ended = true;
                log(prefix + "end tick=" + std::to_string(tick));
            }
        }
        // A member whose patience is still ahead (another one's passed, or
        // the skew moved the deadline): step_instant names the next instant.
        const auto verdict = step_verdict(s, members, tick, at);
        if (!verdict.step) return;
        const auto observed = quorum_members(s, tick);
        if (verdict.early) {
            // Stepped before the deadline without some frames: remember
            // which, so a frame that still beats the deadline is counted as
            // one patience cut off.
            ++s.early_steps;
            s.early_ticks.push_back(tick);
            if (s.early_ticks.size() > 256) s.early_ticks.pop_front();
            size_t i = 0;
            for (const auto& [player, buffer]: s.inputs) {
                const auto& m = members[i++];
                // Not ready yet: nothing was ever coming for it.
                if (m.settled || !s.ready.count(player)) continue;
                auto& entry = s.patience[player];
                ++(m.waived ? entry.cut_waiver : entry.cut_patience);
                entry.cut.emplace_back(tick, m.waived);
                if (entry.cut.size() > 256) entry.cut.pop_front();
            }
        }
        // Step R12: each member's wait at this step (lateness.hpp
        // server_wait_ticks), from the same view the test just passed: how
        // much longer it would have held this tick for that member's missing
        // frame.
        {
            const double to_deadline = bmmo::session::lateness_slack_ticks(s.scheduler.deadline(tick), at - kStepGrace);
            s.step_waits.assign(members.size(), 0.0);
            for (size_t i = 0; i < members.size(); ++i) {
                bool paced = false;
                for (size_t k = 0; k < members.size(); ++k)
                    if (k != i && members[k].has) { paced = true; break; }
                const double lead = config_.patience
                    ? bmmo::session::quorum_patience(members, i, -to_deadline).lead() : 0.0;
                s.step_waits[i] = bmmo::session::server_wait_ticks(to_deadline, members[i], config_.patience, paced, lead);
            }
        }
        {
            const auto started = clock::now();
            // The real time this step runs after its step instant (only
            // meaningful on the real clock).
            s.step_lag_ms.push_back(ms_of(started - at));
            // Step B2SW: the harness's stall (BMMO_SESSION_STALL), inside the
            // step's timing as a slow step would be.
            if (!debug_stalls_.empty())
                if (const auto stall = debug_stalls_.find(tick); stall != debug_stalls_.end()) {
                    const uint32_t ms = stall->second;
                    debug_stalls_.erase(stall);
                    log("[session " + std::to_string(s.id) + "] debug stall: the step of tick " + std::to_string(tick)
                        + " held " + std::to_string(ms) + " ms (BMMO_SESSION_STALL)");
                    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                }
            step(s);
            observe_quorum(s, tick, observed, at);
            observe_relative(s, tick, at);
            s.step_waits.clear();
            s.step_us.push_back(static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - started).count()));
            // Every 10 s of ticks: the step's cost, the budget being one tick
            // (15.15 ms) per tick.
            if (s.step_us.size() >= 10 * bmmo::session::TICK_RATE) {
                std::vector<uint32_t> v;
                v.swap(s.step_us);
                std::sort(v.begin(), v.end());
                s.journal.stat(tick, bmmo::session::stat_kind::step,
                               {tick + 1 - v.size(), tick, v[v.size() / 2], v[v.size() * 99 / 100], v.back()});
                log("[session " + std::to_string(s.id) + "] step time over ticks " + std::to_string(tick + 1 - v.size())
                    + ".." + std::to_string(tick) + ": p50 " + std::to_string(v[v.size() / 2]) + " us, p99 "
                    + std::to_string(v[v.size() * 99 / 100]) + " us, max " + std::to_string(v.back()) + " us");
            }
        }
        if (s.running) {
            observe_lateness(s, tick);
            if (config_.patience) report_patience(s, tick);
        }
        publish_state(s);
    }

    // Step K4b: the commands and the steps in logical order.  The next thing
    // done is the earliest of the next command (its stamp) and the earliest
    // step instant; a step is taken only once every command stamped up to it
    // is in the queue - one stamped after it is queued, or the handover mark
    // has passed it - so when this thread gets to it never changes what it
    // does, only when the results go out.
    void session_runner::run() {
        bmmo::net::set_thread_rank(1);   // step T1c: after the network loop in a step's sends
        std::unique_lock lk(mutex_);
        while (!stopping_) {
            // No network thread (the tests, the SimTool): the clock is the mark.
            if (!callbacks_.request_poll) mark_ = std::max(mark_, clock_->now(bmmo::session::clock_site::runner_self_mark));
            // The sessions are this thread's own; mutex_ guards the queue.
            session_state* due = nullptr;
            clock::time_point due_at{};
            for (auto& [id, sp]: sessions_) {
                if (!sp) continue;
                if (const auto at = step_instant(*sp); at && (!due || *at < due_at)) {
                    due = sp.get();
                    due_at = *at;
                }
            }
            const auto move = bmmo::session::next_logical_move(
                    commands_.empty() ? std::nullopt : std::optional(commands_.front().stamp),
                    due ? std::optional(due_at) : std::nullopt, mark_);
            if (move == bmmo::session::logical_move::command) {
                auto next = std::move(commands_.front());
                commands_.pop_front();
                lk.unlock();
                jitter();
                logical_ = std::max(logical_, next.stamp);
                next.run();
                run_deferred();
                // What the network thread reads of a session (running, the
                // leaving horizon) as of this command.
                for (const auto& [id, sp]: sessions_)
                    if (sp) publish_state(*sp);
                lk.lock();
                continue;
            }
            if (move == bmmo::session::logical_move::step) {
                lk.unlock();
                jitter();
                logical_ = std::max(logical_, due_at);
                step_session(*due);
                lk.lock();
                continue;
            }
            // Step K4c: the waits go through the clock (a virtual one ends them
            // at their time); a post, a mark or the stop ends them early.
            const uint64_t seen = changes_;
            const auto changed = [&] { return changes_ != seen || stopping_; };
            if (move == bmmo::session::logical_move::idle) {
                clock_->wait_until(bmmo::session::clock_site::runner_wait, wake_, lk,
                                   std::chrono::steady_clock::time_point::max(), changed);
                continue;
            }
            // A step instant the mark has not passed: wait for it in real
            // time, then ask the network thread for a receive pass (its mark
            // answers); a post wakes this thread meanwhile.
            const auto now = clock_->now(bmmo::session::clock_site::runner_wait);
            if (now < due_at) {
                clock_->wait_until(bmmo::session::clock_site::runner_wait, wake_, lk, due_at, changed);
                continue;
            }
            if (poll_asked_ < due_at) {
                poll_asked_ = due_at;
                lk.unlock();
                callbacks_.request_poll();
                lk.lock();
                continue;
            }
            clock_->wait_for(bmmo::session::clock_site::runner_wait, wake_, lk, std::chrono::milliseconds(5), changed);
        }
        lk.unlock();
        // A session still running when the server goes down says so in its box
        // rather than just stopping mid-file.
        for (auto& [id, sp]: sessions_) {
            if (!sp) continue;
            if (config_.patience && sp->running && sp->world)
                report_patience(*sp, sp->world->tick_index(), "server stopped");
            if (sp->world) sp->watch.end(sp->world->tick_index());
            sp->journal.note(sp->world ? sp->world->tick_index() : 0, "end: server stopped");
        }
        sessions_.clear();
    }
}

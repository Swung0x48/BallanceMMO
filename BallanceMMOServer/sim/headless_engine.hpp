#pragma once

// Headless instance of the original game: the statically linked Ballanced
// engine with the NULL rasterizer, a silent sound manager and a scriptable
// input manager.  It loads base.cmo and runs the retail scripts exactly like
// the Player does, one fixed 1/66 s behaviour frame per tick().
//
// The host makes, runs and closes worlds in turn, on one thread. Create and
// close between calls only, with every world idle. The first engine registers
// the plugins before any context is created. A failed load or either order of
// closing contexts leaves the plugins alive until the last engine is gone.
// All live worlds must use the same game directory.

#include "update_view.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include <ivu_region.hxx>
#include <ivu_x87.hxx>
#include <entity/session.hpp>
#include <game/menu_driver.hpp>

class CKContext;
class InterfaceManager;
class CKTimeManager;
class CKRenderContext;
class CKIpionManager;
class CKBeObject;
class CKDataArray;
class BtsHostAccess;   // Ballance TAS Studio savestates: the tick count (common patch 0009)

namespace bmmo::sim {
    struct engine_options {
        std::filesystem::path game_root;      // directory containing base.cmo
        std::string composition = "base.cmo";
        int width = 1024;
        int height = 768;
        bool explosion_random = true;
        bool verbose = false;
        // Ballance TAS Studio (docs/engine.md 10): accuracy switches, applied to the context by create(); the defaults
        // are the Studio's default run.
        int screen_mode_rows = 0;         // rows TT List ScreenModes writes; 0: one per mode of the NULL rasterizer
        bool default_mat_at_load = true;  // the render manager's Default Mat is made when the composition loads
        // Step CMAP: a custom map (a level file outside the slots, the arena) loaded into the requested slot
        // instead of the slot's own file - the slot still picks the ball, music and sky (game/custom_map.hpp).
        // Empty: the slot's file.  Fixed for the engine's life.
        std::filesystem::path map_file;
        // A pure simulation has no view. Opt in before loading for camera
        // and pickup feedback, or for all transforms before presentation.
        view_update view = view_update::off;
        // A presenter owns the draw decision and handles any skipped frames.
        void* (*make_window)(int& width, int& height) = nullptr;
        void (*present)(class headless_engine&) = nullptr;
        std::function<void(const std::string&)> log;  // optional sink
    };

    class headless_engine {
    public:
        static std::unique_ptr<headless_engine> create(const engine_options& options,
                                                       std::string& error);
        ~headless_engine();
        headless_engine(const headless_engine&) = delete;
        headless_engine& operator=(const headless_engine&) = delete;

        // Hold a turn around a batch of calls, including direct calls through context()
        // or physics(). Scopes on the same engine nest. Finish the turn before destroying
        // the engine or handing it to another thread. Worlds must never overlap.
        class turn {
        public:
            explicit turn(headless_engine& engine);
            ~turn();
            turn(const turn&) = delete;
            turn& operator=(const turn&) = delete;
        private:
            IVP_Region_Scope region_;   // what physics allocates is this world's
            headless_engine* owner_ = nullptr;
            IVP_X87_Control previous_{};
            bool had_selection_ = false;
        };
        [[nodiscard]] turn enter() { return turn(*this); }

        // Loads the composition (base.cmo) the same way BallancePlayer does and
        // starts playing.  The retail Default Level script then boots the menu.
        bool load_composition(std::string& error);
        // Runs exactly one behaviour frame with the fixed delta.
        bool tick(std::string& error);
        // A wait returned before Process began the frame. Retry only that call.
        void set_process_wait(int status, std::function<bool(std::string&)> resolve);
        // Same frame, executed block by block through the CK debug stepper;
        // `on_step` sees every executed script/behaviour (diagnostics only).
        bool tick_debug(const std::function<void(const std::string& script, const std::string& block,
                                                 const std::string& sub_block, int action)>& on_step,
                        std::string& error);
        // Starts a level through the retail menus (game/menu_driver.hpp);
        // advanced by tick() until the level is selected.  Query with
        // level_request().
        void request_level(int level);
        const bmmo::game::level_request& level_request() const { return level_request_; }
        // Direct path: CurrentLevel[0,0] = level, "Load Level" -> Level.  The
        // menus stay active; only for experiments.
        bool load_level(int level, std::string& error);
        bool send_message(const std::string& message, CKBeObject* target, std::string& error);

        // Scriptable keyboard for the null input manager (CKKEY_* codes,
        // KS_PRESSED / KS_RELEASED semantics like the retail manager).
        void set_key(unsigned key, bool down);
        // Verbatim 256-byte keyboard buffer (a recorded retail frame).
        void set_keyboard_state(const unsigned char* keys);
        void clear_keys();
        // The behaviour frame's length in ms (0, the default: the session's fixed tick).  A TAS replay sets each
        // frame's own, as TASSupport sets the time manager's delta.
        void set_frame_ms(float ms) { frame_ms_ = ms; }
        // Optional replacement for the default game edits. The first call has
        // the resolved composition name, each subsequent file passes null.
        using load_handler = std::function<std::string(CKContext&, const char*)>;
        static bool apply_player_edits(CKContext& context, const char* file, int language, bool skip_opening);
        void set_load_handler(load_handler handler);
        void file_loaded();
        // load_level resets the x87 model to 24 bits (BMMO hosts do at every level load, TASX).  FALSE keeps the
        // world's state across loads (24 bits only until the world's first hull, then 64): a TAS replay
        // needs it, or every VxMath / CK2_3D operation before the level's first hull runs at the wrong precision.
        void set_reset_precision_on_load(bool on) { reset_precision_on_load_ = on; }

        view_update view_mode() const { return options_.view; }
        CKRenderContext* render_context() const { return render_; }
        uint64_t ticks() const { return ticks_; }
        CKContext* context() const { return context_; }
        CKTimeManager* time_manager() const { return time_; }
        CKIpionManager* physics() const;
        CKBeObject* level_object() const;
        CKDataArray* data_array(const char* name) const;
        void log(const std::string& text) const;

    private:
        IVP_Region* region() const;
        headless_engine();
        bool finish_load(const std::string& resolved_file, std::string& error);
        bool retry_process(int status, std::string& error);
        void finish_tick();
        void drain_player_commands();
        void advance_level_request();
        // Step CMAP: points Load LevelXX's file prefix at a copy of options_.map_file named as `level`'s slot
        // file (game/custom_map.hpp); false with `error` when it cannot.
        bool redirect_level_file(int level, std::string& error);

        IVP_X87_Control control_{IVP_X87_Arithmetic::PRECISION_24, IVP_X87_Arithmetic::ROUND_NEAREST};
        bool entered_ = false;
        engine_options options_;
        CKContext* context_ = nullptr;
        CKTimeManager* time_ = nullptr;
        CKRenderContext* render_ = nullptr;
        // Found once: the managers live as long as the context.
        InterfaceManager* interface_ = nullptr;
        unsigned char* keyboard_ = nullptr;
        void* game_info_ = nullptr;
        uint64_t ticks_ = 0;
        float frame_ms_ = 0.0f;
        load_handler on_load_;
        int wait_status_ = 0;
        std::function<bool(std::string&)> resolve_wait_;
        bool composition_loaded_ = false;
        bool reset_precision_on_load_ = true;
        bool startup_acquired_ = false;
        bmmo::game::level_request level_request_;
        bool map_redirect_pending_ = false;   // step CMAP: a custom map's request not redirected yet
        int map_redirect_waited_ = 0;
        friend class ::BtsHostAccess;   // a savestate restore puts ticks_ back
    };
}

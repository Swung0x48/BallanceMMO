#if __has_include("CKViewUpdate.h")
#include "CKViewUpdate.h"
#endif

#include "VxFPUControlWord.h"
#include "headless_engine.hpp"
#include "null_managers.hpp"

#include "CKAll.h"
#include "CKIpionManager.h"
#include "RCKRenderManager.h"
#include "InterfaceManager.h"

#include "bmmo_headless_plugin_registry.h"

#include "CKNewObjects.h"
#include "GameConfig.h"

#include <physics/physics_state.hpp>
#include <game/custom_map.hpp>
#include <utility/md5.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <utility>
#include <system_error>
#include <string_view>

bool EditScript(CKLevel*, const CGameConfig&, const char*);

namespace bmmo::sim {
    namespace {
        std::mutex g_startup_mutex;
        int g_startup_references = 0;

        bool register_static_plugins(std::string& error) {
            CKPluginManager* manager = CKGetPluginManager();
            if (!manager) {
                error = "CKStartUp did not create the plugin manager";
                return false;
            }
            const auto add = [&](const char* name, int (*count)(), CKPluginInfo* (*info)(int),
                                 CKDataReader* (*reader)(int), void (*declarations)(XObjectDeclarationArray*)) {
                const CKERROR result = manager->RegisterStaticPlugin(
                    const_cast<CKSTRING>(name), count, info, reader, declarations);
                if (result != CK_OK && result != CKERR_ALREADYPRESENT) {
                    error = std::string("failed to register static plugin ") + name
                          + ": " + std::to_string(result);
                    return false;
                }
                return true;
            };
            if (!add("BallanceMMO.NullInput", nullptr, null_input_manager_plugin_info, nullptr, nullptr)
                    || !add("BallanceMMO.NullSound", nullptr, null_sound_manager_plugin_info, nullptr, nullptr))
                return false;
            for (const auto& plugin: kHeadlessStaticPlugins)
                if (!add(plugin.name, plugin.get_info_count, plugin.get_info,
                         plugin.get_reader, plugin.register_declarations))
                    return false;
            return true;
        }

        bool acquire_startup(const std::filesystem::path& root, std::string& error) {
            std::lock_guard lock(g_startup_mutex);
            // Retail scripts open files relative to Bin. Never move a live world's working directory.
            std::error_code ec;
            const auto bin = root / "Bin";
            const auto& directory = std::filesystem::is_directory(bin, ec) ? bin : root;
            if (g_startup_references == 0) {
                std::filesystem::current_path(directory, ec);
                if (ec) {
                    error = "cannot set the game directory: " + ec.message();
                    return false;
                }
                const CKERROR result = CKStartUp();
                if (result != CK_OK) {
                    error = "CKStartUp failed: " + std::to_string(result);
                    return false;
                }
                if (!register_static_plugins(error)) {
                    CKShutdown();
                    return false;
                }
            } else if (!std::filesystem::equivalent(".", directory, ec)) {
                error = "live worlds must use the same game directory";
                return false;
            }
            ++g_startup_references;
            return true;
        }

        void release_startup() {
            std::lock_guard lock(g_startup_mutex);
            if (g_startup_references > 0 && --g_startup_references == 0) CKShutdown();
        }

        int find_render_engine(CKPluginManager* manager) {
            const int count = manager->GetPluginCount(CKPLUGIN_RENDERENGINE_DLL);
            for (int index = 0; index < count; ++index) {
                CKPluginEntry* entry = manager->GetPluginInfo(CKPLUGIN_RENDERENGINE_DLL, index);
                if (!entry) continue;
                CKPluginDll* dll = manager->GetPluginDllInfo(entry->m_PluginDllIndex);
                const char* name = dll && dll->m_DllFileName.CStr() ? dll->m_DllFileName.CStr() : "";
                if (std::string_view(name).find("CK2_3D") != std::string_view::npos) return index;
            }
            return count > 0 ? 0 : -1;
        }

        void add_path(CKPathManager* paths, int category, const std::filesystem::path& path) {
            std::error_code ignored;
            if (!std::filesystem::is_directory(path, ignored)) return;
            XString value(path.string().c_str());
            paths->AddPath(category, value);
        }

        // Scripts drive the Player through TT_InterfaceManager commands
        // (screen mode changes, quit...).  Headless: acknowledge and ignore.
        int player_command_handler(InterfaceManager*, const TTPlayerCommand& command, void* argument) {
            if (auto* engine = static_cast<headless_engine*>(argument))
                engine->log("ignored player command type " + std::to_string(command.type));
            return 1;
        }

        CKERROR log_redirect(CKUICallbackStruct& data, void* argument) {
            auto* engine = static_cast<headless_engine*>(argument);
            if (!engine) return CK_OK;
            if (data.Reason == CKUIM_OUTTOCONSOLE || data.Reason == CKUIM_OUTTOINFOBAR
                    || data.Reason == CKUIM_DEBUGMESSAGESEND) {
                // The retail navigation blocks complain every frame about the
                // parked retail ball (design 8.3); everything else is worth a line.
                if (data.ConsoleString && std::strncmp(data.ConsoleString, "You must Physicalize Ball_", 26) != 0)
                    engine->log(std::string("[CK] ") + data.ConsoleString);
            }
            return CK_OK;
        }

        // Tells the engine when a file was loaded: after its blocks' load callbacks, before any of its scripts runs.
        class load_watch: public CKBaseManager {
        public:
            load_watch(CKContext* context, headless_engine& engine)
                    : CKBaseManager(context, CKGUID(0x6b1d2f43, 0x51c0a7e9), const_cast<CKSTRING>("BMMO Load Watch")), engine_(engine) {
                context->RegisterNewManager(this);
            }
            CKDWORD GetValidFunctionsMask() override { return CKMANAGER_FUNC_PostLoad; }
            CKERROR PostLoad() override {
                engine_.file_loaded();
                return CK_OK;
            }
        private:
            headless_engine& engine_;
        };
    }

    bool headless_engine::apply_player_edits(CKContext& context, const char* file, int language, bool skip_opening) {
        CGameConfig config;
        config.langId = language;
        config.skipOpening = skip_opening;
        config.applyHotfix = true;
        config.fixLifeHud = false;
        return EditScript(context.GetCurrentLevel(), config, file);
    }

    headless_engine::headless_engine() {
        on_load_ = [this, scripts = CKNewObjects(CKCID_BEHAVIOR)](CKContext& context, const char* file) mutable {
            std::string warning;
            if (file && !apply_player_edits(context, file, 1, true))
                warning = "boot script hotfixes were not fully applied";
            if (options_.explosion_random) {
                const int count = bmmo::physics::install_random_block(&context, &scripts);
                if (count < 0) warning += " no Random prototype registered";
                if (count > 0) log("random block: " + std::to_string(count) + " instances patched");
            }
            return warning;
        };
    }

    void headless_engine::set_load_handler(load_handler handler) {
        if (handler) on_load_ = std::move(handler);
    }

    void headless_engine::file_loaded() {
        if (composition_loaded_) {
            const std::string warning = on_load_(*context_, nullptr);
            if (!warning.empty()) log("warning: " + warning);
        }
    }

    headless_engine::turn::turn(headless_engine& engine) {
#ifdef VX_X87_GAME
        if (engine.entered_) return;
        owner_ = &engine;
        ivp_set_fpu_control_word_callbacks(VxGetFPUControlWord, VxSetFPUControlWord);
        previous_ = IVP_X87_Control::current();
        had_selection_ = IVP_X87_Control::is_explicit();
        IVP_X87_Control::set(engine.control_);
        engine.entered_ = true;
#endif
    }

    headless_engine::turn::~turn() {
#ifdef VX_X87_GAME
        if (!owner_) return;
        owner_->control_ = IVP_X87_Control::current();
        owner_->entered_ = false;
        if (had_selection_) IVP_X87_Control::set(previous_);
        else IVP_X87_Control::reset();
#endif
    }

    std::unique_ptr<headless_engine> headless_engine::create(const engine_options& options,
                                                             std::string& error) {
        error.clear();
        std::error_code fs_error;
        const auto root = std::filesystem::weakly_canonical(options.game_root, fs_error);
        if (fs_error || !std::filesystem::is_regular_file(root / options.composition, fs_error)) {
            error = "game root does not contain " + options.composition + ": " + options.game_root.string();
            return nullptr;
        }
        std::unique_ptr<headless_engine> engine(new headless_engine);
        const auto active = engine->enter();
        engine->options_ = options;
        engine->options_.game_root = root;
        // Step CMAP: a relative custom-map path names a file relative to the caller's directory, not Bin's.
        if (!engine->options_.map_file.empty()) {
            std::error_code map_error;
            const auto absolute_map = std::filesystem::absolute(options.map_file, map_error);
            if (!map_error) engine->options_.map_file = absolute_map;
        }
        if (!acquire_startup(root, error)) return nullptr;
        engine->startup_acquired_ = true;

        CKPluginManager* plugins = CKGetPluginManager();
        const int render_engine = find_render_engine(plugins);
        if (render_engine < 0) {
            error = "no static render engine plugin is registered";
            return nullptr;
        }
        const CKERROR created = CKCreateContext(&engine->context_, nullptr, render_engine, 0);
        if (created != CK_OK || !engine->context_) {
            error = "CKCreateContext failed: " + std::to_string(created);
            return nullptr;
        }
        CKContext* context = engine->context_;
        context->SetVirtoolsVersion(CK_VIRTOOLS_DEV, 0x2000043);
        context->SetInterfaceMode(FALSE, log_redirect, engine.get());

        new load_watch(context, *engine);   // the context's from here on

        engine->time_ = context->GetTimeManager();
        if (!engine->time_ || !context->GetRenderManager() || !context->GetMessageManager()
                || !context->GetManagerByGuid(INPUT_MANAGER_GUID)
                || !context->GetManagerByGuid(SOUND_MANAGER_GUID)
                || !CKIpionManager::GetManager(context)) {
            error = "headless CKContext is missing a required manager";
            return nullptr;
        }

        if (auto* interface_manager = InterfaceManager::GetManager(context)) {
            interface_manager->SetPlayerCommandHandler(player_command_handler, engine.get());
        }

        // Paths: mirror the Player (composition directory for data, plus the
        // conventional Textures and Sounds folders).
        CKPathManager* paths = context->GetPathManager();
#ifdef __ANDROID__
        paths->SetProjectRoots(root.string().c_str(), root.string().c_str());
#endif
        add_path(paths, DATA_PATH_IDX, root);
        add_path(paths, DATA_PATH_IDX, root / "3D Entities");
        add_path(paths, BITMAP_PATH_IDX, root / "Textures");
        add_path(paths, BITMAP_PATH_IDX, root);
        add_path(paths, SOUND_PATH_IDX, root / "Sounds");
        add_path(paths, SOUND_PATH_IDX, root);

        CKRenderManager* render_manager = context->GetRenderManager();
        if (render_manager->GetRenderDriverCount() > 0) {
            CKRECT rect{0, 0, options.width, options.height};
            engine->render_ = render_manager->CreateRenderContext(nullptr, 0, &rect, FALSE, 32);
        }
        if (!engine->render_) engine->log("warning: no headless render context; running without one");

        engine->time_->SetTimeScaleFactor(1.0f);
        engine->time_->SetMinimumDeltaTime(bmmo::session::TICK_DELTA_MS);
        engine->time_->SetMaximumDeltaTime(bmmo::session::TICK_DELTA_MS);
        return engine;
    }

    headless_engine::~headless_engine() {
        const auto active = enter();
        if (context_) {
            // No Reset before: that puts the level back to its start, for a next Play. ClearAll destroys every object.
            context_->ClearAll();
            if (render_) {
                if (auto* render_manager = context_->GetRenderManager())
                    render_manager->DestroyRenderContext(render_);
                render_ = nullptr;
            }
            CKCloseContext(context_);
            context_ = nullptr;
        }
        delete static_cast<CGameInfo*>(game_info_);
        game_info_ = nullptr;
        if (startup_acquired_) release_startup();
    }

    void headless_engine::log(const std::string& text) const {
        if (options_.log) options_.log(text);
        else if (options_.verbose) std::fprintf(stderr, "%s\n", text.c_str());
    }

    bool headless_engine::load_composition(std::string& error) {
        const auto active = enter();
        error.clear();
        CKPathManager* paths = context_->GetPathManager();
        XString resolved(options_.composition.c_str());
        if (paths->ResolveFileName(resolved, DATA_PATH_IDX) != CK_OK) {
            error = "failed to resolve composition " + options_.composition;
            return false;
        }
        context_->Reset();
        context_->ClearAll();

        CKFile* file = context_->CreateCKFile();
        if (!file) {
            error = "CreateCKFile failed";
            return false;
        }
        CKERROR result = file->OpenFile(resolved.Str(),
            static_cast<CK_LOAD_FLAGS>(CK_LOAD_DEFAULT | CK_LOAD_CHECKDEPENDENCIES));
        if (result != CK_OK) {
            std::string missing;
            if (result == CKERR_PLUGINSMISSING) {
                if (const auto* dependencies = file->GetMissingPlugins()) {
                    for (const auto* it = dependencies->Begin(); it != dependencies->End(); ++it) {
                        for (int guid = 0; guid < it->m_Guids.Size(); ++guid) {
                            if (it->ValidGuids.IsSet(guid)) continue;
                            char buffer[64];
                            std::snprintf(buffer, sizeof(buffer), " [%d:%08x-%08x]",
                                it->m_PluginCategory, it->m_Guids[guid].d1, it->m_Guids[guid].d2);
                            missing += buffer;
                        }
                    }
                }
            }
            context_->DeleteCKFile(file);
            error = "OpenFile failed for " + std::string(resolved.CStr()) + ": "
                  + std::to_string(result) + missing;
            return false;
        }
        CKObjectArray* objects = CreateCKObjectArray();
        result = file->LoadFileData(objects);
        context_->DeleteCKFile(file);
        DeleteCKObjectArray(objects);
        if (result != CK_OK) {
            error = "LoadFileData failed: " + std::to_string(result);
            return false;
        }
        return finish_load(resolved.CStr(), error);
    }

    bool headless_engine::finish_load(const std::string& resolved_file, std::string& error) {
        if (auto* interface_manager = InterfaceManager::GetManager(context_)) {
            interface_manager->SetDriver(0);
            interface_manager->SetScreenMode(0);
            interface_manager->SetRookie(false);
            interface_manager->SetTaskSwitchEnabled(true);
            delete static_cast<CGameInfo*>(game_info_);
            auto* info = new CGameInfo;
            std::strncpy(info->path, ".", sizeof(info->path) - 1);
            std::strncpy(info->fileName, options_.composition.c_str(), sizeof(info->fileName) - 1);
            game_info_ = info;
            interface_manager->SetGameInfo(info);
        }
        CKLevel* level = context_->GetCurrentLevel();
        if (!level) {
            error = "composition has no CKLevel: " + resolved_file;
            return false;
        }
        composition_loaded_ = true;
        if (const std::string refused = on_load_(*context_, resolved_file.c_str()); !refused.empty())
            log("warning: " + refused);
        // Ballance TAS Studio (docs/engine.md 9): the render manager's "Default Mat" (the composition load's ClearAll
        // deleted the start-up one) is made now, not at the first draw that needs it, so that a build that draws and
        // one that does not give every later object the same CK id. Off (docs/engine.md 10): the lazy path.
        if (options_.default_mat_at_load)
            static_cast<RCKRenderManager*>(context_->GetRenderManager())->GetDefaultMaterial();
        if (render_) {
            level->AddRenderContext(render_, TRUE);
            const XObjectPointerArray cameras = context_->GetObjectListByType(CKCID_CAMERA, TRUE);
            if (cameras.Size() != 0) render_->AttachViewpointToCamera(static_cast<CKCamera*>(cameras[0]));
        }
        level->LaunchScene(nullptr);
        if (render_) render_->Render();
        const CKERROR played = context_->Play();
        if (played != CK_OK) {
            error = "CKContext::Play failed: " + std::to_string(played);
            return false;
        }
        return true;
    }

    void headless_engine::drain_player_commands() {
        auto* interface_manager = InterfaceManager::GetManager(context_);
        if (!interface_manager) return;
        TTPlayerCommand command;
        while (interface_manager->PollPlayerCommand(command))
            log("ignored player command type " + std::to_string(command.type));
    }

    void headless_engine::set_process_wait(int status, std::function<bool(std::string&)> resolve) {
        wait_status_ = status;
        resolve_wait_ = std::move(resolve);
    }

    // Only the wait status guarantees that no part of the frame ran yet.
    bool headless_engine::retry_process(int status, std::string& error) {
        while (status == wait_status_ && resolve_wait_) {
            if (!resolve_wait_(error)) return false;
            status = context_->Process();
            if (status == CK_OK) return true;
        }
        error = "CKContext::Process failed: " + std::to_string(status);
        return false;
    }

#if __has_include("CKViewUpdate.h")
    // TT Extra reads the position relative to the parent for each of the
    // six orbiting sprites. Ball0 is the center. The suffix names a copy.
    static bool score_position(CKObject* sprite) {
        const char* name = sprite->GetName();
        constexpr std::string_view prefix = "P_Extra_Point_Ball";
        if (!name || !std::string_view(name).starts_with(prefix)) return false;
        const char digit = name[prefix.size()];
        return digit >= '1' && digit <= '6';
    }
#endif

    bool headless_engine::update_view(std::string& error) {
#if __has_include("CKViewUpdate.h")
        const bool positions = options_.view == engine_options::view_update::score_positions && options_.map_file.empty();
        const CKERROR status = CKUpdateView(render_, positions ? CK_VIEW_LOCAL_POSITIONS : CK_VIEW_FULL,
                                            positions ? score_position : nullptr);
        if (status == CK_OK) return true;
        error = "CKUpdateView failed: " + std::to_string(status);
#else
        error = "This renderer cannot update the view between frames";
#endif
        return false;
    }

    bool headless_engine::tick(std::string& error) {
        const auto active = enter();
        error.clear();
        if (!context_->IsPlaying()) {
            const CKERROR played = context_->Play();
            if (played != CK_OK) {
                error = "CKContext::Play failed: " + std::to_string(played);
                return false;
            }
        }
        const float frame_ms = frame_ms_ > 0.0f ? frame_ms_ : bmmo::session::TICK_DELTA_MS;
        time_->SetTimeScaleFactor(1.0f);
        time_->SetMinimumDeltaTime(frame_ms);
        time_->SetMaximumDeltaTime(frame_ms);
        advance_level_request();
        const CKERROR processed = context_->Process();
        if (processed != CK_OK && !retry_process(processed, error)) return false;
        if (std::fabs(time_->GetLastDeltaTime() - frame_ms) > 1.0e-4f) {
            error = "behaviour delta drifted from the fixed tick: "
                  + std::to_string(time_->GetLastDeltaTime());
            return false;
        }
        if (options_.view != engine_options::view_update::off && !update_view(error)) return false;
        ++ticks_;
        drain_player_commands();
        return true;
    }

    bool headless_engine::tick_debug(
            const std::function<void(const std::string&, const std::string&, const std::string&, int)>& on_step,
            std::string& error) {
        const auto active = enter();
        error.clear();
        if (!context_->IsPlaying()) context_->Play();
        time_->SetTimeScaleFactor(1.0f);
        time_->SetMinimumDeltaTime(bmmo::session::TICK_DELTA_MS);
        time_->SetMaximumDeltaTime(bmmo::session::TICK_DELTA_MS);
        advance_level_request();
        const CKERROR started = context_->ProcessDebugStart(bmmo::session::TICK_DELTA_MS);
        if (started != CK_OK) {
            error = "ProcessDebugStart failed: " + std::to_string(started);
            return false;
        }
        const auto name_of = [](CKObject* object) -> std::string {
            return object && object->GetName() ? object->GetName() : "?";
        };
        while (context_->ProcessDebugStep()) {
            CKDebugContext* debug = context_->GetDebugContext();
            if (!debug || !debug->CurrentBehavior) continue;
            std::string block = name_of(debug->CurrentBehavior);
            if (debug->CurrentBehavior->IsUsingFunction()) {
                block += '{';
                block += debug->CurrentBehavior->GetPrototypeName() ? debug->CurrentBehavior->GetPrototypeName() : "?";
                block += '}';
            }
            on_step(name_of(debug->CurrentScript), block,
                    debug->SubBehavior ? name_of(debug->SubBehavior) : std::string(),
                    static_cast<int>(debug->CurrentBehaviorAction));
        }
        const CKERROR ended = context_->ProcessDebugEnd();
        if (ended != CK_OK) {
            error = "ProcessDebugEnd failed: " + std::to_string(ended);
            return false;
        }
        if (options_.view != engine_options::view_update::off && !update_view(error)) return false;
        ++ticks_;
        drain_player_commands();
        return true;
    }

    CKBeObject* headless_engine::level_object() const {
        const int count = context_->GetObjectsCountByClassID(CKCID_BEHAVIOR);
        CK_ID* ids = context_->GetObjectsListByClassID(CKCID_BEHAVIOR);
        for (int i = 0; i < count; ++i) {
            auto* behavior = CKBehavior::Cast(context_->GetObject(ids[i]));
            if (behavior && behavior->GetName() && !behavior->GetParent()
                    && std::string_view(behavior->GetName()) == "Event_handler")
                return behavior->GetOwner();
        }
        return nullptr;
    }

    CKDataArray* headless_engine::data_array(const char* name) const {
        return CKDataArray::Cast(context_->GetObjectByNameAndClass(
            const_cast<CKSTRING>(name), CKCID_DATAARRAY, nullptr));
    }

    bool headless_engine::send_message(const std::string& message, CKBeObject* target, std::string& error) {
        error.clear();
        if (!target) {
            error = "message target is null";
            return false;
        }
        auto* messages = context_->GetMessageManager();
        const CKMessageType type = messages->AddMessageType(const_cast<CKSTRING>(message.c_str()));
        messages->SendMessageSingle(type, target, nullptr);
        return true;
    }

    void headless_engine::request_level(int level) {
        const auto active = enter();
        // TASX: the x87 model's game-thread precision starts every level at 24 bits (the client mod does the same
        // at its map load, bridge v35), before the level's first body.
        if (physics()) VxSetBaseFPUControlWord();
        level_request_.begin(level);
        map_redirect_pending_ = !options_.map_file.empty();
        map_redirect_waited_ = 0;
        log("level " + std::to_string(level) + " requested through the menus"
            + (options_.map_file.empty() ? std::string() : " (custom map " + options_.map_file.string() + ")"));
    }

    // Step CMAP (game/custom_map.hpp): the headless half of a custom map.  The map is copied (once per content)
    // to <temp>/bmmo-custom-maps/<md5>/<the slot's file name>, and Load LevelXX's "3D Entities\Level\" prefix
    // is pointed at that directory, so the slot's own load path opens the map: no graph change, no CK object.
    bool headless_engine::redirect_level_file(int level, std::string& error) {
        bmmo::game::level_loader loader;
        if (!bmmo::game::find_level_loader(context_, loader, error)) return false;
        CKDataArray* all_levels = data_array("AllLevel");
        char cell[260] = {};
        if (!all_levels || level < 1 || level > all_levels->GetRowCount()
                || all_levels->GetElementStringValue(level - 1, 0, cell, sizeof(cell)) <= 0 || !cell[0]) {
            error = "AllLevel has no file name for level " + std::to_string(level);
            return false;
        }
        uint8_t digest[16];
        if (!bmmo::md5::of_file(options_.map_file, digest)) {
            error = "cannot read the custom map " + options_.map_file.string();
            return false;
        }
        std::error_code ec;
        const auto dir = std::filesystem::temp_directory_path(ec) / "bmmo-custom-maps" / bmmo::md5::to_hex(digest);
        if (ec) { error = "no temp directory: " + ec.message(); return false; }
        std::filesystem::create_directories(dir, ec);
        const auto copy = dir / cell;
        uint8_t present[16] = {};
        if (!bmmo::md5::of_file(copy, present) || std::memcmp(present, digest, sizeof(digest)) != 0) {
            // Several clients of one host may load the map at once: each writes its own file and renames it
            // over the shared name (same content either way).
            static std::atomic<uint64_t> staging_serial{0};
            const uint64_t stamp = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())
                ^ (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this)) << 1) ^ staging_serial.fetch_add(1);
            const auto staged = dir / (std::string(cell) + "." + std::to_string(stamp) + ".part");
            std::filesystem::copy_file(options_.map_file, staged, std::filesystem::copy_options::overwrite_existing, ec);
            if (!ec) std::filesystem::rename(staged, copy, ec);
            if (ec && !(bmmo::md5::of_file(copy, present) && std::memcmp(present, digest, sizeof(digest)) == 0)) {
                error = "cannot place the custom map at " + copy.string() + ": " + ec.message();
                return false;
            }
        }
        std::string prefix = dir.string();
        if (prefix.empty() || (prefix.back() != '/' && prefix.back() != '\\'))
            prefix += static_cast<char>(std::filesystem::path::preferred_separator);
        loader.prefix->SetStringValue(const_cast<CKSTRING>(prefix.c_str()));
        log("custom map: level " + std::to_string(level) + " loads " + options_.map_file.string() + " (md5 "
            + bmmo::md5::to_hex(digest) + ") as " + (prefix + cell));
        return true;
    }

    void headless_engine::advance_level_request() {
        if (!level_request_.pending()) return;
        if (map_redirect_pending_) {
            // Levelinit.nmo is loaded during the boot; wait for it if the request came first.
            std::string redirect_error;
            if (redirect_level_file(level_request_.level, redirect_error)) {
                map_redirect_pending_ = false;
            } else if (bmmo::game::find_root_script(context_, "Levelinit_build") || ++map_redirect_waited_ > 600) {
                level_request_.error = "custom map: " + redirect_error;
                log("menu: level request failed: " + level_request_.error);
                return;
            } else {
                return;
            }
        }
        using status = bmmo::game::level_request::status;
        const bool was_pressed = level_request_.start_pressed;
        switch (level_request_.step(context_)) {
        case status::start_pressed:
            if (!was_pressed) log("menu: pressed Start in Menu_Main at tick " + std::to_string(ticks_));
            break;
        case status::level_selected:
            log("menu: selected level " + std::to_string(level_request_.level) + " in Menu_Start at tick "
                + std::to_string(ticks_));
            break;
        case status::failed:
            log("menu: level request failed: " + level_request_.error);
            break;
        default:
            break;
        }
    }

    bool headless_engine::load_level(int level, std::string& error) {
        const auto active = enter();
        error.clear();
        if (reset_precision_on_load_)
            if (physics()) VxSetBaseFPUControlWord();   // TASX, as request_level
        if (!options_.map_file.empty() && !redirect_level_file(level, error)) return false;
        CKDataArray* current_level = data_array("CurrentLevel");
        if (!current_level) {
            error = "CurrentLevel array is unavailable (composition not booted yet?)";
            return false;
        }
        if (!current_level->SetElementValue(0, 0, &level, sizeof(level))) {
            error = "failed to write CurrentLevel[0,0]";
            return false;
        }
        CKBeObject* target = level_object();
        if (!target) {
            error = "Event_handler owner (Level) not found";
            return false;
        }
        return send_message("Load Level", target, error);
    }

    void headless_engine::set_key(unsigned key, bool down) {
        if (key >= 256) return;
        if (auto* state = null_input_keyboard_state(context_)) state[key] = down ? KS_PRESSED : KS_RELEASED;
    }

    void headless_engine::set_keyboard_state(const unsigned char* keys) {
        if (auto* state = null_input_keyboard_state(context_)) std::memcpy(state, keys, 256);
    }

    void headless_engine::clear_keys() {
        if (auto* state = null_input_keyboard_state(context_)) std::memset(state, 0, 256);
    }

    CKIpionManager* headless_engine::physics() const {
        return CKIpionManager::GetManager(context_);
    }
}

#include "null_managers.hpp"

#include "CKAll.h"
#include "snapshot_adapter.hpp"
#include "CKTimeStep.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <memory>
#include <vector>

namespace bmmo::sim {
    // The null sound manager's state (common patch 0009; the host declares the same):
    // a source's playing flag, position, type and settings (the
    // flag never clears on its own, and Wave Player reads it), and the minions Play Sound Instance makes, each a
    // duplicate of its original sound's source. A minion's original is named by the original's source handle.
    struct null_sound_source {
        int exists;
        int type;
        int play_position;
        int playing;
        CKWaveFormat format;
        CKWaveSoundSettings settings;
        CKWaveSound3DSettings settings_3d;
    };
    struct null_sound_minion {
        void* original_source;
        CK_ID entity;
        CK_ID original_sound;
        VxVector position, direction, old_position;
        float time_stamp;
        null_sound_source source;
    };
    bool null_sound_source_get(void* source, null_sound_source& out);
    bool null_sound_source_set(void* source, const null_sound_source& in);
    // Every minion in order (false without the null manager).
    bool null_sound_minions_get(CKContext* context, std::vector<null_sound_minion>& out);
    // The live minions released and the given ones made again, each by duplicating its original source.
    bool null_sound_minions_set(CKContext* context, const std::vector<null_sound_minion>& in);

    namespace {
        constexpr const char* kNullInputName = "BallanceMMO Null Input Manager";
        constexpr const char* kNullSoundName = "BallanceMMO Null Sound Manager";

        struct key_name { CKDWORD code; const char* name; };
        // DirectInput scan codes for the keys the retail scripts reference.
        constexpr key_name kKeyNames[] = {
            {CKKEY_ESCAPE, "Esc"}, {CKKEY_RETURN, "Enter"}, {CKKEY_SPACE, "Space"},
            {CKKEY_UP, "Up"}, {CKKEY_DOWN, "Down"}, {CKKEY_LEFT, "Left"}, {CKKEY_RIGHT, "Right"},
            {CKKEY_LSHIFT, "Shift"}, {CKKEY_RSHIFT, "Right Shift"}, {CKKEY_LCONTROL, "Ctrl"},
            {CKKEY_RCONTROL, "Right Ctrl"}, {CKKEY_TAB, "Tab"}, {CKKEY_BACK, "Backspace"},
            {CKKEY_F1, "F1"}, {CKKEY_F2, "F2"}, {CKKEY_F3, "F3"}, {CKKEY_F4, "F4"},
            {CKKEY_W, "W"}, {CKKEY_A, "A"}, {CKKEY_S, "S"}, {CKKEY_D, "D"},
        };

        class null_input_manager final : public CKInputManager
#if BMMO_CK_SNAPSHOTS
            , public device_state
#endif
        {
        public:
            explicit null_input_manager(CKContext* context)
                : CKInputManager(context, const_cast<CKSTRING>(kNullInputName)) {
                std::memset(keys_, 0, sizeof(keys_));
                std::memset(previous_, 0, sizeof(previous_));
                std::memset(toggled_, 0, sizeof(toggled_));
                context->RegisterNewManager(this);
            }

            // The keyboard buffer holds the same KS_IDLE / KS_PRESSED /
            // KS_RELEASED bytes as the retail manager, so recorded retail
            // states can be replayed verbatim.  PreProcess derives the press
            // edges; PostProcess retires KS_RELEASED after its one frame.
            CKDWORD GetValidFunctionsMask() override {
                return CKMANAGER_FUNC_PreProcess | CKMANAGER_FUNC_PostProcess;
            }
            CKERROR PreProcess() override {
                // Deliver the recorded step with the input. CKTimeManager has
                // already sampled the clock. The headless engine sets unit scale
                // and both limits to the step, so this is also the raw delta.
                auto& time = *m_Context->m_TimeManager;
                CKSetLastDeltaTimeFree(time, time.GetLastDeltaTime());

                // Nearly always no key has changed, and then none is toggled.
                if (std::memcmp(keys_, previous_, sizeof(keys_)) == 0) {
                    std::memset(toggled_, 0, sizeof(toggled_));
                    return CK_OK;
                }
                for (int key = 0; key < 256; ++key) {
                    toggled_[key] = (keys_[key] & KS_PRESSED) && !(previous_[key] & KS_PRESSED);
                    previous_[key] = keys_[key];
                }
                return CK_OK;
            }
            CKERROR PostProcess() override {
                for (auto& key: keys_)
                    key = key == KS_RELEASED ? KS_IDLE : key;
                return CK_OK;
            }

            void EnableKeyboardRepetition(CKBOOL enable) override { repetition_ = enable; }
            CKBOOL IsKeyboardRepetitionEnabled() override { return repetition_; }
            CKBOOL IsKeyDown(CKDWORD key, CKDWORD* stamp) override {
                if (stamp) *stamp = 0;
                return key < 256 && (keys_[key] & KS_PRESSED) ? TRUE : FALSE;
            }
            CKBOOL IsKeyUp(CKDWORD key) override { return !IsKeyDown(key, nullptr); }
            CKBOOL IsKeyToggled(CKDWORD key, CKDWORD* stamp) override {
                if (stamp) *stamp = 0;
                return key < 256 && toggled_[key] ? TRUE : FALSE;
            }
            int GetKeyName(CKDWORD key, char* name) override {
                if (!name) return 0;
                for (const auto& entry: kKeyNames)
                    if (entry.code == key) {
                        std::strcpy(name, entry.name);
                        return static_cast<int>(std::strlen(name)) + 1;
                    }
                const int written = std::snprintf(name, 32, "Key%u", static_cast<unsigned>(key));
                return written > 0 ? written + 1 : 0;
            }
            CKDWORD GetKeyFromName(CKSTRING name) override {
                if (!name) return 0;
                for (const auto& entry: kKeyNames)
                    if (_stricmp(entry.name, name) == 0) return entry.code;
                if (std::strncmp(name, "Key", 3) == 0)
                    return static_cast<CKDWORD>(std::strtoul(name + 3, nullptr, 10));
                return 0;
            }
            unsigned char* GetKeyboardState() override { return keys_; }
            CKBOOL IsKeyboardAttached() override { return TRUE; }
            int GetNumberOfKeyInBuffer() override { return 0; }
            int GetKeyFromBuffer(int, CKDWORD& key, CKDWORD* stamp) override {
                key = 0;
                if (stamp) *stamp = 0;
                return 0;
            }
            CKBOOL IsMouseButtonDown(CK_MOUSEBUTTON) override { return FALSE; }
            CKBOOL IsMouseClicked(CK_MOUSEBUTTON) override { return FALSE; }
            CKBOOL IsMouseToggled(CK_MOUSEBUTTON) override { return FALSE; }
            void GetMouseButtonsState(CKBYTE states[4]) override { std::memset(states, 0, 4); }
            void GetMousePosition(Vx2DVector& position, CKBOOL) override { position.Set(0.0f, 0.0f); }
            void GetMouseRelativePosition(VxVector& position) override { position.Set(0.0f, 0.0f, 0.0f); }
            CKBOOL IsMouseAttached() override { return FALSE; }
            CKBOOL IsJoystickAttached(int) override { return FALSE; }
            void GetJoystickPosition(int, VxVector* position) override { if (position) position->Set(0.0f, 0.0f, 0.0f); }
            void GetJoystickRotation(int, VxVector* rotation) override { if (rotation) rotation->Set(0.0f, 0.0f, 0.0f); }
            void GetJoystickSliders(int, Vx2DVector* position) override { if (position) position->Set(0.0f, 0.0f); }
            void GetJoystickPointOfViewAngle(int, float* angle) override { if (angle) *angle = -1.0f; }
            CKDWORD GetJoystickButtonsState(int) override { return 0; }
            CKBOOL IsJoystickButtonDown(int, int) override { return FALSE; }
            void Pause(CKBOOL pause) override { paused_ = pause; }
            void ShowCursor(CKBOOL show) override { cursor_ = show; }
            CKBOOL GetCursorVisibility() override { return cursor_; }
            VXCURSOR_POINTER GetSystemCursor() override { return VXCURSOR_NORMALSELECT; }
            void SetSystemCursor(VXCURSOR_POINTER) override {}

            void save_state(null_input_state& out) const {
                std::memcpy(out.keys, keys_, sizeof(keys_));
                std::memcpy(out.previous, previous_, sizeof(previous_));
                std::memcpy(out.toggled, toggled_, sizeof(toggled_));
            }
            void load_state(const null_input_state& in) {
                std::memcpy(keys_, in.keys, sizeof(keys_));
                std::memcpy(previous_, in.previous, sizeof(previous_));
                std::memcpy(toggled_, in.toggled, sizeof(toggled_));
            }

        private:
#if BMMO_CK_SNAPSHOTS
            CKSTRING state(record io) override {
                io.field(keys_);
                io.field(previous_);
                io.field(toggled_);
                io.field(repetition_);
                io.field(paused_);
                io.field(cursor_);
                return io.valid ? nullptr : "keyboard state";
            }
#endif
            unsigned char keys_[256];
            unsigned char previous_[256];
            bool toggled_[256];
            CKBOOL repetition_ = FALSE;
            CKBOOL paused_ = FALSE;
            CKBOOL cursor_ = FALSE;
        };

        struct silent_source {
            CKWaveFormat format{};
            CK_WAVESOUND_TYPE type = CK_WAVESOUND_BACKGROUND;
            CKWaveSoundSettings settings{};
            CKWaveSound3DSettings settings_3d{};
            // Instances share immutable samples. Lock detaches before exposing
            // a writable span, including when replay creates many instances.
            std::shared_ptr<std::vector<CKBYTE>> bytes;
            bool locked = false;
            int play_position = 0;
            CKBOOL playing = FALSE;
        };

        class null_sound_manager final : public CKSoundManager
#if BMMO_CK_SNAPSHOTS
            , public device_state
#endif
        {
        public:
            explicit null_sound_manager(CKContext* context)
                : CKSoundManager(context, const_cast<CKSTRING>(kNullSoundName)) {
                context->RegisterNewManager(this);
            }

            CK_SOUNDMANAGER_CAPS GetCaps() override { return static_cast<CK_SOUNDMANAGER_CAPS>(0); }
            void* CreateSource(CK_WAVESOUND_TYPE flags, CKWaveFormat* format, CKDWORD bytes, CKBOOL) override {
                if (!format || bytes == 0 || bytes > 256u * 1024u * 1024u) return nullptr;
                ++changes_;
                auto* source = new (std::nothrow) silent_source;
                if (!source) return nullptr;
                source->format = *format;
                source->type = flags;
                try {
                    source->bytes = std::make_shared<std::vector<CKBYTE>>(bytes);
                } catch (...) {
                    delete source;
                    return nullptr;
                }
                return source;
            }
            void* DuplicateSource(void* raw) override {
                auto* source = static_cast<silent_source*>(raw);
                if (!source) return nullptr;
                ++changes_;
                auto* copy = new (std::nothrow) silent_source(*source);
                if (copy && source->locked) {
                    try {
                        copy->bytes = std::make_shared<std::vector<CKBYTE>>(*source->bytes);
                        copy->locked = false;
                    } catch (const std::bad_alloc&) {
                        delete copy;
                        return nullptr;
                    }
                }
                return copy;
            }
            void ReleaseSource(void* source) override {
                ++changes_;
                delete static_cast<silent_source*>(source);
            }
            void Play(CKWaveSound* sound, void* raw, CKBOOL) override {
                // CKWaveSound::PlayMinion plays a duplicated sound by passing
                // sound == NULL and the SoundMinion wrapper (64 bytes) as the
                // source argument; the manager's own handle is inside it.
                // Treating the wrapper as a silent_source wrote past its end
                // and corrupted the heap (found by AddressSanitizer).
                if (!sound && raw) raw = static_cast<SoundMinion*>(raw)->m_Source;
                play(raw, TRUE);
            }
            void Pause(CKWaveSound*, void* raw) override { InternalPause(raw); }
            void SetPlayPosition(void* raw, int position) override {
                if (auto* source = static_cast<silent_source*>(raw))
                    source->play_position = std::clamp(position, 0, static_cast<int>(source->bytes->size()));
                ++changes_;
            }
            int GetPlayPosition(void* raw) override {
                auto* source = static_cast<silent_source*>(raw);
                return source ? source->play_position : 0;
            }
            CKBOOL IsPlaying(void* raw) override {
                auto* source = static_cast<silent_source*>(raw);
                return source ? source->playing : FALSE;
            }
            CKERROR SetWaveFormat(void* raw, CKWaveFormat& format) override {
                auto* source = static_cast<silent_source*>(raw);
                if (!source) return CKERR_INVALIDPARAMETER;
                source->format = format;
                ++changes_;
                return CK_OK;
            }
            CKERROR GetWaveFormat(void* raw, CKWaveFormat& format) override {
                auto* source = static_cast<silent_source*>(raw);
                if (!source) return CKERR_INVALIDPARAMETER;
                format = source->format;
                return CK_OK;
            }
            int GetWaveSize(void* raw) override {
                auto* source = static_cast<silent_source*>(raw);
                return source ? static_cast<int>(source->bytes->size()) : 0;
            }
            CKERROR Lock(void* raw, CKDWORD write_cursor, CKDWORD count, void** ptr1, CKDWORD* bytes1,
                         void** ptr2, CKDWORD* bytes2, CK_WAVESOUND_LOCKMODE) override {
                auto* source = static_cast<silent_source*>(raw);
                if (!source || !ptr1 || !bytes1) return CKERR_INVALIDPARAMETER;
                const CKDWORD size = static_cast<CKDWORD>(source->bytes->size());
                if (write_cursor > size) return CKERR_INVALIDPARAMETER;
                if (source->bytes.use_count() > 1) {
                    try {
                        source->bytes = std::make_shared<std::vector<CKBYTE>>(*source->bytes);
                    } catch (const std::bad_alloc&) {
                        return CKERR_OUTOFMEMORY;
                    }
                }
                source->locked = true;
                ++changes_;
                const CKDWORD first = std::min(count, size - write_cursor);
                *ptr1 = source->bytes->data() + write_cursor;
                *bytes1 = first;
                if (ptr2) *ptr2 = first < count ? source->bytes->data() : nullptr;
                if (bytes2) *bytes2 = first < count ? std::min(count - first, size) : 0;
                return CK_OK;
            }
            CKERROR Unlock(void* raw, void*, CKDWORD, void*, CKDWORD) override {
                if (raw) static_cast<silent_source*>(raw)->locked = false;
                ++changes_;
                return CK_OK;
            }
            void SetType(void* raw, CK_WAVESOUND_TYPE type) override {
                if (auto* source = static_cast<silent_source*>(raw)) source->type = type;
                ++changes_;
            }
            CK_WAVESOUND_TYPE GetType(void* raw) override {
                auto* source = static_cast<silent_source*>(raw);
                return source ? source->type : CK_WAVESOUND_BACKGROUND;
            }
            void UpdateSettings(void* raw, CK_SOUNDMANAGER_CAPS, CKWaveSoundSettings& settings, CKBOOL set) override {
                auto* source = static_cast<silent_source*>(raw);
                if (!source) return;
                if (set) source->settings = settings, ++changes_;
                else settings = source->settings;
            }
            void Update3DSettings(void* raw, CK_SOUNDMANAGER_CAPS, CKWaveSound3DSettings& settings, CKBOOL set) override {
                auto* source = static_cast<silent_source*>(raw);
                if (!source) return;
                if (set) source->settings_3d = settings, ++changes_;
                else settings = source->settings_3d;
            }
            void UpdateListenerSettings(CK_SOUNDMANAGER_CAPS, CKListenerSettings& settings, CKBOOL set) override {
                if (set) listener_ = settings, ++changes_;
                else settings = listener_;
            }
            CKBOOL IsInitialized() override { return TRUE; }

        protected:
            void InternalPause(void* raw) override {
                play(raw, FALSE);
            }
            void InternalPlay(void* raw, CKBOOL) override {
                play(raw, TRUE);
            }

        public:
            void save_minions(std::vector<null_sound_minion>& out) {
                out.clear();
                for (int i = 0; i < m_Minions.Size(); ++i) {
                    const SoundMinion* m = m_Minions[i];
                    null_sound_minion x{};
                    x.original_source = m->m_OriginalSource;
                    x.entity = m->m_Entity;
                    x.original_sound = m->m_OriginalSound;
                    x.position = m->m_Position;
                    x.direction = m->m_Direction;
                    x.old_position = m->m_OldPosition;
                    x.time_stamp = m->m_TimeStamp;
                    null_sound_source_get(m->m_Source, x.source);
                    out.push_back(x);
                }
            }
            bool load_minions(const std::vector<null_sound_minion>& in) {
                ReleaseMinions();
                for (const null_sound_minion& x : in) {
                    auto* m = new (std::nothrow) SoundMinion();
                    if (!m) return false;
                    std::memset(m, 0, sizeof(*m));
                    m->m_OriginalSource = x.original_source;
                    m->m_Source = DuplicateSource(x.original_source);
                    if (!m->m_Source) {
                        delete m;
                        return false;
                    }
                    m->m_Entity = x.entity;
                    m->m_OriginalSound = x.original_sound;
                    m->m_Position = x.position;
                    m->m_Direction = x.direction;
                    m->m_OldPosition = x.old_position;
                    m->m_TimeStamp = x.time_stamp;
                    null_sound_source_set(m->m_Source, x.source);
                    m_Minions.PushBack(m);
                }
                return true;
            }

        private:
#if BMMO_CK_SNAPSHOTS
            static void source(record& io, null_sound_source& s) {
                io.transfer(s.exists);
                io.transfer(s.type);
                io.transfer(s.play_position);
                io.transfer(s.playing);
                io.transfer(s.format.wFormatTag);
                io.transfer(s.format.nChannels);
                io.transfer(s.format.nSamplesPerSec);
                io.transfer(s.format.nAvgBytesPerSec);
                io.transfer(s.format.nBlockAlign);
                io.transfer(s.format.wBitsPerSample);
                io.transfer(s.format.cbSize);
                io.transfer(s.settings);
                io.transfer(s.settings_3d);
            }

            // CKSoundManager's own members are written without a word, so they are looked at; an instance of a sound goes
            // on by itself.
            CKQWORD GetStateVersion() const override {
                if (m_Minions.Size()) return 0;
                const seen now{m_ListenerEntity, m_BufferSize, m_Context->GetObjectsCountByClassID(CKCID_WAVESOUND), m_OldListenerPos};
                if (std::memcmp(&now, &seen_, sizeof(now))) {
                    seen_ = now;
                    ++changes_;
                }
                return changes_;
            }

            CKSTRING state(record io) override {
                if (io.loading) ++changes_;
                io.field(listener_);
                io.field(m_ListenerEntity);
                io.field(m_BufferSize);
                io.field(m_OldListenerPos);
                // A playing instance borrows the original wave's source.
                // Resolve by wave ID even when the same sample occurs twice.
                auto* ck = m_Context;
                const auto& waves = ck->GetObjectListByType(CKCID_WAVESOUND, TRUE);
                int count = waves.Size();
                if (!io.transfer(count) || count != waves.Size()) return "wave set changed";
                for (int i = 0; i < count; ++i) {
                    auto* w = static_cast<CKWaveSound*>(waves[i]);
                    if (w->m_Source && static_cast<silent_source*>(w->m_Source)->locked)
                        return "wave sample buffer locked";
                    CK_ID key = w->GetID();
                    if (!io.transfer(key) || key != w->GetID()) return "wave order changed";
                    null_sound_source data{};
                    if (io.writer) null_sound_source_get(w->m_Source, data);
                    source(io, data);
                    if (!io.valid || bool(w->m_Source) != bool(data.exists)) return "wave source changed";
                    if (io.loading && !null_sound_source_set(w->m_Source, data)) return "wave state";
                }
                std::vector<null_sound_minion> instances;
                if (io.writer) save_minions(instances);
                int n = static_cast<int>(instances.size());
                if (!io.transfer(n) || n < 0 || (io.reader && n > int(io.reader->Remaining() / sizeof(CK_ID))))
                    return "sound instance count";
                instances.resize(n);
                for (auto& x : instances) {
                    CK_ID key = 0;
                    if (io.writer)
                        for (int i = 0; i < count; ++i)
                            if (static_cast<CKWaveSound*>(waves[i])->m_Source == x.original_source) {
                                key = waves[i]->GetID();
                                break;
                            }
                    if (!io.transfer(key) || !CKIsChildClassOf(ck->GetObject(key), CKCID_WAVESOUND))
                        return "missing original wave";
                    x.original_source = static_cast<CKWaveSound*>(ck->GetObject(key))->m_Source;
                    io.transfer(x.entity);
                    io.transfer(x.original_sound);
                    io.transfer(x.position);
                    io.transfer(x.direction);
                    io.transfer(x.old_position);
                    io.transfer(x.time_stamp);
                    source(io, x.source);
                    if (!io.valid || !x.original_source) return "sound instance state";
                }
                return !io.loading || load_minions(instances) ? nullptr : "sound instance restore";
            }
#endif
            struct seen {
                CK_ID listener;
                CKDWORD buffer;
                int waves;
                VxVector position;
            };
            void play(void* raw, CKBOOL on) {
                ++changes_;
                if (auto* source = static_cast<silent_source*>(raw)) source->playing = on;
            }
            CKListenerSettings listener_{};
            mutable CKQWORD changes_ = 1;   // another number whenever a source or the listener may have changed
            mutable seen seen_{};
        };

        // The retail scripts store keyboard keys as the "Keyboard Key"
        // parameter type that the input manager plugin registers.
        const CKGUID kGetMousePositionOp(0x6ea0201, 0x680e3a62);
        const CKGUID kGetMouseXOp(0x53c51abe, 0xeba68de);
        const CKGUID kGetMouseYOp(0x27af3c9f, 0xdbc4eb3);

        int key_string_function(CKParameter* param, char* value, CKBOOL read_from_string) {
            if (!param) return 0;
            auto* manager = static_cast<CKInputManager*>(
                param->GetCKContext()->GetManagerByGuid(INPUT_MANAGER_GUID));
            if (!manager) return 0;
            if (read_from_string) {
                if (!value) return 0;
                CKDWORD key = value[0] ? manager->GetKeyFromName(value) : 0;
                param->SetValue(&key);
                return 0;
            }
            CKDWORD key = 0;
            param->GetValue(&key, FALSE);
            const int length = manager->GetKeyName(key, value);
            return length > 1 ? length : 0;
        }

        void mouse_position_op(CKContext*, CKParameterOut* result, CKParameterIn*, CKParameterIn*) {
            if (result) *static_cast<Vx2DVector*>(result->GetWriteDataPtr()) = Vx2DVector(0.0f, 0.0f);
        }
        void mouse_axis_op(CKContext*, CKParameterOut* result, CKParameterIn*, CKParameterIn*) {
            if (result) *static_cast<int*>(result->GetWriteDataPtr()) = 0;
        }

        CKERROR create_null_input(CKContext* context) {
            CKParameterTypeDesc desc;
            desc.TypeName = const_cast<CKSTRING>("Keyboard Key");
            desc.Guid = CKPGUID_KEY;
            desc.DerivedFrom = CKPGUID_INT;
            desc.Valid = TRUE;
            desc.DefaultSize = 4;
            desc.StringFunction = key_string_function;
            CKParameterManager* parameters = context->GetParameterManager();
            parameters->RegisterParameterType(&desc);
            parameters->RegisterOperationType(kGetMousePositionOp, const_cast<CKSTRING>("Get Mouse Position"));
            parameters->RegisterOperationType(kGetMouseXOp, const_cast<CKSTRING>("Get Mouse X"));
            parameters->RegisterOperationType(kGetMouseYOp, const_cast<CKSTRING>("Get Mouse Y"));
            parameters->RegisterOperationFunction(kGetMouseXOp, CKPGUID_INT, CKPGUID_NONE, CKPGUID_NONE, mouse_axis_op);
            parameters->RegisterOperationFunction(kGetMouseYOp, CKPGUID_INT, CKPGUID_NONE, CKPGUID_NONE, mouse_axis_op);
            parameters->RegisterOperationFunction(kGetMousePositionOp, CKPGUID_2DVECTOR, CKPGUID_NONE, CKPGUID_NONE, mouse_position_op);
            parameters->RegisterOperationFunction(kGetMousePositionOp, CKPGUID_2DVECTOR, CKPGUID_BOOL, CKPGUID_NONE, mouse_position_op);
            new null_input_manager(context);
            return CK_OK;
        }
        CKERROR remove_null_input(CKContext* context) {
            delete static_cast<null_input_manager*>(
                context->GetManagerByName(const_cast<CKSTRING>(kNullInputName)));
            CKParameterManager* parameters = context->GetParameterManager();
            parameters->UnRegisterParameterType(CKPGUID_KEY);
            parameters->UnRegisterOperationType(kGetMousePositionOp);
            parameters->UnRegisterOperationType(kGetMouseXOp);
            parameters->UnRegisterOperationType(kGetMouseYOp);
            return CK_OK;
        }
        CKERROR create_null_sound(CKContext* context) {
            new null_sound_manager(context);
            return CK_OK;
        }
        CKERROR remove_null_sound(CKContext* context) {
            delete static_cast<null_sound_manager*>(
                context->GetManagerByName(const_cast<CKSTRING>(kNullSoundName)));
            return CK_OK;
        }
    }

    CKPluginInfo* null_input_manager_plugin_info(int) {
        static CKPluginInfo info;
        info.m_Author = const_cast<CKSTRING>("BallanceMMO");
        info.m_Description = const_cast<CKSTRING>("Scriptable headless keyboard");
        info.m_Extension = const_cast<CKSTRING>("");
        info.m_Type = CKPLUGIN_MANAGER_DLL;
        info.m_Version = 1;
        info.m_InitInstanceFct = create_null_input;
        info.m_ExitInstanceFct = remove_null_input;
        info.m_GUID = INPUT_MANAGER_GUID;
        info.m_Summary = const_cast<CKSTRING>("Null Input Manager");
        return &info;
    }

    CKPluginInfo* null_sound_manager_plugin_info(int) {
        static CKPluginInfo info;
        info.m_Author = const_cast<CKSTRING>("BallanceMMO");
        info.m_Description = const_cast<CKSTRING>("Silent headless sound manager");
        info.m_Extension = const_cast<CKSTRING>("");
        info.m_Type = CKPLUGIN_MANAGER_DLL;
        info.m_Version = 1;
        info.m_InitInstanceFct = create_null_sound;
        info.m_ExitInstanceFct = remove_null_sound;
        info.m_GUID = SOUND_MANAGER_GUID;
        info.m_Summary = const_cast<CKSTRING>("Null Sound Manager");
        return &info;
    }

    unsigned char* null_input_keyboard_state(CKContext* context) {
        if (!context) return nullptr;
        auto* manager = static_cast<null_input_manager*>(
            context->GetManagerByName(const_cast<CKSTRING>(kNullInputName)));
        return manager ? manager->GetKeyboardState() : nullptr;
    }

    bool null_sound_source_get(void* raw, null_sound_source& out) {
        out = null_sound_source{};
        auto* source = static_cast<silent_source*>(raw);
        if (!source) return true;
        out.exists = 1;
        out.type = source->type;
        out.play_position = source->play_position;
        out.playing = source->playing;
        out.format = source->format;
        out.settings = source->settings;
        out.settings_3d = source->settings_3d;
        return true;
    }

    bool null_sound_source_set(void* raw, const null_sound_source& in) {
        auto* source = static_cast<silent_source*>(raw);
        if (!source) return !in.exists;
        source->type = static_cast<CK_WAVESOUND_TYPE>(in.type);
        source->play_position = in.play_position;
        source->playing = in.playing;
        source->format = in.format;
        source->settings = in.settings;
        source->settings_3d = in.settings_3d;
        return true;
    }

    bool null_sound_minions_get(CKContext* context, std::vector<null_sound_minion>& out) {
        auto* manager = context ? dynamic_cast<null_sound_manager*>(context->GetManagerByName(
            const_cast<CKSTRING>(kNullSoundName))) : nullptr;
        if (manager) manager->save_minions(out);
        return manager != nullptr;
    }

    bool null_sound_minions_set(CKContext* context, const std::vector<null_sound_minion>& in) {
        auto* manager = context ? dynamic_cast<null_sound_manager*>(context->GetManagerByName(
            const_cast<CKSTRING>(kNullSoundName))) : nullptr;
        return manager && manager->load_minions(in);
    }

    bool null_input_state_get(CKContext* context, null_input_state& out) {
        auto* manager = context ? static_cast<null_input_manager*>(
            context->GetManagerByName(const_cast<CKSTRING>(kNullInputName))) : nullptr;
        if (manager) manager->save_state(out);
        return manager != nullptr;
    }

    bool null_input_state_set(CKContext* context, const null_input_state& in) {
        auto* manager = context ? static_cast<null_input_manager*>(
            context->GetManagerByName(const_cast<CKSTRING>(kNullInputName))) : nullptr;
        if (manager) manager->load_state(in);
        return manager != nullptr;
    }
}

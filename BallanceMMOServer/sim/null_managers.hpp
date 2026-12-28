#pragma once

// Device-free replacements for the SDL input and sound managers.  They are
// registered as static plugins with the retail manager GUIDs so every script
// and building block that looks the managers up keeps working headlessly.

struct CKPluginInfo;
class CKContext;

namespace bmmo::sim {
    CKPluginInfo* null_input_manager_plugin_info(int index);
    CKPluginInfo* null_sound_manager_plugin_info(int index);

    // Keyboard state of the null input manager owned by `context`
    // (256 bytes, DirectInput layout: 0x80 = pressed).  Null when absent.
    unsigned char* null_input_keyboard_state(CKContext* context);
    // Ballance TAS Studio savestates (common patch 0009): the null input manager's whole key state - the keys, the
    // previous frame's keys and the press edges PreProcess derived - so a restore gives Key Event blocks the edges
    // they would see.  False without the null manager.
    struct null_input_state {
        unsigned char keys[256];
        unsigned char previous[256];
        bool toggled[256];
    };
    bool null_input_state_get(CKContext* context, null_input_state& out);
    bool null_input_state_set(CKContext* context, const null_input_state& in);
}

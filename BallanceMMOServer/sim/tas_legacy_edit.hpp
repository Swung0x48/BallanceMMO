#pragma once

class CKContext;

namespace bmmo::sim {
    // TASSupport legacy mode (TASSupport::OnLoadScript): the first "Set Position" block of each trafo explosion script
    // is removed with BML's ScriptHelper::DeleteBB - deactivated, every link touching it re-pointed to one Nop block -
    // so the old ball's pieces are never physicalized.  Player.exe with legacy TASSupport has no piece bodies at all.
    // Here the links are then also taken out of the script's list: nothing runs through them, and a graph whose links lead
    // to a block outside it cannot be printed.  They are not destroyed: that would free their numbers, and later objects
    // would have others than in the original.
    // Gives how many of the scripts it edited.
    int apply_tas_legacy_edit(CKContext* ctx);
    inline constexpr int TAS_LEGACY_SCRIPTS = 3;
}

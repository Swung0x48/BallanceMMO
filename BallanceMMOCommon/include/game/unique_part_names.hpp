#pragma once

// A level object named like a module's part gets a name of its own (step CMF;
// a player's report of 2026-12-16 on the custom map of resource 645: every
// member's world differed from the server's all session, a heal every 10 s
// that never held).
//
// A session's worlds name a body by its entity (rows, records, the physics
// bridge's lookups, the hosts' own), and a name lookup takes the first 3D
// entity of the name.  The original levels keep those names unique and so do
// BMMO's copies; the level's own scripts never need them to be, because a
// script holds its objects by reference.  That map's level file has hidden
// leftovers named P_Modul_19_Flaps, P_Modul_19_Axis and Modul17_Dreharme:
// loaded before the PH templates, they came first in every lookup, so the
// clients' lookups of the flap's and the arm's bodies found an entity
// without one - no row, no record, no restore of the real part, which the
// game itself drove as in single player.  The server's world, which reads
// its bodies from the engine, had the rows: a presence difference at every
// sample.
//
// At the anchor, in every world: of the 3D entities that share a name, the
// ones the level's scripts use - referenced by a parameter, or below an
// entity that is (a module's root and its children) - keep it, and every
// other one is renamed <name>_L<n>.  Nothing is renamed when the scripts use
// none of them or all of them.  The same level file gives the same renames in
// every world; a renamed entity has no body and no script, so nothing of the
// simulation changes.  The names stay as they are after the session (the
// level's reload makes the objects again).
//
// No CK object is made (game/trafo_catchup.hpp: one more object moves the
// later ids).  Only the public CK2 API.

#include <map>
#include <set>
#include <string>
#include <vector>

#include "CKAll.h"

namespace bmmo::game {
    // One line per renamed entity.
    inline std::vector<std::string> unique_part_names(CKContext* context) {
        std::vector<std::string> lines;
        if (!context) return lines;
        std::map<std::string, std::vector<CK3dEntity*>> shared;   // in the lookups' scan order
        const XObjectPointerArray& all = context->GetObjectListByType(CKCID_3DENTITY, TRUE);
        for (int i = 0; i < all.Size(); ++i) {
            auto* entity = static_cast<CK3dEntity*>(all[i]);
            if (entity && entity->GetName() && *entity->GetName()) shared[entity->GetName()].push_back(entity);
        }
        std::set<CK_ID> used;   // candidates and their ancestors, then: the ones a parameter references
        for (auto it = shared.begin(); it != shared.end();) {
            if (it->second.size() < 2) {
                it = shared.erase(it);
                continue;
            }
            for (CK3dEntity* entity: it->second)
                for (CK3dEntity* e = entity; e; e = e->GetParent()) used.insert(e->GetID());
            ++it;
        }
        if (shared.empty()) return lines;
        std::set<CK_ID> referenced;
        CKParameterManager* types = context->GetParameterManager();
        for (const CK_CLASSID cid: {CKCID_PARAMETER, CKCID_PARAMETERLOCAL, CKCID_PARAMETEROUT}) {
            const int count = context->GetObjectsCountByClassID(cid);
            CK_ID* ids = context->GetObjectsListByClassID(cid);
            for (int i = 0; i < count; ++i) {
                auto* parameter = static_cast<CKParameter*>(context->GetObject(ids[i]));
                if (!parameter || parameter->GetDataSize() != static_cast<int>(sizeof(CK_ID))
                    || !types->IsDerivedFrom(parameter->GetGUID(), CKPGUID_OBJECT))
                    continue;
                const void* data = parameter->GetReadDataPtr(FALSE);
                const CK_ID value = data ? *static_cast<const CK_ID*>(data) : 0;
                if (value && used.count(value)) referenced.insert(value);
            }
        }
        const auto in_use = [&referenced](CK3dEntity* entity) {
            for (CK3dEntity* e = entity; e; e = e->GetParent())
                if (referenced.count(e->GetID())) return true;
            return false;
        };
        for (auto& [name, entities]: shared) {
            size_t kept = 0;
            for (CK3dEntity* entity: entities) kept += in_use(entity) ? 1 : 0;
            if (kept == 0 || kept == entities.size()) continue;
            int n = 0;
            for (CK3dEntity* entity: entities) {
                if (in_use(entity)) continue;
                std::string renamed;
                do renamed = name + "_L" + std::to_string(++n);
                while (context->GetObjectByNameAndParentClass(const_cast<CKSTRING>(renamed.c_str()), CKCID_3DENTITY, nullptr));
                entity->SetName(const_cast<CKSTRING>(renamed.c_str()));
                lines.push_back("unique names: the level's " + name + " #" + std::to_string(static_cast<unsigned long>(entity->GetID()))
                                + ", which no script uses, is " + renamed + " for the session (" + std::to_string(kept)
                                + " of " + std::to_string(entities.size()) + " of the name in use)");
            }
        }
        return lines;
    }
}

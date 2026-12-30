#include "tas_legacy_edit.hpp"

#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "CKAll.h"

namespace bmmo::sim {
    int apply_tas_legacy_edit(CKContext* ctx) {
        int edited = 0;
        CKBehavior* nop = nullptr;   // one Nop for all three scripts, as BML creates it once
        CKBehaviorIO* nop_in = nullptr;
        CKBehaviorIO* nop_out = nullptr;
        for (const char* name: {"Ball_Explosion_Wood", "Ball_Explosion_Paper", "Ball_Explosion_Stone"}) {
            auto* script = static_cast<CKBehavior*>(ctx->GetObjectByNameAndClass(const_cast<CKSTRING>(name), CKCID_BEHAVIOR, nullptr));
            if (!script) { std::fprintf(stderr, "tas: legacy: no script %s\n", name); continue; }
            CKBehavior* beh = nullptr;
            for (int i = 0; i < script->GetSubBehaviorCount() && !beh; ++i) {
                CKBehavior* sub = script->GetSubBehavior(i);
                if (sub && sub->GetName() && !std::strcmp(sub->GetName(), "Set Position")) beh = sub;
            }
            if (!beh) { std::fprintf(stderr, "tas: legacy: no Set Position in %s\n", name); continue; }
            beh->Activate(FALSE);
            int relinked = 0;
            for (int i = 0; i < script->GetSubBehaviorLinkCount();) {
                CKBehaviorLink* link = script->GetSubBehaviorLink(i);
                if (link->GetInBehaviorIO()->GetOwner() != beh && link->GetOutBehaviorIO()->GetOwner() != beh) {
                    ++i;
                    continue;
                }
                if (!nop) {
                    nop = static_cast<CKBehavior*>(ctx->CreateObject(CKCID_BEHAVIOR));
                    nop->InitFromGuid(CKGUID(0x302561c4, 0xd282980));
                    nop_in = nop->GetInput(0);
                    nop_out = nop->GetOutput(0);
                }
                link->SetInBehaviorIO(nop_out);
                link->SetOutBehaviorIO(nop_in);
#ifdef BTS_CK2_REFERENCE
                // CK2 keeps the redirected links in the graph. Object dumps expose their order.
                ++i;
#else
                script->RemoveSubBehaviorLink(link);
#endif
                ++relinked;
            }
            std::fprintf(stderr, "tas: legacy: %s Set Position removed (%d links)\n", name, relinked);
            ++edited;
        }
        return edited;
    }
}

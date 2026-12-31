#pragma once

#if RECK2_HOST_API_AVAILABLE && __has_include(<reck2/CKSnapshotManager.h>)
#include <reck2/CKSnapshotManager.h>
#include <reck2/CKBehaviorRuntime.h>
#include <SnapshotLocals.h>
#include <TT_ParticleSystems_RT/ParticleManager.h>
#include "CKIpionManager.h"
#include <cstring>
#define BMMO_CK_SNAPSHOTS 1
namespace bmmo::sim {

// All headless hosts use this table after configuring their needs. A null
// accessor is an explicit declaration for this game's headless worlds.
// If a provider is missing, leave the manager undeclared for FindUnsupported.
inline CKSnapshotManager* create_snapshots(CKContext* ck, const char* needs) {
    auto* snapshots = CKCreateSnapshotManager(ck, needs);
    if (!snapshots) return nullptr;
    using Access = CKSnapshotSupport* (*)(CKBaseManager*);
    struct Entry { CKGUID id; CKSTRING name; Access support; CKSTRING reason; };
    auto direct = [](CKBaseManager* m) { return dynamic_cast<CKSnapshotSupport*>(m); };
    auto physics = [](CKBaseManager* m) {
        auto* p = dynamic_cast<CKIpionManager*>(m);
        return p ? p->GetSnapshotSupport() : nullptr;
    };
    auto particles = [](CKBaseManager* m) {
        auto* p = dynamic_cast<ParticleManager*>(m);
        return p ? p->GetSnapshotSupport() : nullptr;
    };
    const Entry table[] = {
        {TT_PHYSICS_MANAGER_GUID, "TT Physics Manager", physics, "bodies, solver and controllers"},
        {PARTICLE_MANAGER_GUID, "Particle Manager", particles, "emitters and live particles"},
        {INPUT_MANAGER_GUID, "BallanceMMO Null Input Manager", direct, "keyboard and cursor"},
        {SOUND_MANAGER_GUID, "BallanceMMO Null Sound Manager", direct, "sources and instances"},
        {CKGUID{0x6b1d2f43, 0x51c0a7e9}, "BMMO Load Watch", direct, "locals in modules without a manager"},
        {CKGUID{0x30833801, 0x6dee620d}, "TT Interface Manager", direct, "game and display settings"},
        {CKGUID{0x60632e28, 0x7d3b3c7d}, "TT Time Manager", direct, "clock and motor settings"},
        {CKGUID{0x64fb5810, 0x73262d3b}, "Font Manager", direct, "text display settings"},
        {CKGUID{0x4db6188e, 0x287e1410}, "TT Database Manager", direct, "names and file settings"},
        {CKGUID{0x47510373, 0x711473d7}, "TT_DebugManager", direct, "logging switches"},
        {CK_BEHAVIOR_RUNTIME_GUID, "Behavior Runtime", nullptr, "execution state belongs to CK scripts"},
        {CKGUID{0x314f3f83, 0x006f0e30}, "LOD (Level Of Detail)", nullptr, "render callbacks never run"},
        {CKGUID{0x7f004791, 0}, "Grid Manager", nullptr, "fixed layer definitions, no grids in play"},
        {CKGUID{0x38244712, 0}, "Collision Manager", nullptr, "no obstacles in play"},
        {CKGUID{0x6b7d4793, 0x423c6ad4}, "TT_DXManager", nullptr, "no device state"},
        {CKGUID{0x2af20fe2, 0x3c0570a7}, "Portals Manager", nullptr, "occlusion disabled"},
        {CKGUID{0x420936f9, 0}, "Floor Manager", nullptr, "only the floor attribute index is read"},
        {CKGUID{0x5be3a1c7, 0x2f904d68}, "Host Needs", nullptr, "post-load diagnostics only"}
    };
    for (const auto& entry : table) {
        auto* owner = ck->GetManagerByGuid(entry.id);
        if (!owner || !owner->GetName() || std::strcmp(owner->GetName(), entry.name)) continue;
        auto* support = entry.support ? entry.support(owner) : nullptr;
        if (entry.support && !support) continue;
        if (snapshots->AddSupport(owner, support) != CKSNAPSHOT_OK) {
            CKDestroySnapshotManager(snapshots);
            return nullptr;
        }
    }
    return snapshots;
}

class device_state : public CKSnapshotSupport {
protected:
    struct record {
        CKSnapshotWriter* writer;
        CKSnapshotReader* reader;
        bool loading;
        bool valid = true;

        template<class T> bool transfer(T& value) {
            if (!valid) return false;
            valid = writer ? writer->Write(&value, sizeof(value)) : reader->Read(&value, sizeof(value));
            return valid;
        }
        template<class T> void field(T& value) {
            if (writer || loading) transfer(value);
            else {
                T ignored{};
                transfer(ignored);
            }
        }
    };

    // Writes only the device's own state.
    virtual CKSTRING state(record io) = 0;
    CKSTRING Save(CKSnapshotWriter& out) const override {
        return const_cast<device_state*>(this)->state({&out, nullptr, false});
    }
    CKSTRING Check(CKSnapshotReader& in) const override {
        return const_cast<device_state*>(this)->state({nullptr, &in, false});
    }
    CKSTRING Load(CKSnapshotReader& in) override {
        in.OwnStateOnly();
        return state({nullptr, &in, true});
    }
};

}
#else
#define BMMO_CK_SNAPSHOTS 0
#endif

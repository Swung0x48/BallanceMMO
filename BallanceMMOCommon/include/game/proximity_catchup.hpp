#pragma once

// The level's one-shot own-ball polls for the places no live frame saw (step
// PCU; the user's decision of 2026-12-17 on step GAP: the level's other
// own-ball polls go the way the transformer's did).
//
// A checkpoint and an extra life are taken by a TT Scaleable Proximity block
// in their own script: ObjectA = Ball_Pos_Frame (the frame at the active
// ball's centre), ObjectB the flame or the extra, Distance 6.5 or 4.5, and
// its In Range output starts the script's one run (the flames go out and
// "Checkpoint reached" is sent; "Life_Up").  Those scripts are outside the
// replay's selection, so the block polls on live frames only, like
// Gameplay_Ingame's Trafo Manager (game/trafo_catchup.hpp): a ball the
// server's world drove through the range while its client stalled, or that a
// re-step carried through it, left it untaken.
//
// What this does, as trafo_catchup does.  sample() before every replayed
// tick and sample_place() for every place of a resync state's own path run
// each such block's own test (its axes, its Distance) on the ball's place;
// a block in range is kept, silently, one hit a block.  Before each live
// frame's scripts arm() looks again: while the ball is inside a kept block's
// range the block has it and nothing is touched; once outside, the block's
// ObjectA input reads ObjectB's source for that frame, so the block itself
// measures 0 when it polls and the level's script runs from its In Range;
// disarm() puts the input back after the frame and gives the one line when
// the block polled.  A hit ends when the block polled, when its script is no
// longer running (it took the ball itself, or is off), or after kPatience
// armed frames (the block polls at most every Maximum Framedelay frames, and
// a far checkpoint's outer block starts it only at its own poll).  A block
// is sampled only while it can still take the ball: running itself, or not
// yet started by its script's outer poll, which runs (a checkpoint that is
// not the armed one has every poll off) - and never once it has polled the
// ball in range (taken: a rewind across that frame re-steps the ball inside
// the range of a block that is off for good).
//
// The blocks: every TT Scaleable Proximity whose ObjectA is Ball_Pos_Frame
// and whose Distance is at most kMaxRange, in a script whose owner is named
// PC_* (checkpoints) or P_Extra_Life*.  The wider blocks of the same scripts
// (60, 70: show and hide) are states, not passages.
//
// An extra point is a TT Extra block (Ball = Ball_Pos_Frame, its target the
// extra, Activationdistance 3): idle, it compares the ball's distance to its
// target every Exactness Framedelay frames and, inside, sends its small
// balls after the ball.  The same way: while idle its test is sampled, and
// armed its Ball input reads the block's own Centerobject for the frame, so
// it activates; the small balls then follow Ball_Pos_Frame again.
//
// No CK object is made.  Only the public CK2 API and duck-typed physics
// backends (get_body_state), as game/depth_test.hpp.

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "CKAll.h"

#include <physics/physics_rt_api.h>

namespace bmmo::game {
    class proximity_catchup {
    public:
        static constexpr float kMaxRange = 10.0f;
        static constexpr uint32_t kPatience = 132;   // armed live frames: the outer block's 100 and the block's own 15

        // Finds the blocks.  A line for the log.
        std::string resolve(CKContext* context) {
            *this = proximity_catchup{};
            if (!context) return "proximity catch-up: off (no context)";
            auto* frame = CK3dEntity::Cast(context->GetObjectByNameAndParentClass(const_cast<CKSTRING>("Ball_Pos_Frame"),
                                                                                 CKCID_3DENTITY, nullptr));
            if (!frame) return "proximity catch-up: off (no Ball_Pos_Frame)";
            frame_ = frame->GetID();
            const int count = context->GetObjectsCountByClassID(CKCID_BEHAVIOR);
            CK_ID* ids = context->GetObjectsListByClassID(CKCID_BEHAVIOR);
            for (int i = 0; i < count; ++i) {
                auto* block = static_cast<CKBehavior*>(context->GetObject(ids[i]));
                const char* prototype = block && block->IsUsingFunction() ? block->GetPrototypeName() : nullptr;
                const bool extra = prototype && std::strcmp(prototype, "TT Extra") == 0;
                if (!extra && (!prototype || std::strcmp(prototype, "TT Scaleable Proximity") != 0)) continue;
                CKBeObject* owner = root_of(block)->GetOwner();
                const char* name = owner ? owner->GetName() : nullptr;
                if (!name) continue;
                float distance = 0.0f;
                if (extra) {
                    if (std::strncmp(name, "P_Extra_Point", 13) != 0 || block->GetInputParameterObject(0) != frame
                        || block->GetInputParameterValue(2, &distance) != CK_OK || !(distance > 0.0f) || distance > kMaxRange
                        || !block->GetLocalParameter(3))
                        continue;
                    extras_.push_back(block->GetID());
                    continue;
                }
                if (std::strncmp(name, "PC_", 3) != 0 && std::strncmp(name, "P_Extra_Life", 12) != 0) continue;
                polls_.push_back({root_of(block)->GetID(), block->GetID()});   // every poll of the script: the outer ones too
                if (block->GetInputParameterObject(1) != frame || block->GetInputParameterValue(0, &distance) != CK_OK
                    || !(distance > 0.0f) || distance > kMaxRange || !block->GetInputParameter(2))
                    continue;
                blocks_.push_back(block->GetID());
            }
            return "proximity catch-up: " + std::to_string(blocks_.size()) + " one-shot own-ball poll(s) of checkpoints and extra "
                   "lives, " + std::to_string(extras_.size()) + " extra point(s)";
        }

        uint64_t caught() const { return caught_; }
        uint64_t dropped() const { return dropped_; }

        // The blocks as the level has them.
        void restore(CKContext* context) {
            if (context) (void)disarm(context, 0);
            *this = proximity_catchup{};
        }

        // Before replayed tick `tick`: the polls on the own ball's body.
        template <class Backend> void sample(CKContext* context, const Backend& b, uint32_t tick) {
            VxVector at;
            if ((!blocks_.empty() || !extras_.empty()) && ball_place(context, b, at)) test(context, at, tick, false);
        }

        // Step GAP: the same for the own ball's place after `tick`, a tick
        // only the server's world stepped (a resync state's own path).
        void sample_place(CKContext* context, uint32_t tick, const double place[3]) {
            if (blocks_.empty() && extras_.empty()) return;
            test(context, VxVector(static_cast<float>(place[0]), static_cast<float>(place[1]), static_cast<float>(place[2])),
                 tick, true);
        }

        // Before a live frame's scripts.
        template <class Backend> void arm(CKContext* context, const Backend& b) {
            if (hits_.empty()) return;
            VxVector at;
            const bool body = ball_place(context, b, at);
            for (size_t k = 0; k < hits_.size();) {
                hit& h = hits_[k];
                auto* block = context ? CKBehavior::Cast(context->GetObject(h.block)) : nullptr;
                float range = 0.0f, now = 0.0f;
                // Without a body, or with a script that went or is off: nothing to take it.
                if (!body || !block || !running(context, block, h.extra) || !measure(block, h.extra, at, range, now)) {
                    hits_.erase(hits_.begin() + static_cast<std::ptrdiff_t>(k));
                    continue;
                }
                ++k;
                if (h.armed || now < range) continue;   // inside: the block has it
                // The ball's input on the block's own end for this frame:
                // ObjectB's source; an extra's Centerobject (when that is
                // inside its range).
                CKParameterIn* a = block->GetInputParameter(h.extra ? 0 : 1);
                CKParameter* target = h.extra ? block->GetLocalParameter(3) : block->GetInputParameter(2)->GetRealSource();
                if (h.extra) {
                    CK_ID centre = 0;
                    auto* entity = target && target->GetValue(&centre, FALSE) == CK_OK ? CK3dEntity::Cast(context->GetObject(centre))
                                                                                         : nullptr;
                    VxVector place;
                    float off = FLT_MAX;
                    if (entity) entity->GetPosition(&place, nullptr);
                    if (!entity || !measure(block, true, place, range, off) || !(off < range)) continue;
                }
                CKParameter* direct = a->GetDirectSource();
                CKParameterIn* shared = a->GetSharedSource();
                if (!target || a->SetDirectSource(target) != CK_OK) continue;
                h.direct = direct ? direct->GetID() : 0;
                h.shared = shared ? shared->GetID() : 0;
                if (!h.extra) {
                    const float far_away = FLT_MAX;
                    block->GetOutputParameter(0)->SetValue(&far_away, sizeof(far_away));
                }
                h.armed = true;
            }
        }

        // After that frame: the inputs put back; a line for every block that
        // polled (its script runs from here) or is given up.
        std::vector<std::string> disarm(CKContext* context, uint32_t tick) {
            std::vector<std::string> lines;
            for (size_t k = 0; k < hits_.size();) {
                hit& h = hits_[k];
                if (!h.armed) {
                    ++k;
                    continue;
                }
                h.armed = false;
                auto* block = context ? CKBehavior::Cast(context->GetObject(h.block)) : nullptr;
                if (!block) {
                    hits_.erase(hits_.begin() + static_cast<std::ptrdiff_t>(k));
                    continue;
                }
                CKParameterIn* a = block->GetInputParameter(h.extra ? 0 : 1);
                if (h.shared) a->ShareSourceWith(CKParameterIn::Cast(context->GetObject(h.shared)));
                else a->SetDirectSource(CKParameter::Cast(context->GetObject(h.direct)));
                float range = 0.0f, measured = FLT_MAX;
                block->GetInputParameterValue(h.extra ? 2 : 0, &range);
                bool polled = false;
                if (h.extra) {
                    polled = !idle(block);   // activated: its small balls are after the ball
                } else {
                    block->GetOutputParameterValue(0, &measured);
                    polled = measured < range;
                }
                if (!polled && ++h.waited < kPatience) {
                    ++k;
                    continue;
                }
                ++(polled ? caught_ : dropped_);
                if (polled || dropped_ <= 8) {
                    char text[300];
                    std::snprintf(text, sizeof(text),
                                  polled ? "proximity catch-up: the own ball was %.3f from %s (range %.1f) %s %u and no live "
                                           "frame polled it there; polled in the frame of tick %u, its script runs"
                                         : "proximity catch-up: %.3f from %s (range %.1f) %s %u: not polled in %u armed frames, "
                                           "given up",
                                  static_cast<double>(h.distance), owner_name(block), static_cast<double>(range),
                                  h.served ? "after the server's tick" : "before re-stepped tick", h.tick,
                                  polled ? tick : h.waited);
                    lines.emplace_back(text);
                }
                hits_.erase(hits_.begin() + static_cast<std::ptrdiff_t>(k));
            }
            return lines;
        }

    private:
        struct hit {
            CK_ID block = 0, direct = 0, shared = 0;
            uint32_t tick = 0, waited = 0;
            float distance = 0.0f;
            bool served = false, armed = false, extra = false;
        };

        template <class B> static decltype(auto) backend_of(const B& b) {
            if constexpr (std::is_pointer_v<B>) return (*b);
            else return (b);
        }

        static CKBehavior* root_of(CKBehavior* block) {
            while (block->GetParent()) block = block->GetParent();
            return block;
        }

        static const char* owner_name(CKBehavior* block) {
            CKBeObject* owner = block ? root_of(block)->GetOwner() : nullptr;
            return owner && owner->GetName() ? owner->GetName() : "?";
        }

        // The active ball's body: Ball_Pos_Frame's parent.
        template <class Backend> bool ball_place(CKContext* context, const Backend& b, VxVector& at) const {
            auto* frame = context ? CK3dEntity::Cast(context->GetObject(frame_)) : nullptr;
            CK3dEntity* ball = frame ? frame->GetParent() : nullptr;
            if (!ball || !ball->GetName()) return false;
            bmmo_physics_body_state body{};
            std::string error;
            if (!backend_of(b).get_body_state(ball->GetName(), body, error)) return false;
            at = VxVector(static_cast<float>(body.position[0]), static_cast<float>(body.position[1]),
                          static_cast<float>(body.position[2]));
            return true;
        }

        // A TT Extra waiting for the ball (Status, local 4: EXTRA_IDLE 0).
        static bool idle(CKBehavior* block) {
            int status = -1;
            return block->GetLocalParameterValue(4, &status) == CK_OK && status == 0;
        }

        // Whether the block can still take the ball.  An extra: its script
        // running and the block idle.  A proximity: running itself; or not
        // in range at its last poll (local 0, A_INRANGE 1: taken) and
        // another poll of its script running, which starts it.
        bool running(CKContext* context, CKBehavior* block, bool extra) const {
            CKBehavior* root = root_of(block);
            if (!root->IsActive()) return false;
            if (extra) return idle(block);
            if (block->IsActive()) return true;
            int was = 0;
            if (block->GetLocalParameterValue(0, &was) != CK_OK || was == 1) return false;
            for (const auto& [script, poll]: polls_) {
                if (script != root->GetID() || poll == block->GetID()) continue;
                auto* other = CKBehavior::Cast(context->GetObject(poll));
                if (other && other->IsActive()) return true;
            }
            return false;
        }

        // The block's own measure of `at`: a proximity's against its ObjectB
        // on the Check Axis setting's axes, an extra's against its target;
        // the distance itself (the blocks compare squares).  False without
        // that entity.
        static bool measure(CKBehavior* block, bool extra, const VxVector& at, float& range, float& distance) {
            if (extra) {
                auto* target = CK3dEntity::Cast(block->GetTarget());
                if (!target || block->GetInputParameterValue(2, &range) != CK_OK) return false;
                VxVector place;
                target->GetPosition(&place, nullptr);
                distance = sqrtf(SquareMagnitude(place - at));
                return true;
            }
            auto* target = CK3dEntity::Cast(block->GetInputParameterObject(2));
            if (!target || block->GetInputParameterValue(0, &range) != CK_OK) return false;
            int axes = 7;
            block->GetLocalParameterValue(3, &axes);
            VxVector place;
            target->GetPosition(&place, nullptr);
            float square = 0.0f;
            if (axes & 1) square += (place.x - at.x) * (place.x - at.x);
            if (axes & 2) square += (place.y - at.y) * (place.y - at.y);
            if (axes & 4) square += (place.z - at.z) * (place.z - at.z);
            distance = sqrtf(square);
            return true;
        }

        void test(CKContext* context, const VxVector& at, uint32_t tick, bool served) {
            for (const bool extra: {false, true})
                for (CK_ID id: extra ? extras_ : blocks_) {
                    bool kept = false;
                    for (const hit& h: hits_) kept = kept || h.block == id;
                    auto* block = kept || !context ? nullptr : CKBehavior::Cast(context->GetObject(id));
                    float range = 0.0f, distance = 0.0f;
                    if (!block || !running(context, block, extra) || !measure(block, extra, at, range, distance)
                        || !(distance < range))
                        continue;
                    hit h;
                    h.block = id;
                    h.tick = tick;
                    h.distance = distance;
                    h.served = served;
                    h.extra = extra;
                    hits_.push_back(h);
                }
        }

        CK_ID frame_ = 0;
        std::vector<CK_ID> blocks_, extras_;
        std::vector<std::pair<CK_ID, CK_ID>> polls_;   // (root script, proximity block) of every poll in the blocks' scripts
        std::vector<hit> hits_;
        uint64_t caught_ = 0, dropped_ = 0;
    };
}

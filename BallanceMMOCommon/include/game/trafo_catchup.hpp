#pragma once

// The Trafo Manager's poll for the poses no live frame saw (step TSK; a
// player's report of 2026-12-16: a paper ball past a stone transformer after
// its client stalled).
//
// Gameplay_Ingame/Trafo Manager polls once a live frame: Get Nearest In Group
// (the group Trafos, the point Position = (0,0,0) in the active ball's frame)
// -> Test (Distance < B, 4.3) -> Ist Trafo != Ball? (the TrafoType attributes
// of the transformer and the ball) -> the transformation.  Gameplay_Ingame is
// not replayed (script_replay::select takes no satellite), so a pose the own
// ball has only inside a re-step is never polled: the server's world drove
// the ball of a stalled client through a transformer with its held keys, the
// resync's re-step carried it out of the 4.3 m again, and the ball went on in
// its old type.
//
// What this does.  Before every replayed tick the host calls sample(): the
// poll's own test on the own ball's body as the step before left it - the
// pose that tick's live frame would have polled.  The first hit is kept,
// silently.  Before each live frame's scripts arm() looks again: while the
// ball is still inside that transformer's radius the level's own poll has
// it and nothing is touched; once it is outside, the block is pointed at the
// transformer (Position = its place, the Referential input without a source
// for that frame), so the block itself finds it at distance 0 and the
// level's own graph runs the transformation from there, the pull back to
// the transformer included; after the frame
// disarm() puts the block's inputs back and, when the block ran, gives the
// one line of the catch-up.  The hit ends when the block found it, when the
// ball has no body or the types differ no more, or kPatience armed frames
// on (the manager is not polling: a transformation running, a pause).
//
// A replayed tick whose pose a live frame did poll leaves a hit too (a
// rewind between the manager's detection and its Unphysicalize two frames
// later re-steps the ball inside the radius): it is dropped without a write
// or a line - the ball is inside the radius until it has no body.  The
// block's inputs are written only for a ball that left a transformer in its
// old type, which the level's graph does not allow.
//
// The ticks between a stalled client's last own tick and a resync's anchor
// exist in the server's world alone, stepped with a substitute for this
// member's input; the state carries the own ball's place after each of them
// (step GAP, protocol 44) and the host gives them to sample_place() before
// the re-step: the same test, on a place instead of the body.
//
// No CK object is made: one more object moves every later object's id, and
// with the ids the order of what the engine keeps by id (the first build's
// session parameter changed the row order of the s23 references' checkpoints).
//
// Only the public CK2 API and duck-typed physics backends (physics_direct,
// physics_view or a pointer to one: get_body_state), as game/depth_test.hpp.

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>

#include "CKAll.h"

#include <physics/physics_rt_api.h>

#include "menu_driver.hpp"

namespace bmmo::game {
    class trafo_catchup {
    public:
        static constexpr uint32_t kPatience = 20;   // armed live frames

        // Finds the manager's poll.  Empty when found, otherwise why not
        // (nothing is sampled then).  Call restore() first when a previous
        // session's may still be in place.
        std::string resolve(CKContext* context) {
            *this = trafo_catchup{};
            CKBehavior* ingame = context ? find_root_script(context, "Gameplay_Ingame") : nullptr;
            if (!ingame) return "Gameplay_Ingame is missing";
            CKBehavior* manager = find_sub_behavior(ingame, "Trafo Manager");
            if (!manager || find_sub_behavior(ingame, "Trafo Manager", 1)) return "Gameplay_Ingame has no single 'Trafo Manager'";
            CKBehavior *nearest = nullptr, *test = nullptr;
            for (int i = 0; i < manager->GetSubBehaviorCount(); ++i) {
                CKBehavior* sub = manager->GetSubBehavior(i);
                const char* prototype = sub && sub->IsUsingFunction() ? sub->GetPrototypeName() : nullptr;
                if (!prototype || std::strcmp(prototype, "Get Nearest In Group") != 0) continue;
                if (nearest) return "'Trafo Manager' has more than one Get Nearest In Group";
                nearest = sub;
            }
            if (!nearest) return "'Trafo Manager' has no Get Nearest In Group";
            for (int i = 0; i < manager->GetSubBehaviorLinkCount(); ++i) {
                CKBehaviorLink* link = manager->GetSubBehaviorLink(i);
                CKBehaviorIO* to = link ? link->GetOutBehaviorIO() : nullptr;
                if (!to || link->GetInBehaviorIO() != nearest->GetOutput(0)) continue;
                test = CKBehavior::Cast(to->GetOwner());
            }
            const char* prototype = test && test->IsUsingFunction() ? test->GetPrototypeName() : nullptr;
            if (!prototype || std::strcmp(prototype, "Test") != 0) return "the poll's Get Nearest In Group does not lead to a Test";
            // Test: Distance < B (CompOperator 3), A the block's Distance.
            int op = 0;
            float radius = 0.0f;
            CKParameterIn *op_in = test->GetInputParameter(0), *a = test->GetInputParameter(1), *b = test->GetInputParameter(2);
            if (!op_in || !a || !b || test->GetInputParameterValue(0, &op) != CK_OK || op != 3
                || a->GetRealSource() != nearest->GetOutputParameter(1) || b->GetGUID() != CKPGUID_FLOAT
                || test->GetInputParameterValue(2, &radius) != CK_OK || !(radius > 0.0f))
                return "the poll's Test is not 'Distance < a radius'";
            CKParameterIn* position = nearest->GetInputParameter(1);
            CKParameter* source = position ? position->GetRealSource() : nullptr;
            VxVector at(1.0f, 1.0f, 1.0f);
            if (!source || source->GetGUID() != CKPGUID_VECTOR || source->GetValue(&at, FALSE) != CK_OK
                || at.x != 0.0f || at.y != 0.0f || at.z != 0.0f)
                return "the poll's Position is not a vector at (0,0,0)";
            if (!nearest->GetInputParameter(2)) return "the poll has no Referential";
            nearest_ = nearest->GetID();
            position_ = source->GetID();
            radius_ = radius;
            return {};
        }

        bool resolved() const { return nearest_ != 0; }
        float radius() const { return radius_; }
        uint64_t caught() const { return caught_; }
        uint64_t dropped() const { return dropped_; }

        // The block as the level has it.
        void restore(CKContext* context) {
            if (context) disarm(context, 0);
            *this = trafo_catchup{};
        }

        // Before replayed tick `tick`: the poll on the own ball's body; the
        // first hit is kept.
        template <class Backend> void sample(CKContext* context, const Backend& b, uint32_t tick) {
            if (!nearest_ || missed_) return;
            CK3dEntity *ball = nullptr, *trafo = nullptr;
            float distance = 0.0f;
            if (!poll(context, b, ball, trafo, distance) || !(distance < radius_) || !types_differ(context, trafo, ball)) return;
            missed_ = trafo->GetID();
            missed_tick_ = tick;
            missed_distance_ = distance;
            missed_served_ = false;
            waited_ = 0;
        }

        // Step GAP: the same for the own ball's place after `tick`, a tick
        // only the server's world stepped (a resync state's own path).
        void sample_place(CKContext* context, uint32_t tick, const double place[3]) {
            if (!nearest_ || missed_) return;
            auto* nearest = context ? CKBehavior::Cast(context->GetObject(nearest_)) : nullptr;
            auto* group = nearest ? CKGroup::Cast(nearest->GetInputParameterObject(0)) : nullptr;
            auto* ball = group ? CK3dEntity::Cast(nearest->GetInputParameterObject(2)) : nullptr;
            CK3dEntity* trafo = nullptr;
            float distance = 0.0f;
            const VxVector at(static_cast<float>(place[0]), static_cast<float>(place[1]), static_cast<float>(place[2]));
            if (!ball || !nearest_member(group, ball, at, trafo, distance) || !(distance < radius_)
                || !types_differ(context, trafo, ball))
                return;
            missed_ = trafo->GetID();
            missed_tick_ = tick;
            missed_distance_ = distance;
            missed_served_ = true;
            waited_ = 0;
        }

        // Before a live frame's scripts: the block pointed at the missed
        // transformer once the ball is outside its radius (inside it the
        // level's poll has it: this frame, or it did and the transformation
        // runs).  A hit the ball can no longer take is forgotten.
        template <class Backend> void arm(CKContext* context, const Backend& b) {
            if (!missed_ || armed_) return;
            auto* nearest = context ? CKBehavior::Cast(context->GetObject(nearest_)) : nullptr;
            auto* trafo = nearest ? CK3dEntity::Cast(context->GetObject(missed_)) : nullptr;
            auto* position = trafo ? CKParameter::Cast(context->GetObject(position_)) : nullptr;
            CK3dEntity *ball = nullptr, *now = nullptr;
            float distance = 0.0f;
            if (!position || !poll(context, b, ball, now, distance) || !types_differ(context, trafo, ball)) {
                missed_ = 0;
                return;
            }
            if (now == trafo && distance < radius_) return;
            // The block's inputs for this frame: the transformer's place in
            // the world (no referential: the block then takes Position as it
            // is), and a Distance no Test passes until the block ran.
            VxVector at;
            trafo->GetPosition(&at, nullptr);
            CKParameterIn* referential = nearest->GetInputParameter(2);
            CKParameter* direct = referential->GetDirectSource();
            CKParameterIn* shared = referential->GetSharedSource();
            if (referential->SetDirectSource(nullptr) != CK_OK) return;
            referential_direct_ = direct ? direct->GetID() : 0;
            referential_shared_ = shared ? shared->GetID() : 0;
            position->SetValue(&at, sizeof(at));
            const float far_away = FLT_MAX;
            nearest->GetOutputParameter(1)->SetValue(&far_away, sizeof(far_away));
            armed_ = true;
        }

        // After that frame: the inputs put back.  A line to log when the
        // block found the transformer (the manager was at its poll, so no
        // live frame had polled the ball inside the radius; the
        // transformation runs from here) or the hit is given up.
        std::string disarm(CKContext* context, uint32_t tick) {
            if (!armed_) return {};
            armed_ = false;
            auto* nearest = context ? CKBehavior::Cast(context->GetObject(nearest_)) : nullptr;
            if (!nearest) return {};   // the level went: nothing to put back
            if (auto* position = CKParameter::Cast(context->GetObject(position_))) {
                const VxVector origin(0.0f, 0.0f, 0.0f);
                position->SetValue(&origin, sizeof(origin));
            }
            CKParameterIn* referential = nearest->GetInputParameter(2);
            if (referential_shared_) referential->ShareSourceWith(CKParameterIn::Cast(context->GetObject(referential_shared_)));
            else referential->SetDirectSource(CKParameter::Cast(context->GetObject(referential_direct_)));
            float distance = FLT_MAX;
            nearest->GetOutputParameterValue(1, &distance);
            CKObject* found = nearest->GetOutputParameterObject(0);
            const bool polled = distance < radius_ && found && found->GetID() == missed_;
            if (!polled && ++waited_ < kPatience) return {};
            ++(polled ? caught_ : dropped_);
            if (!polled && dropped_ > 8) {   // a pause inside a transformer's reach gives one up every kPatience frames
                missed_ = 0;
                return {};
            }
            char text[280];
            if (polled)
                std::snprintf(text, sizeof(text),
                              "trafo catch-up: the own ball was %.3f from %s (radius %.1f) %s %u and no live frame polled it "
                              "there; detected in the frame of tick %u, the transformation runs",
                              static_cast<double>(missed_distance_), name_of(found), static_cast<double>(radius_), where(),
                              missed_tick_, tick);
            else
                std::snprintf(text, sizeof(text),
                              "trafo catch-up: %s (the own ball %.3f from it %s %u) not polled in %u live frames, given up",
                              name_of(context->GetObject(missed_)), static_cast<double>(missed_distance_), where(), missed_tick_,
                              waited_);
            missed_ = 0;
            return text;
        }

    private:
        template <class B> static decltype(auto) backend_of(const B& b) {
            if constexpr (std::is_pointer_v<B>) return (*b);
            else return (b);
        }

        static const char* name_of(CKObject* object) { return object && object->GetName() ? object->GetName() : "?"; }

        // Where the kept hit was: a replayed tick's start, or a tick only the
        // server's world stepped.
        const char* where() const { return missed_served_ ? "after the server's tick" : "before re-stepped tick"; }

        // The block's answer for the active ball's body: the nearest member
        // of its group and the distance.  False without a ball, a body or a
        // member.
        template <class Backend>
        bool poll(CKContext* context, const Backend& b, CK3dEntity*& ball, CK3dEntity*& trafo, float& distance) const {
            auto* nearest = context ? CKBehavior::Cast(context->GetObject(nearest_)) : nullptr;
            auto* group = nearest ? CKGroup::Cast(nearest->GetInputParameterObject(0)) : nullptr;
            ball = group ? CK3dEntity::Cast(nearest->GetInputParameterObject(2)) : nullptr;
            if (!ball || !ball->GetName()) return false;
            bmmo_physics_body_state body{};
            std::string error;
            if (!backend_of(b).get_body_state(ball->GetName(), body, error)) return false;
            const VxVector at(static_cast<float>(body.position[0]), static_cast<float>(body.position[1]),
                              static_cast<float>(body.position[2]));
            return nearest_member(group, ball, at, trafo, distance);
        }

        // Get Nearest In Group's answer for the point `at`.
        static bool nearest_member(CKGroup* group, CK3dEntity* ball, const VxVector& at, CK3dEntity*& trafo, float& distance) {
            float best = FLT_MAX;
            trafo = nullptr;
            for (int i = 0; group && i < group->GetObjectCount(); ++i) {
                auto* member = CK3dEntity::Cast(group->GetObject(i));
                if (!member || member == ball) continue;
                VxVector place;
                member->GetPosition(&place, nullptr);
                const float square = SquareMagnitude(place - at);
                if (square < best) {
                    best = square;
                    trafo = member;
                }
            }
            distance = sqrtf(best);
            return trafo != nullptr;
        }

        // Ist Trafo != Ball?: both carry TrafoType and the values differ.
        static bool types_differ(CKContext* context, CKBeObject* trafo, CKBeObject* ball) {
            const int type = context->GetAttributeManager()->GetAttributeTypeByName(const_cast<CKSTRING>("TrafoType"));
            CKParameterOut* a = type >= 0 && trafo && ball ? trafo->GetAttributeParameter(type) : nullptr;
            CKParameterOut* c = a ? ball->GetAttributeParameter(type) : nullptr;
            if (!c) return false;
            const int size = a->GetDataSize();
            return size != c->GetDataSize() || std::memcmp(a->GetReadDataPtr(), c->GetReadDataPtr(), static_cast<size_t>(size)) != 0;
        }

        CK_ID nearest_ = 0, position_ = 0;
        CK_ID missed_ = 0, referential_direct_ = 0, referential_shared_ = 0;
        float radius_ = 0.0f, missed_distance_ = 0.0f;
        bool armed_ = false, missed_served_ = false;
        uint32_t waited_ = 0, missed_tick_ = 0;
        uint64_t caught_ = 0, dropped_ = 0;
    };
}

#include "update_view.hpp"
#include "CKAll.h"

#include <cstring>
#include <string_view>

namespace bmmo::sim {
    namespace {
        // A hidden child can still supply the context membership of its
        // visible parent. The games here use one render context.
        bool attached(CK3dEntity* object, CKRenderContext* context) {
            if (object->IsInRenderContext(context)) return true;
            for (int i = 0; i < object->GetChildrenCount(); ++i)
                if (attached(object->GetChild(i), context)) return true;
            return false;
        }

        // The parsed prefix contains exactly these children. A visible
        // descendant keeps a hidden branch alive unless the hide is hierarchical.
        bool parsed(CK3dEntity* object, CKRenderContext* context) {
            const auto flags = object->GetMoveableFlags();
            if (flags & VX_MOVEABLE_VISIBLE) return attached(object, context);
            if (flags & VX_MOVEABLE_HIERARCHICALHIDE) return false;
            for (int i = 0; i < object->GetChildrenCount(); ++i)
                if (parsed(object->GetChild(i), context)) return true;
            return false;
        }

        enum class reach { outside, partial, inside };

        // Every ancestor of an eligible sprite has a parsed child. Only the sprite
        // itself can be a leaf. Its own quad is tested after it turns.
        reach ancestors(CK3dEntity* object, CKRenderContext* context) {
            if (!object) return reach::partial;
            const auto flags = object->GetMoveableFlags();
            if (!(flags & VX_MOVEABLE_VISIBLE) && (flags & VX_MOVEABLE_HIERARCHICALHIDE)) return reach::outside;
            const auto parent = ancestors(object->GetParent(), context);
            if (parent != reach::partial) return parent;
            if (!object->IsInViewFrustrumHierarchic(context)) return reach::outside;
            return object->IsAllInsideFrustrum() ? reach::inside : reach::partial;
        }

        bool needs_position(CKSprite3D* sprite, CK3dEntity* parent) {
            if (!parent) return false;
            // Only the six orbiting children read back their local position in the stock game.
            const char* name = sprite->GetName();
            constexpr std::string_view prefix = "P_Extra_Point_Ball";
            if (!name || std::strncmp(name, prefix.data(), prefix.size()) != 0) return false;
            if (name[prefix.size()] < '1' || name[prefix.size()] > '6') return false;
            // Facing preserves world translation. Predict the stored row using
            // the same non-aliasing product, including its rounding and signed zeros.
            VxMatrix local;
            Vx3DMultiplyMatrix(local, parent->GetInverseWorldMatrix(), sprite->GetWorldMatrix());
            return std::memcmp(&local[3], &sprite->GetLocalMatrix()[3], sizeof(VxVector)) != 0;
        }

        void face(CKSprite3D* sprite, const VxMatrix& view) {
            VxMatrix world = sprite->GetWorldMatrix();
            switch (sprite->GetMode()) {
            case VXSPRITE3D_BILLBOARD:
                for (int i = 0; i < 3; ++i) world[i] = view[i];
                break;
            case VXSPRITE3D_XROTATE: {
                VxVector front(0, -view[1][2], view[1][1]);
                front.Normalize();
                VxVector up(0, front.z, -front.y);
                up.Normalize();
                world[0].Set(1, 0, 0);
                world[1].Set(up.x, up.y, up.z);
                world[2].Set(front.x, front.y, front.z);
                break;
            }
            case VXSPRITE3D_YROTATE: {
                VxVector right(view[2][2], 0, -view[2][0]);
                right.Normalize();
                VxVector front(-right.z, 0, right.x);
                front.Normalize();
                world[0].Set(right.x, right.y, right.z);
                world[1].Set(0, 1, 0);
                world[2].Set(front.x, front.y, front.z);
                break;
            }
            default:
                return;
            }
            sprite->SetWorldMatrix(world, TRUE);
        }
    }

    // The original game turns camera-facing sprites, including extra-point
    // balls, toward the camera while drawing. We confirmed in the retail
    // game that this recomputes their position relative to their parent.
    // Rounding changes the last bits. TT Extra reads that position on the
    // next step, so a ball can move by a hair and in an extreme case be
    // collected one frame earlier or later. A skipped draw must do this too.
    // Aim cameras and lights first, then set the view for culling, then turn
    // the sprites reached by that view. Public CK calls keep this independent
    // of the renderer's private layout. Never call this as well as Render()
    // for a step. Aiming again uses the previous up vector and can change it.
    void UpdateViewWithoutDrawing(CKRenderContext* context, view_update mode) {
        if (mode == view_update::off) return;
        const auto flags = context->GetCurrentRenderOptions();
        if (flags & CK_RENDER_SKIPALL) return;
        context->PrepareCameras(static_cast<CK_RENDER_FLAGS>(flags));
        CK3dEntity* eye = context->GetViewpoint();
        if (!eye || (flags & (CK_RENDER_SKIP3D | CK_RENDER_SKIPDRAWSCENE))) return;
        CKContext* world = context->GetCKContext();
        const int count = world->GetObjectsCountByClassID(CKCID_SPRITE3D);
        const CK_ID* ids = world->GetObjectsListByClassID(CKCID_SPRITE3D);
        CK3dEntity* previous = nullptr;
        reach path = reach::partial;
        bool installed = false;
        for (int i = 0; i < count; ++i) {
            auto* sprite = static_cast<CKSprite3D*>(world->GetObject(ids[i]));
            if (!sprite || !sprite->IsToBeRendered() || !sprite->IsInRenderContext(context)) continue;
            CK3dEntity* parent = sprite->GetParent();
            if (mode == view_update::score_positions && !needs_position(sprite, parent)) continue;
            if (!installed) {
                context->SetViewTransformationMatrix(eye->GetInverseWorldMatrix());
                installed = true;
            }
            if (parent != previous) {
                previous = parent;
                path = ancestors(parent, context);
            }
            if (path == reach::outside) continue;
            if (path == reach::partial) {
                bool has_child = false;
                for (int j = 0; j < sprite->GetChildrenCount() && !has_child; ++j)
                    has_child = parsed(sprite->GetChild(j), context);
                if (has_child && !sprite->IsInViewFrustrumHierarchic(context)) continue;
            }
            face(sprite, eye->GetWorldMatrix());
        }
    }
}

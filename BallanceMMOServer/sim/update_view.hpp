#pragma once

class CKRenderContext;

namespace bmmo::sim {
    enum class view_update { off, score_positions, full };

    void UpdateViewWithoutDrawing(CKRenderContext* context, view_update mode);
}

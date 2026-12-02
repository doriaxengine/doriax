// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

namespace doriax::editor{

    enum class CursorSelected{
        POINTER,
        HAND
    };

    enum class GizmoSelected{
        TRANSLATE,
        ROTATE,
        SCALE,
        OBJECT2D
    };

    enum class GizmoSideSelected{
        NONE,
        X,
        Y,
        Z,
        XY,
        XZ,
        YZ,
        XYZ
    };

    enum class Gizmo2DSideSelected{
        NONE,
        NX_NY, // -X -Y
        NX, // -X
        NX_PY, // -X +Y
        PY, // +Y
        PX_PY, // +X +Y
        PX, // +X
        PX_NY, // +X -Y
        NY, // -Y
        CENTER
    };

    enum class AnchorSideSelected{
        NONE,
        LEFT_TOP,
        RIGHT_TOP,
        LEFT_BOTTOM,
        RIGHT_BOTTOM,
        ALL
    };

}


// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef WATERGRID_H
#define WATERGRID_H

#include "component/CameraComponent.h"
#include "component/WaterComponent.h"

namespace doriax {

    // Rings of cells around the eye, each twice as large, placed by water.vert
    class DORIAX_API WaterGrid {
    public:
        static constexpr unsigned int MIN_CELLS = 32; // across a ring
        static constexpr unsigned int MAX_CELLS = 256;
        static constexpr unsigned int MAX_RINGS = 16;

        struct View {
            Matrix4 modelMatrix; // without the scale
            Vector2 halfSize;
            Vector2 eye; // in cells of the first ring
            float cellSize = 0.0f;
            float change = 0.0f; // of the first ring to the next cell size
        };

        static unsigned int getCells(const WaterComponent& water);
        static float getCellSize(const WaterComponent& water);
        static unsigned int getRings(const WaterComponent& water, const Vector2& worldSize);
        static Vector2 getWorldSize(const WaterComponent& water, const Matrix4& modelMatrix);

        static void build(unsigned int cells, unsigned int rings, std::vector<Vector3>& vertices,
                std::vector<uint32_t>& indices, std::vector<WaterGridBlock>& blocks);

        static View getView(const WaterComponent& water, const Matrix4& modelMatrix, const CameraComponent& camera, const Vector3& eye);
        static AABB getBlockArea(const WaterComponent& water, const View& view, const WaterGridBlock& block);
    };

}

#endif //WATERGRID_H

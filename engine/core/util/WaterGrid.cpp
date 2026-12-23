// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "WaterGrid.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

using namespace doriax;

namespace {
    constexpr float CELLS_PER_WAVE = 6.0f; // the shortest one
    constexpr float USUAL_ZOOM = 0.57735f; // of a camera with 60 degrees

    // the middle ones, then around, so a view has few runs of blocks
    constexpr int BLOCKS[16][2] = {
        {1, 1}, {2, 1}, {1, 2}, {2, 2},
        {3, 2}, {3, 3}, {2, 3}, {1, 3}, {0, 3}, {0, 2}, {0, 1}, {0, 0}, {1, 0}, {2, 0}, {3, 0}, {3, 1}
    };
}

unsigned int WaterGrid::getCells(const WaterComponent& water) {
    return std::clamp(water.subdivisions, MIN_CELLS, MAX_CELLS) / 4 * 4;
}

float WaterGrid::getCellSize(const WaterComponent& water) {
    return std::max(water.waveLength, 0.01f) * WATER_SHORTEST_WAVE / CELLS_PER_WAVE;
}

unsigned int WaterGrid::getRings(const WaterComponent& water, const Vector2& worldSize) {
    const float reach = getCellSize(water) * (float)(getCells(water) / 2 - 2);
    // one more, for an eye outside of the water
    const float rings = 2.0f + std::ceil(std::log2(std::max(std::max(worldSize.x, worldSize.y) / reach, 1.0f)));
    return (unsigned int)std::clamp(rings, 1.0f, (float)MAX_RINGS);
}

Vector2 WaterGrid::getWorldSize(const WaterComponent& water, const Matrix4& modelMatrix) {
    return Vector2(std::abs(water.size.x) * std::hypot(modelMatrix[0][0], modelMatrix[0][2]),
        std::abs(water.size.y) * std::hypot(modelMatrix[2][0], modelMatrix[2][2]));
}

void WaterGrid::build(unsigned int cells, unsigned int rings, std::vector<Vector3>& vertices,
        std::vector<uint32_t>& indices, std::vector<WaterGridBlock>& blocks) {
    const int size = (int)cells;
    const int half = size / 2;
    const int quarter = size / 4;

    vertices.clear();
    indices.clear();
    blocks.clear();

    auto addCell = [&](uint32_t i0, uint32_t i1, uint32_t i2, uint32_t i3) {
        indices.insert(indices.end(), {i0, i2, i1, i1, i2, i3});
    };
    auto addBlock = [&](size_t first, unsigned int ring, int minX, int minZ, int maxX, int maxZ) {
        blocks.push_back({(unsigned int)first, (unsigned int)(indices.size() - first), ring,
            (int16_t)minX, (int16_t)minZ, (int16_t)maxX, (int16_t)maxZ});
    };
    // one cell wide, water.vert moves it to the side that is open
    auto addStrip = [&](float part, int from, int to, bool alongX) {
        const uint32_t base = (uint32_t)vertices.size();
        for (int i = from; i <= to; i++) {
            for (int side = 0; side < 2; side++) {
                vertices.push_back(alongX ? Vector3((float)i, part, (float)side) : Vector3((float)side, part, (float)i));
            }
        }
        for (uint32_t i = 0; i < (uint32_t)(to - from); i++) {
            const uint32_t v = base + i * 2;
            if (alongX) {
                addCell(v, v + 2, v + 1, v + 3);
            } else {
                addCell(v, v + 1, v + 2, v + 3);
            }
        }
    };

    constexpr uint32_t NONE = ~0u;
    std::vector<uint32_t> lattice;
    for (unsigned int ring = 0; ring < rings; ring++) {
        const float level = (float)(ring * 4);
        lattice.assign((size_t)(size + 1) * (size + 1), NONE);
        auto getVertex = [&](int x, int z) {
            uint32_t& index = lattice[(size_t)(z + half) * (size + 1) + (x + half)];
            if (index == NONE) {
                index = (uint32_t)vertices.size();
                vertices.push_back(Vector3((float)x, level, (float)z));
            }
            return index;
        };

        for (int b = ring == 0 ? 0 : 4; b < 16; b++) {
            const size_t first = indices.size();
            const int minX = BLOCKS[b][0] * quarter - half;
            const int minZ = BLOCKS[b][1] * quarter - half;
            for (int z = minZ; z < minZ + quarter; z++) {
                for (int x = minX; x < minX + quarter; x++) {
                    // one cell wider than the ring inside, which moves by half as much
                    if (ring > 0 && x >= -quarter && x <= quarter && z >= -quarter && z <= quarter)
                        continue;
                    addCell(getVertex(x, z), getVertex(x + 1, z), getVertex(x, z + 1), getVertex(x + 1, z + 1));
                }
            }
            addBlock(first, ring, minX, minZ, minX + quarter, minZ + quarter);
        }

        if (ring > 0) {
            const size_t first = indices.size();
            addStrip(level + 1.0f, -quarter, quarter + 1, false);
            addStrip(level + 2.0f, -quarter, quarter, true);
            addBlock(first, ring, -quarter, -quarter, quarter + 1, quarter + 1);
        }
    }
}

WaterGrid::View WaterGrid::getView(const WaterComponent& water, const Matrix4& modelMatrix, const CameraComponent& camera, const Vector3& eye) {
    View view;
    const float scaleX = std::max(std::hypot(modelMatrix[0][0], modelMatrix[0][2]), 1.0e-6f);
    const float scaleZ = std::max(std::hypot(modelMatrix[2][0], modelMatrix[2][2]), 1.0e-6f);
    view.modelMatrix = modelMatrix * Matrix4::scaleMatrix(Vector3(1.0f / scaleX, 1.0f, 1.0f / scaleZ));
    view.halfSize = getWorldSize(water, modelMatrix) * 0.5f;

    // under the eye, or in the middle of an orthographic view
    Vector3 focus = eye;
    float distance = std::abs(eye.y - modelMatrix[3][1]);
    if (camera.type == CameraType::CAMERA_PERSPECTIVE) {
        distance *= std::tan(camera.yfov * 0.5f) / USUAL_ZOOM;
    } else {
        const float fall = camera.worldDirection.y;
        if (std::abs(fall) > 0.05f)
            focus -= camera.worldDirection * ((eye.y - modelMatrix[3][1]) / fall);
        distance = std::abs(camera.topClip - camera.bottomClip) * 0.5f / USUAL_ZOOM;
    }

    const Matrix4& m = view.modelMatrix;
    const float x = focus.x - m[3][0];
    const float z = focus.z - m[3][2];
    const float det = m[0][0] * m[2][2] - m[2][0] * m[0][2];
    Vector2 local;
    if (std::abs(det) > 1.0e-6f)
        local = Vector2((m[2][2] * x - m[2][0] * z) / det, (m[0][0] * z - m[0][2] * x) / det);

    // larger cells from high above, or where the rings would not reach
    const float cells = (float)std::max(water.gridCells, MIN_CELLS);
    const float cell = getCellSize(water);
    const float farthest = std::max(std::abs(local.x) + view.halfSize.x, std::abs(local.y) + view.halfSize.y);
    const float reach = cell * (cells * 0.5f - 2.0f) * std::exp2((float)std::max(water.gridRings, 1u) - 1.0f);
    const float growth = std::log2(std::max(std::max(4.0f * distance / (cells * cell), 2.0f * farthest / reach), 1.0f));

    view.cellSize = std::ldexp(cell, (int)growth);
    view.change = growth - std::floor(growth);
    view.eye = local / view.cellSize;
    return view;
}

AABB WaterGrid::getBlockArea(const WaterComponent& water, const View& view, const WaterGridBlock& block) {
    const float cell = std::ldexp(1.0f, (int)block.ring);
    const float middleX = 2.0f * std::floor(std::floor(view.eye.x / cell) * 0.5f);
    const float middleZ = 2.0f * std::floor(std::floor(view.eye.y / cell) * 0.5f);
    const float size = cell * view.cellSize;

    // the outer points move by up to a cell
    const float minX = std::max((middleX + (float)block.minX - 1.0f) * size, -view.halfSize.x);
    const float minZ = std::max((middleZ + (float)block.minZ - 1.0f) * size, -view.halfSize.y);
    const float maxX = std::min((middleX + (float)block.maxX) * size, view.halfSize.x);
    const float maxZ = std::min((middleZ + (float)block.maxZ) * size, view.halfSize.y);
    if (minX >= maxX || minZ >= maxZ)
        return AABB();

    return view.modelMatrix * AABB(minX, 0.0f, minZ, maxX, 0.0f, maxZ);
}

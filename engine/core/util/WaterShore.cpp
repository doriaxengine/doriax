// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "WaterShore.h"

#include "math/FloatPacking.h"

#include <algorithm>
#include <cmath>

using namespace doriax;

namespace {
    constexpr int SIZE = WaterShore::SIZE;
    constexpr int COUNT = SIZE * SIZE;

    constexpr float LEASH = 24.0f; // texels the point goes before a map follows it
    constexpr float STEP = 8.0f; // texels a map moves by
    constexpr float FARTHEST = 1.0e8f; // world units
    constexpr float FADE = 0.06f; // of a map into the next one, as in water_surf.glsl
    constexpr float BEACH = 3.0f; // the slope is of so much ground each way
    constexpr float STEEP = 0.35f; // slope where the surf starts to shrink
    constexpr float CLIFF = 0.9f; // slope without surf

    // a piece of the shore line, in texels
    struct Segment {
        int column, row;
        float x0, z0, x1, z1;
        float slope;
    };

    float smoothstep(float edge0, float edge1, float x) {
        const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    float getSquareDistance(const Segment& s, float x, float z) {
        const float dx = s.x1 - s.x0;
        const float dz = s.z1 - s.z0;
        const float length = std::max(dx * dx + dz * dz, 1.0e-8f);
        const float t = std::clamp(((x - s.x0) * dx + (z - s.z0) * dz) / length, 0.0f, 1.0f);
        const float ox = x - s.x0 - t * dx;
        const float oz = z - s.z0 - t * dz;
        return ox * ox + oz * oz;
    }

    // linear between texels, as the terrain is drawn
    void addField(const WaterShore::HeightField& field, const Vector2& corner, float texel, std::vector<float>& heights) {
        const float scale = field.height / (field.wide ? 65535.0f : 255.0f);
        auto read = [&](int x, int z) {
            const size_t index = (size_t)std::clamp(z, 0, field.depth - 1) * field.width + std::clamp(x, 0, field.width - 1);
            const unsigned char* t = &field.texels[index * field.stride];
            return (float)(field.wide ? t[0] | (t[1] << 8) : t[0]);
        };

        for (int t = 0; t < COUNT; t++) {
            const float wx = corner.x + ((float)(t % SIZE) + 0.5f) * texel;
            const float wz = corner.y + ((float)(t / SIZE) + 0.5f) * texel;
            const float u = field.across.x * wx + field.across.y * wz + field.across.z;
            const float v = field.along.x * wx + field.along.y * wz + field.along.z;
            if (!(u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f))
                continue;

            const float fx = u * (float)field.width - 0.5f;
            const float fz = v * (float)field.depth - 0.5f;
            const int x = (int)std::floor(fx);
            const int z = (int)std::floor(fz);
            const float ax = fx - (float)x;
            const float az = fz - (float)z;
            const float top = read(x, z) * (1.0f - ax) + read(x + 1, z) * ax;
            const float bottom = read(x, z + 1) * (1.0f - ax) + read(x + 1, z + 1) * ax;
            heights[t] = std::max(heights[t], field.level + scale * (top * (1.0f - az) + bottom * az));
        }
    }

    void addTriangles(const std::vector<Vector3>& triangles, const Vector2& corner, float texel, std::vector<float>& heights) {
        for (size_t i = 0; i + 2 < triangles.size(); i += 3) {
            float x[3], z[3];
            for (int j = 0; j < 3; j++) {
                x[j] = (triangles[i + j].x - corner.x) / texel - 0.5f;
                z[j] = (triangles[i + j].z - corner.y) / texel - 0.5f;
            }
            const float area = (x[1] - x[0]) * (z[2] - z[0]) - (z[1] - z[0]) * (x[2] - x[0]);
            if (!(std::abs(area) > 1.0e-6f))
                continue;

            const auto rangeX = std::minmax({x[0], x[1], x[2]});
            const auto rangeZ = std::minmax({z[0], z[1], z[2]});
            const int firstX = (int)std::ceil(std::clamp(rangeX.first, 0.0f, (float)SIZE));
            const int firstZ = (int)std::ceil(std::clamp(rangeZ.first, 0.0f, (float)SIZE));
            for (int row = firstZ; row < SIZE && (float)row <= rangeZ.second; row++) {
                for (int column = firstX; column < SIZE && (float)column <= rangeX.second; column++) {
                    const float px = (float)column - x[0];
                    const float pz = (float)row - z[0];
                    const float v = (px * (z[2] - z[0]) - pz * (x[2] - x[0])) / area;
                    const float w = (pz * (x[1] - x[0]) - px * (z[1] - z[0])) / area;
                    if (v < -0.0001f || w < -0.0001f || v + w > 1.0001f)
                        continue;

                    const float base = triangles[i].y;
                    float& height = heights[row * SIZE + column];
                    height = std::max(height, base + v * (triangles[i + 1].y - base) + w * (triangles[i + 2].y - base));
                }
            }
        }
    }

    // where the ground meets the water, in each square between four texels
    std::vector<Segment> findShore(const std::vector<float>& heights, float texel) {
        const int reach = (int)(BEACH / texel);
        const float span = (float)(reach * 2 + 1) * texel;
        auto read = [&](int x, int z) {
            return heights[std::clamp(z, 0, SIZE - 1) * SIZE + std::clamp(x, 0, SIZE - 1)];
        };

        std::vector<Segment> segments;
        for (int z = 0; z + 1 < SIZE; z++) {
            for (int x = 0; x + 1 < SIZE; x++) {
                const int corners[5][2] = {{x, z}, {x + 1, z}, {x + 1, z + 1}, {x, z + 1}, {x, z}};
                float points[4][2];
                int count = 0;
                for (int i = 0; i < 4; i++) {
                    const float a = read(corners[i][0], corners[i][1]);
                    const float b = read(corners[i + 1][0], corners[i + 1][1]);
                    if ((a > 0.0f) == (b > 0.0f))
                        continue;
                    const float t = a / (a - b);
                    points[count][0] = (float)corners[i][0] + t * (float)(corners[i + 1][0] - corners[i][0]);
                    points[count][1] = (float)corners[i][1] + t * (float)(corners[i + 1][1] - corners[i][1]);
                    count++;
                }
                if (count == 0)
                    continue;

                const float dx = read(x + 1 + reach, z) - read(x - reach, z);
                const float dz = read(x, z + 1 + reach) - read(x, z - reach);
                const float slope = std::min(std::sqrt(dx * dx + dz * dz) / span, 2.0f);
                for (int i = 0; i < count; i += 2) {
                    segments.push_back({x, z, points[i][0], points[i][1], points[i + 1][0], points[i + 1][1], slope});
                }
            }
        }
        return segments;
    }

    // the nearest piece to each texel, passed on from neighbour to neighbour
    void spreadShore(const std::vector<Segment>& segments, std::vector<int>& nearest, std::vector<float>& square) {
        nearest.assign(COUNT, -1);
        square.assign(COUNT, WaterShore::FAR_AWAY * WaterShore::FAR_AWAY);
        auto read = [&](int x, int z) {
            return x >= 0 && x < SIZE && z >= 0 && z < SIZE ? nearest[z * SIZE + x] : -1;
        };
        auto look = [&](int x, int z, int index) {
            if (index < 0 || index == nearest[z * SIZE + x])
                return;
            const float distance = getSquareDistance(segments[index], (float)x, (float)z);
            if (distance < square[z * SIZE + x]) {
                square[z * SIZE + x] = distance;
                nearest[z * SIZE + x] = index;
            }
        };

        for (int i = 0; i < (int)segments.size(); i++) {
            for (int j = 0; j < 4; j++) {
                look(segments[i].column + j % 2, segments[i].row + j / 2, i);
            }
        }
        for (int way : {1, -1}) {
            for (int row = 0; row < SIZE; row++) {
                const int z = way > 0 ? row : SIZE - 1 - row;
                for (int i = 0; i < SIZE * 2; i++) {
                    const int x = i < SIZE ? i : SIZE * 2 - 1 - i;
                    look(x, z, read(i < SIZE ? x - 1 : x + 1, z));
                    for (int side = -1; side <= 1; side++) {
                        look(x, z, read(x + side, z - way));
                    }
                }
            }
        }
    }

    // the mean or the largest value of a square around each texel
    void filter(std::vector<float>& values, int radius, bool mean) {
        for (int stride : {1, SIZE}) {
            const std::vector<float> from = values;
            for (int t = 0; t < COUNT; t++) {
                const int position = t / stride % SIZE;
                float sum = 0.0f;
                float largest = 0.0f;
                for (int i = -radius; i <= radius; i++) {
                    const float value = from[t + (std::clamp(position + i, 0, SIZE - 1) - position) * stride];
                    sum += value;
                    largest = std::max(largest, value);
                }
                values[t] = mean ? sum / (float)(radius * 2 + 1) : largest;
            }
        }
    }
}

void WaterShore::setGround(std::shared_ptr<const Ground> ground) {
    this->ground = std::move(ground);
    version++;
}

bool WaterShore::hasGround() const {
    return ground && !(ground->fields.empty() && ground->triangles.empty());
}

bool WaterShore::isReady() const {
    return maps[0].version > 0;
}

Vector2 WaterShore::getCorner(int map) const {
    return Vector2((float)maps[map].x, (float)maps[map].z) * getTexel(map);
}

void WaterShore::readMap(int index, float x, float z, float (&values)[CHANNELS]) const {
    const Map& map = maps[index];
    const float fx = std::clamp(x / getTexel(index) - (float)map.x - 0.5f, 0.0f, (float)(SIZE - 1));
    const float fz = std::clamp(z / getTexel(index) - (float)map.z - 0.5f, 0.0f, (float)(SIZE - 1));
    const int column = std::min((int)fx, SIZE - 2);
    const int row = std::min((int)fz, SIZE - 2);
    const float ax = fx - (float)column;
    const float az = fz - (float)row;
    for (int c = 0; c < CHANNELS; c++) {
        const float* v = &map.channels[c][row * SIZE + column];
        values[c] = (v[0] * (1.0f - ax) + v[1] * ax) * (1.0f - az) + (v[SIZE] * (1.0f - ax) + v[SIZE + 1] * ax) * az;
    }
}

void WaterShore::build(int index, const Ground& ground) {
    const float texel = getTexel(index);
    const Vector2 corner = Vector2((float)next.x, (float)next.z) * texel;
    const bool outermost = index == LEVELS - 1;
    for (auto& channel : next.channels) {
        channel.assign(COUNT, 0.0f);
    }
    auto& [distances, heights, power, slopes, room] = next.channels;

    std::fill(heights.begin(), heights.end(), -FAR_AWAY);
    for (const HeightField& field : ground.fields) {
        addField(field, corner, texel, heights);
    }
    addTriangles(ground.triangles, corner, texel, heights);
    for (float& height : heights) {
        height -= next.level;
    }

    std::vector<int> nearest;
    std::vector<float> square;
    const std::vector<Segment> segments = findShore(heights, texel);
    spreadShore(segments, nearest, square);
    for (int t = 0; t < COUNT; t++) {
        const int column = t % SIZE;
        const int row = t / SIZE;
        float away = std::min(std::sqrt(square[t]) * texel, FAR_AWAY);
        if (nearest[t] >= 0) {
            slopes[t] = segments[nearest[t]].slope;
        }
        if (!outermost) {
            float values[CHANNELS];
            readMap(index + 1, corner.x + ((float)column + 0.5f) * texel, corner.y + ((float)row + 0.5f) * texel, values);
            room[t] = values[ROOM];

            // a nearer shore may be out of this map
            const float edge = ((float)std::min({column, row, SIZE - 1 - column, SIZE - 1 - row}) + 0.5f) * texel;
            if (away > edge && std::abs(values[DISTANCE]) < away) {
                away = std::abs(values[DISTANCE]);
                slopes[t] = values[SLOPE];
            }
        }
        distances[t] = heights[t] > 0.0f ? away : -away;
    }
    filter(slopes, (int)(BEACH / texel), true);

    // no waves in a pond or a narrow river
    if (outermost) {
        for (int t = 0; t < COUNT; t++) {
            room[t] = std::max(-distances[t], 0.0f);
        }
        filter(room, std::min((int)std::ceil(next.room / texel), SIZE / 4), false);
        for (float& value : room) {
            value = smoothstep(0.4f, 1.0f, value / next.room);
        }
        filter(room, 2, true);
    }
    for (int t = 0; t < COUNT; t++) {
        power[t] = room[t] * (1.0f - smoothstep(STEEP, CLIFF, slopes[t]));
    }
}

void WaterShore::update(const Vector2& center, float level, float room) {
    if (building >= 0) {
        if (!loop.isDone())
            return;
        loop.finish();

        std::swap(maps[building], next);
        texels.resize((size_t)COUNT * PACKED * LEVELS);
        for (int c = 0; c < PACKED; c++) {
            for (int t = 0; t < COUNT; t++) {
                texels[(size_t)(building * COUNT + t) * PACKED + c] = toHalfFloat(maps[building].channels[c][t]);
            }
        }
        building = -1;
        pendingUpload = true;
    }

    // a map can't follow a NaN or what no int holds, and finish() would wait for it
    const float reach = std::abs(center.x) + std::abs(center.y) + std::abs(level) + std::abs(room);
    if (!ground || !(reach < FARTHEST))
        return;

    // the larger ones first, the smaller look into them
    for (int i = LEVELS - 1; i >= 0; i--) {
        const Map& map = maps[i];
        const float x = center.x / getTexel(i) - (float)(SIZE / 2);
        const float z = center.y / getTexel(i) - (float)(SIZE / 2);
        if (map.version == version && std::abs(map.level - level) < 0.01f && map.room == room &&
                std::abs(x - (float)map.x) <= LEASH && std::abs(z - (float)map.z) <= LEASH)
            continue;

        next.x = (int)(std::round(x / STEP) * STEP);
        next.z = (int)(std::round(z / STEP) * STEP);
        next.level = level;
        next.room = room;
        next.version = version;
        building = i;
        loop.start(1, [this, i, ground = ground](size_t) { build(i, *ground); });
        return;
    }
}

void WaterShore::finish(const Vector2& center, float level, float room) {
    do {
        loop.finish();
        update(center, level, room);
    } while (building >= 0);
}

WaterShore::Point WaterShore::getPoint(const Vector2& p) const {
    float values[CHANNELS] = {-FAR_AWAY, -FAR_AWAY};
    for (int i = LEVELS - 1; i >= 0; i--) {
        const float x = p.x / getTexel(i) - (float)maps[i].x;
        const float z = p.y / getTexel(i) - (float)maps[i].z;
        const float inside = std::min({x, z, (float)SIZE - x, (float)SIZE - z}) / (float)SIZE;
        if (inside <= 0.0f)
            continue;

        float found[CHANNELS];
        readMap(i, p.x, p.y, found);
        const float share = i < LEVELS - 1 ? smoothstep(0.0f, FADE, inside) : 1.0f;
        for (int c = 0; c < CHANNELS; c++) {
            values[c] += (found[c] - values[c]) * share;
        }
    }
    return {values[DISTANCE], values[HEIGHT], values[POWER], values[SLOPE]};
}

bool WaterShore::takeUpload() {
    const bool pending = pendingUpload;
    pendingUpload = false;
    return pending;
}

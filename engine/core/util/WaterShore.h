// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef WATERSHORE_H
#define WATERSHORE_H

#include "Export.h"
#include "math/Vector2.h"
#include "math/Vector3.h"
#include "thread/ParallelLoop.h"
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace doriax {

    // The beaches around a point, in maps each four times larger
    class DORIAX_API WaterShore {
    public:
        static constexpr int LEVELS = 3;
        static constexpr int SIZE = 256; // texels across a map
        static constexpr float TEXEL = 0.5f; // of the first map
        static constexpr float FAR_AWAY = 4096.0f;

        struct HeightField {
            Vector3 across, along; // world (x, z, 1) to 0-1 over the columns and rows
            float level = 0.0f; // world height of a zero
            float height = 0.0f;
            int width = 0;
            int depth = 0;
            int stride = 1; // bytes of a texel
            bool wide = false; // 16 bits
            std::vector<unsigned char> texels;
        };

        struct Ground {
            std::vector<HeightField> fields;
            std::vector<Vector3> triangles; // in world space
        };

        struct Point {
            float distance; // inland, less than zero at sea
            float height; // of the ground over the still water
            float power; // share of the surf that gets here
            float slope; // of the beach
        };

    private:
        // the room is how open the sea is around, the shaders do not need it
        enum Channel { DISTANCE, HEIGHT, POWER, SLOPE, PACKED, ROOM = PACKED, CHANNELS };

        struct Map {
            int x = 0; // world texel of its corner
            int z = 0;
            float level = 0.0f;
            float room = 0.0f;
            unsigned int version = 0; // of the ground it shows
            std::array<std::vector<float>, CHANNELS> channels;
        };

        std::shared_ptr<const Ground> ground;
        unsigned int version = 0;
        std::array<Map, LEVELS> maps;
        Map next;
        int building = -1; // the map that next replaces
        std::vector<uint16_t> texels;
        bool pendingUpload = false;
        ParallelLoop loop; // the last, it writes on the others

        void readMap(int index, float x, float z, float (&values)[CHANNELS]) const;
        void build(int index, const Ground& ground);

    public:
        void setGround(std::shared_ptr<const Ground> ground);
        bool hasGround() const;

        // starts a map that is behind, the waves come where the sea is this wide
        void update(const Vector2& center, float level, float room);
        void finish(const Vector2& center, float level, float room);

        bool isReady() const;
        static float getTexel(int map) { return TEXEL * (float)(1 << (map * 2)); }
        Vector2 getCorner(int map) const;
        Point getPoint(const Vector2& p) const;

        const std::vector<uint16_t>& getTexels() const { return texels; }
        bool takeUpload();
    };

}

#endif //WATERSHORE_H

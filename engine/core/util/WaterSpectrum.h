// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef WATERSPECTRUM_H
#define WATERSPECTRUM_H

#include "Export.h"
#include "math/Vector2.h"
#include "math/Vector3.h"
#include "thread/ParallelLoop.h"
#include <array>
#include <cstdint>
#include <vector>

namespace doriax {

    // The waves of a windy sea, in tiles made by Fourier transforms
    class DORIAX_API WaterSpectrum {
    public:
        static constexpr int TILES = 3;
        static constexpr int LAYERS = TILES * 2; // the offsets, then the slopes
        static constexpr float PERIOD = 4096.0f; // seconds

        struct Settings {
            unsigned int resolution = 128;
            float length = 6.0f;
            float maxLength = 0.0f; // the tiles fit it, so they stay while the length changes
            float height = 0.2f;
            float direction = 0.0f; // radians
            float spread = 0.5f;
            float steepness = 0.6f;
            float foam = 0.0f;

            bool operator==(const Settings& other) const;
        };

        struct Tile {
            float size = 0.0f;
            Vector2 axis; // of its columns
        };

    private:
        enum Field { MOVE_X, MOVE_Z, HEIGHT, STRETCH_XZ, SLOPE_X, SLOPE_Z, STRETCH_X, STRETCH_Z, FIELDS };

        struct Waves {
            std::vector<float> turns; // in a period
            std::vector<float> realCos, realSin, imagCos, imagSin;
            std::array<std::vector<float>, FIELDS> factors; // of a pair, real and imaginary
            std::array<std::vector<float>, FIELDS> fields;
            std::vector<float> scratch;
            std::vector<float> foam;
            std::vector<float> offsets, slopes; // four channels, with mipmaps
            float variance = 0.0f;
            float slopeVariance = 0.0f;
        };

        Settings settings;
        std::array<Tile, TILES> tiles;
        std::array<Waves, TILES> waves;
        std::vector<uint16_t> texels;
        float time = 0.0f;
        bool pendingUpload = false;
        ParallelLoop loop; // the last, it writes on the others

        size_t getLevelStart(int level) const;
        float getScale() const;
        float getSteepness() const;
        void prepareTile(int tile);
        void transformTile(int tile, float seconds);
        void breakWaves(int tile, float step);
        void packTile(int tile);

    public:
        void start(const Settings& settings, float time, float step);
        void finish();

        const Settings& getSettings() const { return settings; }
        const Tile& getTile(int index) const { return tiles[index]; }
        float getSlope() const;
        float getFoamLimit() const;
        int getMipmaps() const;

        // how a grid of this cell size moves the point p
        Vector3 getOffset(const Vector2& p, float cellSize, Vector2* slope = nullptr) const;

        const std::vector<uint16_t>& getTexels() const { return texels; }
        bool takeUpload();
    };

}

#endif //WATERSPECTRUM_H

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "WaterSpectrum.h"

#include "math/FloatPacking.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace doriax;

namespace {
    constexpr float PI = 3.14159265f;
    constexpr float TWO_PI = 6.28318531f;
    constexpr float GRAVITY = 9.81f;

    constexpr float CREST_DEVIATIONS = 3.0f; // height of the highest crests
    constexpr float WAVE_TEXELS = 8.0f; // of the main waves in the first tile
    constexpr float FIRST_WAVE = 8.0f; // longest ones across the other tiles
    constexpr float BAND = 0.7f; // share of the shortest wave a tile can hold
    constexpr float TILE_ANGLES[WaterSpectrum::TILES] = {0.0f, 0.62f, 1.21f};

    uint32_t scramble(uint32_t v) {
        v = v * 747796405u + 2891336453u;
        v = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u;
        return (v >> 22u) ^ v;
    }

    float toUnit(uint32_t v) {
        return ((float)(v >> 8) + 0.5f) / 16777216.0f;
    }

    // JONSWAP over the wave number, 1 = the main waves
    float getEnergy(float k) {
        const float w = std::sqrt(k);
        const float width = w <= 1.0f ? 0.07f : 0.09f;
        const float peak = std::pow(3.3f, std::exp(-(w - 1.0f) * (w - 1.0f) / (2.0f * width * width)));
        return peak * std::exp(-1.25f / (k * k)) / (k * k * k * k);
    }

    // share of the waves at this angle to the wind
    float getSpreading(float cosine, float k, float spread) {
        const float focus = 64.0f * (1.0f - spread) * (1.0f - spread);
        const float power = focus * std::pow(k, k <= 1.0f ? 2.5f : -1.25f * std::min(1.0f, spread * 2.0f));
        const float scale = std::sqrt(power + 0.25f + 0.0683f / (1.0f + 4.0f * power));
        return scale * std::pow(std::max(0.5f + 0.5f * cosine, 1.0e-12f), power);
    }

    // std::sin and std::cos would keep the loop from being vectorized
    inline void getSineCosine(float turns, float& sine, float& cosine) {
        const float x = (turns - (float)(int)(turns + 0.5f)) * PI;
        const float x2 = x * x;
        const float s = x * (1.0f + x2 * (-1.6666667e-1f + x2 * (8.3333310e-3f + x2 * (-1.9840874e-4f + x2 * 2.7525562e-6f))));
        const float c = 1.0f + x2 * (-0.5f + x2 * (4.1666642e-2f + x2 * (-1.3888397e-3f + x2 * (2.4760495e-5f - x2 * 2.6051615e-7f))));
        sine = 2.0f * s * c;
        cosine = 1.0f - 2.0f * s * s;
    }

    struct Planes {
        float* real;
        float* imag;

        Planes at(size_t index) const { return {real + index, imag + index}; }
    };

    // inverse Fourier transform of every column, the result is in from
    void transformColumns(int size, Planes& from, Planes& to) {
        for (int length = size, stride = 1; length > 1; length /= 2, stride *= 2) {
            const int half = length / 2;
            const size_t count = (size_t)stride * size;
            for (int p = 0; p < half; p++) {
                const float c = std::cos(TWO_PI * (float)p / (float)length);
                const float s = std::sin(TWO_PI * (float)p / (float)length);
                const Planes a = from.at(p * count);
                const Planes b = from.at((p + half) * count);
                const Planes sum = to.at(2 * p * count);
                const Planes difference = to.at((2 * p + 1) * count);
                for (size_t i = 0; i < count; i++) {
                    sum.real[i] = a.real[i] + b.real[i];
                    sum.imag[i] = a.imag[i] + b.imag[i];
                }
                for (size_t i = 0; i < count; i++) {
                    const float real = a.real[i] - b.real[i];
                    const float imag = a.imag[i] - b.imag[i];
                    difference.real[i] = real * c - imag * s;
                    difference.imag[i] = real * s + imag * c;
                }
            }
            std::swap(from, to);
        }
    }

    // the mean of each four texels
    void halve(const float* from, float* to, size_t width) {
        for (size_t z = 0; z < width; z++) {
            const float* top = from + z * width * 16;
            const float* bottom = top + width * 8;
            for (size_t i = 0; i < width * 4; i++) {
                const size_t x = i + i / 4 * 4;
                to[z * width * 4 + i] = 0.25f * (top[x] + top[x + 4] + bottom[x] + bottom[x + 4]);
            }
        }
    }

    // in blocks, large steps would miss the cache
    void transpose(int size, const float* from, float* to) {
        constexpr int BLOCK = 8;
        for (int z = 0; z < size; z += BLOCK) {
            for (int x = 0; x < size; x += BLOCK) {
                for (int i = 0; i < BLOCK * BLOCK; i++) {
                    to[(size_t)(x + i % BLOCK) * size + z + i / BLOCK] = from[(size_t)(z + i / BLOCK) * size + x + i % BLOCK];
                }
            }
        }
    }
}

bool WaterSpectrum::Settings::operator==(const Settings& other) const {
    return resolution == other.resolution && length == other.length && maxLength == other.maxLength && height == other.height && direction == other.direction &&
           spread == other.spread && steepness == other.steepness && foam == other.foam;
}

int WaterSpectrum::getMipmaps() const {
    return (int)std::log2((float)settings.resolution) + 1;
}

size_t WaterSpectrum::getLevelStart(int level) const {
    size_t start = 0;
    for (int l = 0; l < level; l++) {
        const size_t size = settings.resolution >> l;
        start += size * size;
    }
    return start;
}

float WaterSpectrum::getScale() const {
    float variance = 0.0f;
    for (const Waves& w : waves) {
        variance += w.variance;
    }
    // flat when the tiles hold no wave this short
    return variance > 0.0f ? settings.height / (CREST_DEVIATIONS * std::sqrt(variance)) : 0.0f;
}

float WaterSpectrum::getSlope() const {
    float variance = 0.0f;
    for (const Waves& w : waves) {
        variance += w.slopeVariance;
    }
    return std::sqrt(variance) * getScale();
}

// steep waves would fold over
float WaterSpectrum::getSteepness() const {
    return std::min(settings.steepness, 0.32f / std::max(getSlope(), 1.0e-6f));
}

float WaterSpectrum::getFoamLimit() const {
    return 2.7f - 1.35f * std::sqrt(settings.foam);
}

void WaterSpectrum::prepareTile(int tile) {
    Waves& w = waves[tile];
    const int size = (int)settings.resolution;
    const size_t count = (size_t)size * size;
    const float peak = TWO_PI / settings.length;
    const float unit = TWO_PI / tiles[tile].size;
    const float first = tile == 0 ? 1.0f : FIRST_WAVE;
    const float last = BAND * (float)size * 0.5f;
    const Vector2 axis = tiles[tile].axis;
    const Vector2 wind(std::cos(settings.direction), -std::sin(settings.direction));

    std::vector<float> real(count, 0.0f);
    std::vector<float> imag(count, 0.0f);
    w.turns.assign(count, 0.0f);
    for (auto& factors : w.factors) {
        factors.assign(count, 0.0f);
    }
    for (auto plane : {&w.realCos, &w.realSin, &w.imagCos, &w.imagSin}) {
        plane->resize(count);
    }

    w.variance = 0.0f;
    w.slopeVariance = 0.0f;
    for (int row = 0; row < size; row++) {
        for (int column = 0; column < size; column++) {
            const int i = row < size / 2 ? row : row - size;
            const int j = column < size / 2 ? column : column - size;
            const float index = std::sqrt((float)(i * i + j * j));
            if (index < first || index >= last)
                continue;

            // the transform swaps rows and columns
            const float x = (axis.x * i - axis.y * j) / index;
            const float z = (axis.y * i + axis.x * j) / index;
            const float k = index * unit;
            const float energy = getEnergy(k / peak) * getSpreading(x * wind.x + z * wind.y, k / peak, settings.spread);

            // from the signed indices, so every resolution has the same waves
            const uint32_t random = scramble((uint32_t)i * 73856093u ^ scramble((uint32_t)j * 19349663u ^ (uint32_t)(tile + 1) * 83492791u));
            const float amplitude = unit / peak * std::sqrt(energy * -2.0f * std::log(toUnit(random)));
            const float angle = TWO_PI * toUnit(scramble(random));

            const size_t wave = (size_t)row * size + column;
            real[wave] = amplitude * std::cos(angle);
            imag[wave] = amplitude * std::sin(angle);
            w.variance += 2.0f * amplitude * amplitude;
            w.slopeVariance += 2.0f * amplitude * amplitude * k * k;
            w.turns[wave] = std::round(std::sqrt(GRAVITY * k) * PERIOD / TWO_PI);

            const float factors[FIELDS] = {-z, x, 1.0f, -x * z * k, -z * k, x * k, -x * x * k, -z * z * k};
            for (int f = 0; f < FIELDS; f++) {
                w.factors[f][wave] = factors[f];
            }
        }
    }

    // with the opposite wave the surface is real
    for (int row = 0; row < size; row++) {
        for (int column = 0; column < size; column++) {
            const size_t wave = (size_t)row * size + column;
            const size_t opposite = (size_t)((size - row) % size) * size + (size - column) % size;
            w.realCos[wave] = real[wave] + real[opposite];
            w.realSin[wave] = imag[wave] + imag[opposite];
            w.imagCos[wave] = imag[wave] - imag[opposite];
            w.imagSin[wave] = real[opposite] - real[wave];
        }
    }
}

void WaterSpectrum::transformTile(int tile, float seconds) {
    Waves& w = waves[tile];
    const int size = (int)settings.resolution;
    const size_t count = (size_t)size * size;
    const float scale = getScale();
    const float now = seconds / PERIOD;

    w.scratch.resize(count * 6);
    const Planes heights = {&w.scratch[0], &w.scratch[count]};
    Planes from = {&w.scratch[count * 2], &w.scratch[count * 3]};
    Planes to = {&w.scratch[count * 4], &w.scratch[count * 5]};

    for (size_t i = 0; i < count; i++) {
        float s, c;
        getSineCosine(w.turns[i] * now, s, c);
        heights.real[i] = scale * (w.realCos[i] * c + w.realSin[i] * s);
        heights.imag[i] = scale * (w.imagCos[i] * c + w.imagSin[i] * s);
    }

    // two fields at once, the second as the imaginary part
    for (int field = 0; field < FIELDS; field += 2) {
        const std::vector<float>& real = w.factors[field];
        const std::vector<float>& imag = w.factors[field + 1];
        for (size_t i = 0; i < count; i++) {
            from.real[i] = real[i] * heights.real[i] - imag[i] * heights.imag[i];
            from.imag[i] = real[i] * heights.imag[i] + imag[i] * heights.real[i];
        }

        transformColumns(size, from, to);
        transpose(size, from.real, to.real);
        transpose(size, from.imag, to.imag);
        transformColumns(size, to, from);
        w.fields[field].assign(to.real, to.real + count);
        w.fields[field + 1].assign(to.imag, to.imag + count);
    }
}

// foam where the waves squeeze the surface, which stays as it fades
void WaterSpectrum::breakWaves(int tile, float step) {
    constexpr float WEIGHTS[TILES] = {1.0f, 0.7f, 0.4f};
    Waves& w = waves[tile];
    const float scale = WEIGHTS[tile] / std::max(getSlope(), 1.0e-6f);
    const float length = tile == 0 ? settings.length : tiles[tile].size / FIRST_WAVE;
    const float kept = std::exp(-step / (1.2f * std::sqrt(TWO_PI * length / GRAVITY)));

    for (size_t i = 0; i < w.foam.size(); i++) {
        w.foam[i] = std::max(w.foam[i] * kept, -(w.fields[STRETCH_X][i] + w.fields[STRETCH_Z][i]) * scale);
    }
}

void WaterSpectrum::packTile(int tile) {
    Waves& w = waves[tile];
    const size_t count = w.foam.size();
    const float steepness = getSteepness();
    const int mipmaps = getMipmaps();
    w.offsets.resize(getLevelStart(mipmaps) * 4);
    w.slopes.resize(w.offsets.size());

    for (size_t i = 0; i < count; i++) {
        float* offset = &w.offsets[i * 4];
        offset[0] = steepness * w.fields[MOVE_X][i];
        offset[1] = w.fields[HEIGHT][i];
        offset[2] = steepness * w.fields[MOVE_Z][i];

        // over the squeezed ground
        const float x = 1.0f + steepness * w.fields[STRETCH_X][i];
        const float z = 1.0f + steepness * w.fields[STRETCH_Z][i];
        const float xz = steepness * w.fields[STRETCH_XZ][i];
        const float area = std::max(x * z - xz * xz, 0.25f);
        float* slope = &w.slopes[i * 4];
        slope[0] = (z * w.fields[SLOPE_X][i] - xz * w.fields[SLOPE_Z][i]) / area;
        slope[1] = (x * w.fields[SLOPE_Z][i] - xz * w.fields[SLOPE_X][i]) / area;
        slope[2] = slope[0] * slope[0] + slope[1] * slope[1];
        slope[3] = w.foam[i];
    }

    for (int level = 0; level < mipmaps; level++) {
        const size_t width = settings.resolution >> level;
        const size_t length = width * width * 4;
        const size_t start = getLevelStart(level) * 4;
        for (std::vector<float>* values : {&w.offsets, &w.slopes}) {
            float* to = values->data() + start;
            if (level > 0) {
                halve(to - length * 4, to, width);
            }

            const int layer = values == &w.offsets ? tile : tile + TILES;
            uint16_t* texel = &texels[start * LAYERS + layer * length];
            for (size_t i = 0; i < length; i++) {
                texel[i] = toHalfFloat(to[i]);
            }
        }
    }
}

void WaterSpectrum::start(const Settings& settings, float time, float step) {
    Settings next = settings;
    next.resolution = 32;
    while (next.resolution < settings.resolution && next.resolution < 512) {
        next.resolution *= 2;
    }
    next.length = std::max(settings.length, 0.01f);
    next.maxLength = std::max(settings.maxLength, next.length);
    next.height = std::max(settings.height, 0.0f);
    next.spread = std::clamp(settings.spread, 0.0f, 1.0f);
    next.steepness = std::clamp(settings.steepness, 0.0f, 1.0f);
    next.foam = std::clamp(settings.foam, 0.0f, 1.0f);
    if (!texels.empty() && next == this->settings && time == this->time)
        return;
    finish();

    const bool resized = texels.empty() || next.resolution != this->settings.resolution;
    const bool changed = resized || next.length != this->settings.length || next.maxLength != this->settings.maxLength || next.direction != this->settings.direction ||
        next.spread != this->settings.spread;
    // with no time to fade, the foam of other waves would stay
    const bool restarted = resized || (changed && step == 0.0f);
    this->settings = next;
    this->time = time;
    pendingUpload = true;

    if (restarted) {
        texels.assign(getLevelStart(getMipmaps()) * LAYERS * 4, 0);
        for (Waves& w : waves) {
            w.foam.assign((size_t)next.resolution * next.resolution, 0.0f);
        }
    }
    if (changed) {
        float size = next.maxLength * (float)next.resolution / WAVE_TEXELS;
        for (int tile = 0; tile < TILES; tile++) {
            tiles[tile].size = size;
            tiles[tile].axis = Vector2(std::cos(TILE_ANGLES[tile]), std::sin(TILE_ANGLES[tile]));
            // the shortest waves of a tile are the longest of the next
            size *= FIRST_WAVE / (BAND * (float)next.resolution * 0.5f);
        }
        ParallelLoop::run(TILES, [this](size_t tile) { prepareTile((int)tile); });
    }

    loop.start(TILES, [this, restarted, step](size_t tile) {
        // foam of the waves before the first ones
        const float past = 0.15f * std::sqrt(TWO_PI * this->settings.length / GRAVITY);
        for (int i = restarted ? 16 : 0; i > 0; i--) {
            transformTile((int)tile, this->time + PERIOD - (float)i * past);
            breakWaves((int)tile, past);
        }
        transformTile((int)tile, this->time);
        breakWaves((int)tile, step);
        packTile((int)tile);
    });
}

void WaterSpectrum::finish() {
    loop.finish();
}

bool WaterSpectrum::takeUpload() {
    const bool pending = pendingUpload;
    pendingUpload = false;
    return pending;
}

Vector3 WaterSpectrum::getOffset(const Vector2& p, float cellSize, Vector2* slope) const {
    float offset[3] = {0.0f, 0.0f, 0.0f};
    float tilt[3] = {0.0f, 0.0f, 0.0f};
    for (int tile = 0; tile < TILES; tile++) {
        const Waves& w = waves[tile];
        const Vector2 axis = tiles[tile].axis / tiles[tile].size;
        const float half = 0.5f / (float)settings.resolution;
        const float u = p.x * axis.x + p.y * axis.y + half;
        const float v = p.y * axis.x - p.x * axis.y + half;

        // the mipmaps water.vert reads
        const float texel = tiles[tile].size / (float)settings.resolution;
        const float level = std::clamp(std::log2(std::max(cellSize, 1.0e-6f) / texel), 0.0f, (float)getMipmaps() - 1.0f);
        for (int l = (int)level; (float)l < level + 1.0f; l++) {
            const int width = (int)settings.resolution >> l;
            const float x = u * (float)width - 0.5f;
            const float z = v * (float)width - 0.5f;
            const float share = 1.0f - std::abs(level - (float)l);
            for (int i = 0; i < 4; i++) {
                const int sx = (int)std::floor(x) + i % 2;
                const int sz = (int)std::floor(z) + i / 2;
                const float weight = share * (1.0f - std::abs(x - (float)sx)) * (1.0f - std::abs(z - (float)sz));
                const size_t t = getLevelStart(l) + (size_t)(sz & (width - 1)) * width + (sx & (width - 1));
                for (int c = 0; c < 3; c++) {
                    offset[c] += weight * w.offsets[t * 4 + c];
                    tilt[c] += weight * w.slopes[t * 4 + c];
                }
            }
        }
    }

    if (slope)
        *slope = Vector2(tilt[0], tilt[1]);
    return Vector3(offset[0], offset[1], offset[2]);
}

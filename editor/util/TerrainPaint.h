// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cmath>

namespace doriax::editor::TerrainPaint{

// A weight texel belongs to the tile containing its centre, so tile ranges never overlap.
inline int tileAt(int pixel, int pixels, int tiles){
    return (2 * pixel + 1) * tiles / (2 * pixels);
}

inline int tileStart(int tile, int pixels, int tiles){
    return (2 * tile * pixels + tiles - 1) / (2 * tiles);
}

// Never evict a slot that weights a texel this stamp can't paint.
template<class CanPaint>
int chooseSlot(const unsigned char* ids, unsigned char id, const float* weights, int width,
               int x0, int y0, int x1, int y1, CanPaint canPaint){
    for (int c = 0; c < 3; c++){
        if (ids[c] == id) return c;
    }
    float total[3] = {};
    bool locked[3] = {};
    for (int y = y0; y < y1; y++){
        for (int x = x0; x < x1; x++){
            const float* w = weights + (y * width + x) * 4;
            if (w[0] + w[1] + w[2] == 0.0f) continue;
            const bool protectedPixel = !canPaint(x, y);
            for (int c = 0; c < 3; c++){
                total[c] += w[c];
                if (protectedPixel && w[c] > 0.0f) locked[c] = true;
            }
            if (locked[0] && locked[1] && locked[2]) return -1;
        }
    }
    int slot = -1;
    for (int c = 0; c < 3; c++){
        if (!locked[c] && (slot < 0 || total[c] < total[slot])) slot = c;
    }
    return slot;
}

// The base owns the remainder. Cumulative rounding keeps the channels summing to the coverage.
inline void paint(float* weights, int slot, float strength, unsigned char* out){
    const float total = weights[0] + weights[1] + weights[2];
    const float keep = (1.0f - strength) / std::max(total, 1.0f);
    float coverage = 0.0f;
    int previous = 0;
    for (int c = 0; c < 3; c++){
        weights[c] = weights[c] * keep + (slot == c ? strength : 0.0f);
        coverage += weights[c];
        const int quantized = std::min(255, static_cast<int>(std::lround(coverage * 255.0f)));
        out[c] = static_cast<unsigned char>(quantized - previous);
        previous = quantized;
    }
}

}

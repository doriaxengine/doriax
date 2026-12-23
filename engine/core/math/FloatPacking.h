// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef FLOATPACKING_H
#define FLOATPACKING_H

#include <cstdint>
#include <cstring>

namespace doriax {

    // 16-bit float, zero below its range and the largest above
    inline uint16_t toHalfFloat(float value) {
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        const uint32_t sign = (bits >> 16) & 0x8000u;
        const uint32_t size = bits & 0x7fffffffu;
        const uint32_t half = (size - (112u << 23) + 0x1000u) >> 13;
        const uint32_t kept = size < (113u << 23) ? 0u : half;
        return (uint16_t)(sign | (size >= (143u << 23) ? 0x7bffu : kept));
    }

}

#endif //FLOATPACKING_H

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef DORIAX_ARRAY_H
#define DORIAX_ARRAY_H

#include <cstddef>

#ifdef DORIAX_EDITOR
#include <vector>
#else
#include <type_traits>
#include <utility>
#endif

namespace doriax {

template <typename T, std::size_t Size>
struct HybridArray {
#ifdef DORIAX_EDITOR
    std::vector<T> values = std::vector<T>(Size);

    std::size_t size() const {
        return values.size();
    }

    T* data() {
        return values.data();
    }

    const T* data() const {
        return values.data();
    }

    static bool validIndex(int index) {
        return index >= 0;
    }

    T& operator[](std::size_t index) {
        if (index >= values.size()) {
            values.resize(index + 1);
        }
        return values[index];
    }

    const T& operator[](std::size_t index) const {
        return values[index];
    }

#else
    T values[Size]{};
    // slots from here on are default: moves and copies stop at it
    // set by operator[] and data(), not by a pointer walked past a slot
    std::size_t reached = 0;

    HybridArray() = default;

    // braced values, as when this was an aggregate
    template<std::size_t N>
    HybridArray(const T (&list)[N]): reached(N) {
        static_assert(N <= Size, "too many values for this HybridArray");
        for (std::size_t i = 0; i < N; i++) {
            values[i] = list[i];
        }
    }

    HybridArray(const HybridArray& other): reached(other.reached) {
        for (std::size_t i = 0; i < reached; i++) {
            values[i] = other.values[i];
        }
    }

    HybridArray(HybridArray&& other) noexcept(std::is_nothrow_move_assignable<T>::value): reached(other.reached) {
        for (std::size_t i = 0; i < reached; i++) {
            values[i] = std::move(other.values[i]);
        }
    }

    // also resets the slots only this one had reached
    HybridArray& operator=(const HybridArray& other) {
        if (this != &other) {
            std::size_t end = (reached > other.reached) ? reached : other.reached;
            for (std::size_t i = 0; i < end; i++) {
                values[i] = other.values[i];
            }
            reached = other.reached;
        }
        return *this;
    }

    HybridArray& operator=(HybridArray&& other) noexcept(std::is_nothrow_move_assignable<T>::value) {
        if (this != &other) {
            std::size_t end = (reached > other.reached) ? reached : other.reached;
            for (std::size_t i = 0; i < end; i++) {
                values[i] = std::move(other.values[i]);
            }
            reached = other.reached;
        }
        return *this;
    }

    std::size_t size() const {
        return Size;
    }

    // marks every slot, read through the const one
    T* data() {
        reached = Size;
        return values;
    }

    const T* data() const {
        return values;
    }

    static bool validIndex(int index) {
        return index >= 0 && static_cast<std::size_t>(index) < Size;
    }

    T& operator[](std::size_t index) {
        if (index >= reached) {
            reached = index + 1;
        }
        return values[index];
    }

    const T& operator[](std::size_t index) const {
        return values[index];
    }
#endif
};

}

#endif

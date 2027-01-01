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
private:
    std::vector<T> values = std::vector<T>(Size);

public:
    // {{}}, as when this was an aggregate
    struct NoValues {};

    HybridArray() = default;
    HybridArray(NoValues) {}

    // braced values, as in exports
    template<std::size_t N>
    HybridArray(const T (&list)[N]) {
        static_assert(N <= Size, "too many values for this HybridArray");
        for (std::size_t i = 0; i < N; i++) {
            values[i] = list[i];
        }
    }

    std::size_t size() const {
        return values.size();
    }

    T* data() {
        return values.data();
    }

    const T* data() const {
        return values.data();
    }

    T* begin() {
        return values.data();
    }

    T* end() {
        return values.data() + values.size();
    }

    const T* begin() const {
        return values.data();
    }

    const T* end() const {
        return values.data() + values.size();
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

    // a slot not reached yet reads as an empty one
    const T& operator[](std::size_t index) const {
        static const T empty{};
        if (index < values.size()) {
            return values[index];
        }
        return empty;
    }

#else
private:
    T values[Size]{};
    // slots from here on were never written: copies and moves skip
    // them, so slots are written through operator[], data() or
    // begin(), not a pointer walked from one element
    std::size_t reached = 0;

public:
    // {{}}, as when this was an aggregate
    struct NoValues {};

    HybridArray() = default;
    HybridArray(NoValues) {}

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

    // each slot moved in: one built empty first could throw
    HybridArray(HybridArray&& other) = default;

    // reached never goes down: a pointer or reference to a slot
    // past the other's values can still write there
    HybridArray& operator=(const HybridArray& other) {
        if (this != &other) {
            std::size_t end = (reached > other.reached) ? reached : other.reached;
            for (std::size_t i = 0; i < end; i++) {
                values[i] = other.values[i];
            }
            reached = end;
        }
        return *this;
    }

    HybridArray& operator=(HybridArray&& other) noexcept(std::is_nothrow_move_assignable<T>::value) {
        if (this != &other) {
            std::size_t end = (reached > other.reached) ? reached : other.reached;
            for (std::size_t i = 0; i < end; i++) {
                values[i] = std::move(other.values[i]);
            }
            reached = end;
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

    // as data(): a pointer can reach every slot
    T* begin() {
        reached = Size;
        return values;
    }

    T* end() {
        reached = Size;
        return values + Size;
    }

    const T* begin() const {
        return values;
    }

    const T* end() const {
        return values + Size;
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

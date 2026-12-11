// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef NOTHROW_MAP_H
#define NOTHROW_MAP_H

#include <map>
#include <utility>

namespace doriax {

    // std::map with noexcept moves, MSVC's allocates a node
    template<typename K, typename V, typename C = std::less<K>>
    struct NothrowMap: public std::map<K, V, C> {
        using std::map<K, V, C>::map;
        using std::map<K, V, C>::operator=;

        NothrowMap() = default;
        NothrowMap(const std::map<K, V, C>& other): std::map<K, V, C>(other) {}
        NothrowMap(std::map<K, V, C>&& other): std::map<K, V, C>(std::move(other)) {}

        NothrowMap(const NothrowMap&) = default;
        NothrowMap(NothrowMap&&) noexcept = default;
        NothrowMap& operator=(const NothrowMap&) = default;
        NothrowMap& operator=(NothrowMap&&) noexcept = default;
    };

}

#endif //NOTHROW_MAP_H

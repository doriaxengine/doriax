// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SPARSEARRAY_H
#define SPARSEARRAY_H

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>
#include "Entity.h"

namespace doriax {

    // Entity to dense index, in pages that are freed when empty
    class SparseArray {
    private:
        static constexpr size_t PAGE_BITS = 10;
        static constexpr size_t PAGE_SLOTS = size_t(1) << PAGE_BITS;
        // ids from 2^24 on are kept in a map, not in pages
        static constexpr size_t MAX_PAGES = size_t(1) << (24 - PAGE_BITS);
        static constexpr uint32_t EMPTY = std::numeric_limits<uint32_t>::max();

        struct Page {
            std::unique_ptr<uint32_t[]> slots;
            uint32_t count = 0;
        };

        std::vector<Page> pages;
        std::unordered_map<Entity, uint32_t> farIndices;

    public:
        static constexpr size_t NONE = std::numeric_limits<size_t>::max();

        // owns its pages, an exported class must not get a copy
        SparseArray() = default;
        SparseArray(const SparseArray&) = delete;
        SparseArray& operator=(const SparseArray&) = delete;
        SparseArray(SparseArray&&) = default;
        SparseArray& operator=(SparseArray&&) = default;

        size_t find(Entity entity) const {
            size_t page = entity >> PAGE_BITS;
            if (page < pages.size()){
                if (const uint32_t* slots = pages[page].slots.get()){
                    uint32_t index = slots[entity & (PAGE_SLOTS - 1)];
                    if (index != EMPTY){
                        return index;
                    }
                }
            }else if (page >= MAX_PAGES){
                auto it = farIndices.find(entity);
                if (it != farIndices.end()){
                    return it->second;
                }
            }

            return NONE;
        }

        bool contains(Entity entity) const {
            return find(entity) != NONE;
        }

        void set(Entity entity, size_t index) {
            assert(index < EMPTY);

            size_t page = entity >> PAGE_BITS;
            if (page >= MAX_PAGES){
                farIndices[entity] = (uint32_t)index;
                return;
            }
            if (page >= pages.size() || !pages[page].slots){
                // allocated before the vector grows, so a failure changes nothing
                std::unique_ptr<uint32_t[]> slots(new uint32_t[PAGE_SLOTS]);
                std::fill_n(slots.get(), PAGE_SLOTS, EMPTY);
                if (page >= pages.size()){
                    pages.resize(page + 1);
                }
                pages[page].slots = std::move(slots);
            }

            Page& current = pages[page];
            uint32_t& slot = current.slots[entity & (PAGE_SLOTS - 1)];
            if (slot == EMPTY){
                current.count++;
            }
            slot = (uint32_t)index;
        }

        void erase(Entity entity) {
            size_t page = entity >> PAGE_BITS;
            if (page >= MAX_PAGES){
                farIndices.erase(entity);
                return;
            }
            if (page >= pages.size() || !pages[page].slots){
                return;
            }

            Page& current = pages[page];
            uint32_t& slot = current.slots[entity & (PAGE_SLOTS - 1)];
            if (slot != EMPTY){
                slot = EMPTY;
                if (--current.count == 0){
                    current.slots.reset();
                    while (!pages.empty() && !pages.back().slots){
                        pages.pop_back();
                    }
                }
            }
        }
    };

}

#endif //SPARSEARRAY_H

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef COMPONENTARRAY_H
#define COMPONENTARRAY_H
    
#include <array>
#include <cassert>
#include <cstdint>
#include <deque>
#include <vector>
#include <algorithm>
#include <functional>
#include <stdexcept>
#include <numeric>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include "Entity.h"
#include "SparseArray.h"
#include "Log.h"

namespace doriax {

    class DORIAX_API ComponentArrayBase{
    public:
        virtual ~ComponentArrayBase() = default;
        // out of lookups now, its slot freed by compact(); what it
        // held waits in the returned holder until release()
        virtual void* entityDestroyed(Entity entity) = 0;
        virtual void release(void* holder) = 0;
        virtual void compact() = 0;
    };


    template<typename T>
    class ComponentArray : public ComponentArrayBase{
        friend class EntityRegistry;

        // erase and compaction only move-assign, a rotate also moves
        // into temporaries; copies keep the array if one throws, and
        // move-only types that can throw get no such guarantee
        static constexpr bool nothrowAssign = std::is_nothrow_move_assignable_v<T>;
        static constexpr bool nothrowMoves = nothrowAssign && std::is_nothrow_move_constructible_v<T>;
        static constexpr bool copyable = std::is_copy_constructible_v<T> && std::is_copy_assignable_v<T>;
        // a destroyed component waits in its slot until compaction;
        // one with a destructor first hands its data to a holder
        static constexpr bool waitsInSlot = nothrowAssign && std::is_trivially_destructible_v<T>;
        static constexpr bool usesHolder = nothrowMoves && !std::is_trivially_destructible_v<T>;

    private:
        std::vector<T> componentArray{};
        SparseArray entityToIndexMap{};
        std::vector<Entity> indexToEntityMap{};
        // slots of destroyed entities in order, until compact();
        // indices skip them
        std::deque<size_t> removedSlots{};
        // what a destroyed component held, out of the array, so
        // freeing it can destroy entities while the array is whole;
        // made from the first one it takes, no T is built empty
        struct Holder {
            std::optional<T> content;
            std::optional<T> empty;
        };
        std::vector<std::unique_ptr<Holder>> holders;
        std::vector<Holder*> freeHolders;
        // the last index looked up, so a loop over them steps on
        mutable size_t cursorIndex = SIZE_MAX;
        mutable size_t cursorSlot = 0;
        mutable size_t cursorRemoved = 0;

        // nullptr when none can be allocated
        Holder* takeHolder() noexcept {
            if (freeHolders.empty()) {
                try {
                    std::unique_ptr<Holder> holder = std::make_unique<Holder>();
                    holders.reserve(holders.size() + 1);
                    // so giving one back never allocates
                    freeHolders.reserve(holders.size() + 1);
                    holders.push_back(std::move(holder));
                } catch (...) {
                    return nullptr;
                }
                return holders.back().get();
            }
            Holder* holder = freeHolders.back();
            freeHolders.pop_back();
            return holder;
        }

        // takes the slot's data: no destructor runs, nothing is freed
        void fill(Holder* holder, size_t slot) noexcept {
            if (holder->content) {
                *holder->content = std::move(componentArray[slot]);
            } else {
                holder->content.emplace(std::move(componentArray[slot]));
                holder->empty.emplace(std::move(componentArray[slot]));
            }
        }

        // a destroy goes either way through a branch
        void addRemoved(size_t slot) {
            cursorIndex = SIZE_MAX;
            if (removedSlots.empty() || slot > removedSlots.back()) {
                removedSlots.push_back(slot);
            } else if (slot < removedSlots.front()) {
                removedSlots.push_front(slot);
            } else {
                removedSlots.insert(std::upper_bound(removedSlots.begin(), removedSlots.end(), slot), slot);
            }
        }

        size_t toIndex(size_t slot) const {
            if (removedSlots.empty() || slot < removedSlots.front()) {
                return slot;
            }
            return slot - (std::lower_bound(removedSlots.begin(), removedSlots.end(), slot) - removedSlots.begin());
        }

        DORIAX_FORCE_INLINE size_t toSlot(size_t index) const {
            return removedSlots.empty() ? index : skipRemoved(index);
        }

        // removed slot k has (slot - k) live slots before it
        size_t skipRemoved(size_t index) const {
            if (index < removedSlots.front()) {
                return index;
            }
            size_t slot;
            size_t before;
            if (cursorIndex != SIZE_MAX && index == cursorIndex + 1) {
                slot = cursorSlot + 1;
                before = cursorRemoved;
                while (before < removedSlots.size() && removedSlots[before] == slot) {
                    before++;
                    slot++;
                }
            } else {
                size_t low = 0;
                size_t high = removedSlots.size();
                while (low < high) {
                    size_t mid = (low + high) / 2;
                    if (removedSlots[mid] - mid <= index) {
                        low = mid + 1;
                    } else {
                        high = mid;
                    }
                }
                slot = index + low;
                before = low;
            }
            cursorIndex = index;
            cursorSlot = slot;
            cursorRemoved = before;
            return slot;
        }

        // position after the run of consecutive removed slots at k
        size_t removedRunEnd(size_t k) const {
            const size_t key = removedSlots[k] - k;
            // a destroy from the back makes one run to the end
            if (removedSlots.back() - (removedSlots.size() - 1) == key) {
                return removedSlots.size();
            }
            size_t low = k + 1;
            size_t high = removedSlots.size();
            while (low < high) {
                size_t mid = (low + high) / 2;
                if (removedSlots[mid] - mid == key) {
                    low = mid + 1;
                } else {
                    high = mid;
                }
            }
            return low;
        }

        [[noreturn]] static void failIndex(size_t index) {
            Log::error("Retrieving non-existent component: index %zu", index);
            throw std::out_of_range("Retrieving non-existent component");
        }

        template<typename... Args>
        void emplace(Entity entity, Args&&... args) {
            if (entityToIndexMap.contains(entity)) {
                Log::error("Component added to same entity more than once");
                return;
            }

            size_t newIndex = componentArray.size();
            componentArray.emplace_back(std::forward<Args>(args)...);
            try{
                indexToEntityMap.push_back(entity);
                entityToIndexMap.set(entity, newIndex);
            }catch (...){
                // a failed allocation leaves no half-added component
                indexToEntityMap.resize(newIndex);
                componentArray.pop_back();
                throw;
            }
        }

        void removeAt(size_t index) {
            Entity entity = indexToEntityMap[index];

            // Remove component
            if constexpr (nothrowAssign || !copyable) {
                componentArray.erase(componentArray.begin() + index);
            } else {
                // a throwing copy leaves the array as it was
                std::vector<T> rest;
                rest.reserve(componentArray.size() - 1);
                rest.insert(rest.end(), componentArray.begin(), componentArray.begin() + index);
                rest.insert(rest.end(), componentArray.begin() + index + 1, componentArray.end());
                componentArray.swap(rest);
            }
            size_t componentSize = componentArray.size();

            // Update maps
            for (size_t i = index; i < componentSize; i++){
                Entity temp = indexToEntityMap[i+1];
                entityToIndexMap.set(temp, i);
                indexToEntityMap[i] = temp;
            }

            entityToIndexMap.erase(entity);
            indexToEntityMap.pop_back();
        }

        void moveRange(size_t start, size_t length, size_t dst){
            size_t first, middle, last;
            if (start < dst){
                first  = start;
                middle = start + length;
                last   = dst + length;
            }else{
                first  = dst;
                middle = start;
                last   = start + length;
            }
            auto begin = componentArray.begin();
            if constexpr (nothrowMoves || !copyable) {
                std::rotate(begin + first, begin + middle, begin + last);
            } else {
                // a throwing copy leaves the array as it was
                std::vector<T> rotated;
                rotated.reserve(componentArray.size());
                rotated.insert(rotated.end(), begin, begin + first);
                rotated.insert(rotated.end(), begin + middle, begin + last);
                rotated.insert(rotated.end(), begin + first, begin + middle);
                rotated.insert(rotated.end(), begin + last, componentArray.end());
                componentArray.swap(rotated);
            }
        }

        // removed slots out, each component after them moved once
        void compactSlots() {
            if constexpr (nothrowAssign) {
                if (removedSlots.empty()) {
                    return;
                }
                size_t next = 0;
                size_t write = removedSlots.front();
                for (size_t read = write; read < componentArray.size(); read++) {
                    if (next < removedSlots.size() && removedSlots[next] == read) {
                        next++;
                        continue;
                    }
                    Entity entity = indexToEntityMap[read];
                    componentArray[write] = std::move(componentArray[read]);
                    indexToEntityMap[write] = entity;
                    entityToIndexMap.set(entity, write);
                    write++;
                }
                componentArray.erase(componentArray.begin() + write, componentArray.end());
                indexToEntityMap.resize(write);
                removedSlots.clear();
                cursorIndex = SIZE_MAX;
            }
        }

    public:
        void insert(Entity entity) {
            emplace(entity);
        }

        void insert(Entity entity, const T& component) {
            emplace(entity, component);
        }

        void insert(Entity entity, T&& component) {
            emplace(entity, std::move(component));
        }

        // what it held comes back, freed by release() once the
        // entity is updated: freeing it can destroy that entity
        void* remove(Entity entity) {
            compactSlots();
            size_t index = entityToIndexMap.find(entity);
            if (index == SparseArray::NONE){
                Log::error("Removing non-existent component");
                return nullptr;
            }
            Holder* holder = nullptr;
            if constexpr (usesHolder) {
                holder = takeHolder();
                if (holder) {
                    fill(holder, index);
                }
            }
            removeAt(index);
            return holder;
        }

        void moveEntityRangeToIndex(Entity start, Entity end, size_t newIndex){
            compactSlots();

            size_t startIndex = entityToIndexMap.find(start);
            size_t endIndex = entityToIndexMap.find(end);
            if (startIndex == SparseArray::NONE || endIndex == SparseArray::NONE || startIndex > endIndex){
                Log::error("Cannot move entity range without components");
                return;
            }
            size_t length = endIndex - startIndex + 1;
            size_t oldIndex = startIndex;

            if (newIndex > componentArray.size() || length > componentArray.size() - newIndex){
                Log::error("Cannot move entity range out of array");
                return;
            }

            std::vector<Entity> tmp(length);
            for (size_t i = 0; i < length; i++){
                tmp[i] = indexToEntityMap[oldIndex+i];
            }

            // data first: a throwing copy leaves the maps as they were
            moveRange(oldIndex, length, newIndex);

            if (oldIndex > newIndex){
                for (size_t i = oldIndex+length-1; i > newIndex+length-1; i--){
                    Entity moved = indexToEntityMap[i-length];
                    entityToIndexMap.set(moved, i);
                    indexToEntityMap[i] = moved;
                }
            }else{
                for (size_t i = oldIndex; i < newIndex; i++){
                    Entity moved = indexToEntityMap[i+length];
                    entityToIndexMap.set(moved, i);
                    indexToEntityMap[i] = moved;
                }
            }

            for (size_t i = 0; i < tmp.size(); i++){
                entityToIndexMap.set(tmp[i], newIndex+i);
                indexToEntityMap[newIndex+i] = tmp[i];
            }
        }

        void moveEntityToIndex(Entity entity, size_t newIndex){
            compactSlots();

            size_t oldIndex = entityToIndexMap.find(entity);
            if (oldIndex == SparseArray::NONE || newIndex >= componentArray.size()){
                Log::error("Cannot move entity to index");
                return;
            }

            // data first: a throwing copy leaves the maps as they were
            moveRange(oldIndex, 1, newIndex);

            if (oldIndex > newIndex){
                for (size_t i = oldIndex; i > newIndex; i--){
                    Entity moved = indexToEntityMap[i-1];
                    entityToIndexMap.set(moved, i);
                    indexToEntityMap[i] = moved;
                }
            }else{
                for (size_t i = oldIndex; i < newIndex; i++){
                    Entity moved = indexToEntityMap[i+1];
                    entityToIndexMap.set(moved, i);
                    indexToEntityMap[i] = moved;
                }
            }

            entityToIndexMap.set(entity, newIndex);
            indexToEntityMap[newIndex] = entity;
        }

        template<typename C>
        void sortByComponent(ComponentArray<C>* otherComponent) {
            compactSlots();

            // Each component goes by its place in otherComponent, NONE last
            std::vector<size_t> keys(componentArray.size());
            for (size_t i = 0; i < keys.size(); i++) {
                keys[i] = otherComponent->findIndex(indexToEntityMap[i]);
            }

            // Only the shortest span whose sorting sorts the whole array moves: a moved
            // branch takes its components and the ones it passes, not every component
            size_t first = 0;
            size_t last = 0;
            bool unsorted = false;
            size_t highest = 0;
            for (size_t i = 0; i < keys.size(); i++) {
                if (i > 0 && keys[i] < highest) {
                    last = i;
                    unsorted = true;
                }
                highest = std::max(highest, keys[i]);
            }
            if (!unsorted) {
                return;
            }
            size_t lowest = SparseArray::NONE;
            for (size_t i = keys.size(); i-- > 0;) {
                if (keys[i] > lowest) {
                    first = i;
                }
                lowest = std::min(lowest, keys[i]);
            }

            std::vector<size_t> indices(last - first + 1);
            std::iota(indices.begin(), indices.end(), first);
            std::stable_sort(indices.begin(), indices.end(), [&](size_t a, size_t b) {
                return keys[a] < keys[b];
            });

            std::vector<Entity> spanEntities(indices.size());
            for (size_t i = 0; i < indices.size(); i++) {
                spanEntities[i] = indexToEntityMap[indices[i]];
            }

            if constexpr (nothrowMoves || !copyable) {
                // The span in its new order, then back in place; with
                // no copy, a throwing move can leave only the span moved
                std::vector<T> span;
                span.reserve(indices.size());
                for (size_t i = 0; i < indices.size(); i++) {
                    span.push_back(std::move(componentArray[indices[i]]));
                }
                for (size_t i = 0; i < span.size(); i++) {
                    componentArray[first + i] = std::move(span[i]);
                }
            } else {
                // A new array, so a throwing copy changes nothing
                std::vector<T> newArray;
                newArray.reserve(componentArray.size());
                for (size_t i = 0; i < componentArray.size(); i++) {
                    size_t from = (i >= first && i <= last) ? indices[i - first] : i;
                    newArray.push_back(std::move_if_noexcept(componentArray[from]));
                }
                componentArray = std::move(newArray);
            }

            // Then the span's indices
            for (size_t i = 0; i < spanEntities.size(); i++) {
                indexToEntityMap[first + i] = spanEntities[i];
                entityToIndexMap.set(spanEntities[i], first + i);
            }
        }

        bool hasEntity(Entity entity) {
            return entityToIndexMap.contains(entity);
        }

        // NONE when the entity has no component
        size_t findIndex(Entity entity) const {
            size_t slot = entityToIndexMap.find(entity);
            return (slot == SparseArray::NONE) ? slot : toIndex(slot);
        }

        T* findComponent(Entity entity) {
            size_t index = entityToIndexMap.find(entity);

            if (index == SparseArray::NONE) {
                 return NULL;
            }

            return &componentArray[index];
        }

        T& getComponent(Entity entity) {
            size_t index = entityToIndexMap.find(entity);

            if (index == SparseArray::NONE) {
                Log::error("Retrieving non-existent component");
                throw std::out_of_range("Retrieving non-existent component");
            }

            return componentArray[index];
        }

        T* findComponentFromIndex(size_t index) {
            if (index >= size()){
                return NULL;
            }

            return &componentArray[toSlot(index)];
        }

        DORIAX_FORCE_INLINE T& getComponentFromIndex(size_t index) {
            if (index >= size()){
                failIndex(index);
            }

            return componentArray[toSlot(index)];
        }

        size_t getIndex(Entity entity){
            size_t slot = entityToIndexMap.find(entity);

            if (slot == SparseArray::NONE) {
                Log::error("Retrieving non-existent component");
                throw std::out_of_range("Retrieving non-existent component");
            }

            return toIndex(slot);
        }

        DORIAX_FORCE_INLINE Entity getEntity(size_t index){
            if (index >= size()){
                Log::error("Entity not found");
                return NULL_ENTITY;
            }

            return indexToEntityMap[toSlot(index)];
        }

        DORIAX_FORCE_INLINE size_t size(){
            return removedSlots.empty() ? componentArray.size() : componentArray.size() - removedSlots.size();
        }

        void* entityDestroyed(Entity entity) override {
            size_t slot = entityToIndexMap.find(entity);
            if (slot == SparseArray::NONE) {
                return nullptr;
            }
            if constexpr (waitsInSlot || usesHolder) {
                // nothing may fail now that its callbacks ran: without a
                // holder its data waits in the slot, and with no room to
                // wait it is erased at once
                Holder* holder = nullptr;
                if constexpr (usesHolder) {
                    holder = takeHolder();
                }
                try {
                    addRemoved(slot);
                } catch (...) {
                    if (holder) {
                        freeHolders.push_back(holder);
                    }
                    compactSlots();
                    removeAt(entityToIndexMap.find(entity));
                    return nullptr;
                }
                entityToIndexMap.erase(entity);
                if (holder) {
                    fill(holder, slot);
                }
                return holder;
            } else {
                removeAt(slot);
                return nullptr;
            }
        }

        void release(void* holder) override {
            Holder* owner = static_cast<Holder*>(holder);
            // can destroy entities, the arrays are whole by now
            *owner->content = std::move(*owner->empty);
            freeHolders.push_back(owner);
        }

        void compact() override {
            compactSlots();
        }

        void iterateAll(std::function<void(T component)> lambda){
              size_t next = 0;
              for(size_t i=0;i<componentArray.size();i++){
                if (next < removedSlots.size() && removedSlots[next] == i){
                    next++;
                    continue;
                }
                lambda(componentArray[i]);
              }
        }
    };

}

#endif //COMPONENTARRAY_H

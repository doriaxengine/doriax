// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef COMPONENTARRAY_H
#define COMPONENTARRAY_H
    
#include <array>
#include <cassert>
#include <vector>
#include <algorithm>
#include <functional>
#include <stdexcept>
#include <numeric>
#include <memory>
#include <type_traits>
#include <utility>
#include "Entity.h"
#include "SparseArray.h"
#include "Log.h"

namespace doriax {

    class DORIAX_API ComponentArrayBase{
    public:
        virtual ~ComponentArrayBase() = default;
        // gone from lookups, its slot freed by compact()
        virtual void entityDestroyed(Entity entity) = 0;
        virtual void compact() = 0;
    };


    template<typename T>
    class ComponentArray : public ComponentArrayBase{
        friend class EntityRegistry;

        // these move in place, the others are copied to new storage
        static constexpr bool nothrowMoves =
            std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T>;
        static_assert(nothrowMoves || (std::is_copy_constructible_v<T> && std::is_copy_assignable_v<T>),
            "a component must be copyable or move without throwing");

    private:
        std::vector<T> componentArray{};
        SparseArray entityToIndexMap{};
        std::vector<Entity> indexToEntityMap{};
        // slots of destroyed entities, NULL_ENTITY in indexToEntityMap
        // until compact(); indices skip them
        mutable std::vector<size_t> removedSlots{};
        mutable bool removedSorted = true;

        void sortRemoved() const {
            if (!removedSorted) {
                std::sort(removedSlots.begin(), removedSlots.end());
                removedSorted = true;
            }
        }

        size_t toIndex(size_t slot) const {
            if (removedSlots.empty()) {
                return slot;
            }
            sortRemoved();
            return slot - (std::lower_bound(removedSlots.begin(), removedSlots.end(), slot) - removedSlots.begin());
        }

        // removed slot k has (slot - k) live slots before it
        size_t toSlot(size_t index) const {
            if (removedSlots.empty()) {
                return index;
            }
            sortRemoved();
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
            return index + low;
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
            if constexpr (nothrowMoves) {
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
            if constexpr (nothrowMoves) {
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
            if constexpr (nothrowMoves) {
                if (removedSlots.empty()) {
                    return;
                }
                sortRemoved();
                size_t write = removedSlots.front();
                for (size_t read = write; read < componentArray.size(); read++) {
                    Entity entity = indexToEntityMap[read];
                    if (entity == NULL_ENTITY) {
                        continue;
                    }
                    componentArray[write] = std::move(componentArray[read]);
                    indexToEntityMap[write] = entity;
                    entityToIndexMap.set(entity, write);
                    write++;
                }
                componentArray.erase(componentArray.begin() + write, componentArray.end());
                indexToEntityMap.resize(write);
                removedSlots.clear();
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

        void remove(Entity entity) {
            compactSlots();
            size_t index = entityToIndexMap.find(entity);
            if (index != SparseArray::NONE){
                removeAt(index);
            } else {
                Log::error("Removing non-existent component");
            }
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

            if constexpr (std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T>) {
                // The span in its new order, then back in place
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

        T& getComponentFromIndex(size_t index) {
            if (index >= size()){
                Log::error("Retrieving non-existent component: index %zu", index);
                throw std::out_of_range("Retrieving non-existent component");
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

        Entity getEntity(size_t index){
            if (index >= size()){
                Log::error("Entity not found");
                return NULL_ENTITY;
            }

            return indexToEntityMap[toSlot(index)];
        }

        size_t size(){
            return componentArray.size() - removedSlots.size();
        }

        void entityDestroyed(Entity entity) override {
            size_t slot = entityToIndexMap.find(entity);
            if (slot == SparseArray::NONE) {
                return;
            }
            if constexpr (nothrowMoves) {
                // first, so a failed allocation removes nothing
                removedSlots.push_back(slot);
                if (removedSlots.size() > 1 && slot < removedSlots[removedSlots.size() - 2]) {
                    removedSorted = false;
                }
                entityToIndexMap.erase(entity);
                indexToEntityMap[slot] = NULL_ENTITY;
            } else {
                removeAt(slot);
            }
        }

        void compact() override {
            compactSlots();
        }

        void iterateAll(std::function<void(T component)> lambda){
              for(size_t i=0;i<componentArray.size();i++){
                if (indexToEntityMap[i] != NULL_ENTITY){
                    lambda(componentArray[i]);
                }
              }
        }
    };

}

#endif //COMPONENTARRAY_H

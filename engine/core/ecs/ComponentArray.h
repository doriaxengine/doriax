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
        virtual void entityDestroyed(Entity entity) = 0;
        virtual void entitiesDestroyed(const std::vector<Entity>& entities) = 0;
    };


    template<typename T>
    class ComponentArray : public ComponentArrayBase{
    private:
        std::vector<T> componentArray{};
        SparseArray entityToIndexMap{};
        std::vector<Entity> indexToEntityMap{};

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
            componentArray.erase(componentArray.begin() + index);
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
            typename std::vector<T>::iterator first, middle, last;
            if (start < dst){
                first  = componentArray.begin() + start;
                middle = first + length;
                last   = componentArray.begin() + dst + length;
            }else{
                first  = componentArray.begin() + dst;
                middle = componentArray.begin() + start;
                last   = middle + length;
            }
            std::rotate(first, middle, last);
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
            size_t index = entityToIndexMap.find(entity);
            if (index != SparseArray::NONE){
                removeAt(index);
            } else {
                Log::error("Removing non-existent component");
            }
        }

        void moveEntityRangeToIndex(Entity start, Entity end, size_t newIndex){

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

            moveRange(oldIndex, length, newIndex);
        }

        void moveEntityToIndex(Entity entity, size_t newIndex){

            size_t oldIndex = entityToIndexMap.find(entity);
            if (oldIndex == SparseArray::NONE || newIndex >= componentArray.size()){
                Log::error("Cannot move entity to index");
                return;
            }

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

            moveRange(oldIndex, 1, newIndex);
        }

        template<typename C>
        void sortByComponent(ComponentArray<C>* otherComponent) {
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
            return entityToIndexMap.find(entity);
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
            if (index >= componentArray.size()){
                return NULL;
            }

            return &componentArray[index];
        }

        T& getComponentFromIndex(size_t index) {
            try{

                return componentArray.at(index);

            }catch (const std::out_of_range& e){
                Log::error("Retrieving non-existent component: %s", e.what());
                throw;
            }
        }

        size_t getIndex(Entity entity){
            size_t index = entityToIndexMap.find(entity);

            if (index == SparseArray::NONE) {
                Log::error("Retrieving non-existent component");
                throw std::out_of_range("Retrieving non-existent component");
            }

            return index;
        }

        Entity getEntity(size_t index){
            if (index >= indexToEntityMap.size()){
                Log::error("Entity not found");
                return NULL_ENTITY;
            }

            return indexToEntityMap[index];
        }

        size_t size(){
            return componentArray.size();
        }

        void entityDestroyed(Entity entity) override {
            size_t index = entityToIndexMap.find(entity);
            if (index != SparseArray::NONE) {
                removeAt(index);
            }
        }

        // One pass for all of them: each component after the first removed moves once, where
        // removing them one by one shifts the rest of the array once per entity
        void entitiesDestroyed(const std::vector<Entity>& entities) override {
            std::vector<size_t> removed;
            for (Entity entity : entities) {
                size_t index = entityToIndexMap.find(entity);
                if (index != SparseArray::NONE) {
                    removed.push_back(index);
                }
            }
            if (removed.size() <= 1) {
                if (!removed.empty()) {
                    removeAt(removed[0]);
                }
                return;
            }
            std::sort(removed.begin(), removed.end());
            removed.erase(std::unique(removed.begin(), removed.end()), removed.end());

            size_t next = 0;
            size_t write = removed[0];
            for (size_t read = removed[0]; read < componentArray.size(); read++) {
                if (next < removed.size() && read == removed[next]) {
                    entityToIndexMap.erase(indexToEntityMap[read]);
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
        }

        void iterateAll(std::function<void(T component)> lambda){
              for(size_t i=0;i<componentArray.size();i++){
                lambda(componentArray[i]);
              }
        }
    };

}

#endif //COMPONENTARRAY_H

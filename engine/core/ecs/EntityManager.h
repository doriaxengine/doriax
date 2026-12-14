// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef ENTITYMANAGER_H
#define ENTITYMANAGER_H

#include <algorithm>
#include <cstdint>
#include <set>
#include <vector>
#include <string>
#include <limits>
#include "Entity.h"
#include "Signature.h"
#include "SparseArray.h"
#include "Log.h"

namespace doriax{

    class DORIAX_API EntityManager {
        friend class EntityRegistry;

    private:
        static constexpr Entity FIRST_SYSTEM_ENTITY = 1;
        static constexpr Entity LAST_SYSTEM_ENTITY  = 1000;
        static constexpr Entity FIRST_USER_ENTITY   = LAST_SYSTEM_ENTITY + 1;
        // more system entities, above every user id
        static constexpr Entity FIRST_TOP_SYSTEM_ENTITY = 0xFF000000;
        static constexpr Entity LAST_USER_ENTITY    = FIRST_TOP_SYSTEM_ENTITY - 1;

        Entity lastUserEntity = LAST_SYSTEM_ENTITY; // next user entity starts at 1001
        Entity lastTopSystemEntity = std::numeric_limits<Entity>::max();

        // one row per entity, signatures apart from the names
        SparseArray rows;
        std::vector<Entity> rowEntities;
        std::vector<Signature> signatures;
        std::vector<std::string> names;
        // when each row was created: a destroy batch skips what was
        // created after it started
        std::vector<uint64_t> creations;
        uint64_t creationCount = 0;
        std::set<Entity> entities; // the same ids in order, as getEntityList returns them

        // one list per open record, each gets what is created while it is open
        std::vector<std::vector<Entity>> records;

        size_t getRow(Entity entity){
            size_t row = rows.find(entity);
            if (row == SparseArray::NONE){
                row = rowEntities.size();
                size_t recordedIn = 0;
                try{
                    rowEntities.push_back(entity);
                    signatures.emplace_back();
                    names.emplace_back();
                    creations.push_back(creationCount + 1);
                    for (std::vector<Entity>& record : records){
                        record.push_back(entity);
                        recordedIn++;
                    }
                    entities.insert(entity);
                    // the id exists only once its row is complete
                    rows.set(entity, row);
                    creationCount++;
                }catch (...){
                    // a failed allocation creates nothing
                    entities.erase(entity);
                    for (size_t i = 0; i < recordedIn; i++){
                        records[i].pop_back();
                    }
                    rowEntities.resize(row);
                    signatures.resize(row);
                    names.resize(row);
                    creations.resize(row);
                    throw;
                }
            }
            return row;
        }

        size_t beginRecord(){
            records.emplace_back();
            return records.size();
        }

        // created while the record was open and still alive, in id order
        std::vector<Entity> endRecord(size_t record){
            std::vector<Entity> created;
            // its own list is taken, so closing never allocates
            if (record > 0 && record <= records.size()){
                created.swap(records[record - 1]);
                records.resize(record - 1);
            }

            size_t alive = 0;
            for (size_t i = 0; i < created.size(); i++){
                if (rows.contains(created[i])){
                    created[alive++] = created[i];
                }
            }
            created.resize(alive);
            std::sort(created.begin(), created.end());
            created.erase(std::unique(created.begin(), created.end()), created.end());
            return created;
        }

        bool hasName(Entity entity, const std::string& name) const{
            size_t row = rows.find(entity);
            return row != SparseArray::NONE && names[row] == name;
        }

        // lowest id with this name
        Entity findEntity(const std::string& name) const{
            Entity found = NULL_ENTITY;
            for (size_t row = 0; row < names.size(); row++){
                if (names[row] == name && (found == NULL_ENTITY || rowEntities[row] < found)){
                    found = rowEntities[row];
                }
            }
            return found;
        }

        uint64_t getCreationCount() const{
            return creationCount;
        }

        // created after getCreationCount() gave count
        bool createdAfter(Entity entity, uint64_t count) const{
            size_t row = rows.find(entity);
            return row != SparseArray::NONE && creations[row] > count;
        }

        void resetCounters(){
            lastUserEntity = LAST_SYSTEM_ENTITY;
            lastTopSystemEntity = std::numeric_limits<Entity>::max();
        }

    public:

        static constexpr Entity firstSystemEntity() { return FIRST_SYSTEM_ENTITY; }
        static constexpr Entity lastSystemEntity()  { return LAST_SYSTEM_ENTITY; } // end of the first range
        static constexpr Entity firstUserEntity()   { return FIRST_USER_ENTITY; }
        static constexpr bool isUserEntity(Entity entity) { return entity >= FIRST_USER_ENTITY && entity <= LAST_USER_ENTITY; }

        bool recreateEntity(Entity entity) { // for internal editor use only
            if (!isCreated(entity)){
                getRow(entity);
                return true;
            }
            return false;
        }

        void setLastUserEntity(Entity entity){
            if (entity < LAST_SYSTEM_ENTITY) {
                this->lastUserEntity = LAST_SYSTEM_ENTITY;
            } else if (entity <= LAST_USER_ENTITY) {
                this->lastUserEntity = entity;
            }
        }

        Entity getLastUserEntity() const{
            return this->lastUserEntity;
        }

        // First free slot in [1,1000], then from the top range
        Entity createSystemEntity() {
            for (Entity e = FIRST_SYSTEM_ENTITY; e <= LAST_SYSTEM_ENTITY; ++e){
                if (!rows.contains(e)){
                    getRow(e);
                    return e;
                }
            }

            Entity candidate = lastTopSystemEntity;
            do{
                candidate = (candidate == std::numeric_limits<Entity>::max()) ? FIRST_TOP_SYSTEM_ENTITY : candidate + 1;
                if (!rows.contains(candidate)){
                    getRow(candidate);
                    lastTopSystemEntity = candidate;
                    return candidate;
                }
            }while (candidate != lastTopSystemEntity);

            Log::error("No free system entity slot available");
            return NULL_ENTITY;
        }

        // User entity in range [1001..0xFEFFFFFF], monotonically increasing, skipping used ids
        Entity createUserEntity() {
            if (lastUserEntity < LAST_SYSTEM_ENTITY){
                lastUserEntity = LAST_SYSTEM_ENTITY;
            }

            Entity candidate = lastUserEntity;
            while (true){
                if (candidate >= LAST_USER_ENTITY){
                    Log::error("User entity counter overflow");
                    return NULL_ENTITY;
                }
                candidate++;

                // Safety: if wrapped into system range by some means, jump to first user id
                if (candidate <= LAST_SYSTEM_ENTITY){
                    candidate = FIRST_USER_ENTITY;
                }

                if (!rows.contains(candidate)){
                    break;
                }
            }

            getRow(candidate);
            lastUserEntity = candidate;
            return candidate;
        }

        bool isCreated(Entity entity) const {
            return rows.contains(entity);
        }

        void destroy(Entity entity) {
            size_t row = rows.find(entity);
            if (row != SparseArray::NONE){
                // the last row fills the gap
                size_t last = rowEntities.size() - 1;
                if (row != last){
                    rowEntities[row] = rowEntities[last];
                    signatures[row] = signatures[last];
                    names[row] = std::move(names[last]);
                    creations[row] = creations[last];
                    rows.set(rowEntities[row], row);
                }
                rowEntities.pop_back();
                signatures.pop_back();
                names.pop_back();
                creations.pop_back();
                rows.erase(entity);
            }
            entities.erase(entity);
        }

        std::vector<Entity> getEntityList() const{
            return std::vector<Entity>(entities.begin(), entities.end());
        }

        void setSignature(Entity entity, Signature signature) {
            size_t row = rows.find(entity);
            if (row == SparseArray::NONE){
                Log::error("Entity does not exist to set signature");
                row = getRow(entity);
            }
            signatures[row] = signature;
        }

        Signature getSignature(Entity entity) const{
            size_t row = rows.find(entity);
            if (row == SparseArray::NONE){
                Log::error("Entity does not exist to get signature");
                return Signature();
            }
            return signatures[row];
        }

        void setName(Entity entity, const std::string& name) {
            size_t row = rows.find(entity);
            if (row == SparseArray::NONE){
                Log::error("Entity does not exist to set name");
                row = getRow(entity);
            }
            names[row] = name;
        }

        std::string getName(Entity entity) const{
            size_t row = rows.find(entity);
            if (row == SparseArray::NONE){
                Log::error("Entity does not exist to get name");
                return std::string();
            }
            return names[row];
        }
    };

}

#endif //ENTITYMANAGER_H
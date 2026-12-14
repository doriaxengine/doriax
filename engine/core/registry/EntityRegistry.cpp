// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "EntityRegistry.h"

#include <algorithm>
#include <exception>

using namespace doriax;

// the outermost destroy compacts the component arrays once
struct EntityRegistry::DestroyScope {
    EntityRegistry& registry;
    const uint32_t epoch;

    explicit DestroyScope(EntityRegistry& registry): registry(registry), epoch(registry.destroyEpoch) {
        registry.destroyDepth++;
    }

    ~DestroyScope() {
        if (epoch == registry.destroyEpoch && --registry.destroyDepth == 0) {
            registry.componentManager.compact();
        }
    }
};

struct EntityRegistry::BatchScope {
    EntityRegistry& registry;
    const uint32_t epoch;

    explicit BatchScope(EntityRegistry& registry): registry(registry), epoch(registry.destroyEpoch) {
        registry.batchDepth++;
    }

    ~BatchScope() {
        if (epoch != registry.destroyEpoch || --registry.batchDepth > 0) {
            return;
        }
        // a big batch's buckets would slow every later clear
        if (registry.destroyedAt.bucket_count() > 64) {
            std::unordered_map<Entity, uint64_t>().swap(registry.destroyedAt);
        } else {
            registry.destroyedAt.clear();
        }
    }
};

void EntityRegistry::releaseFrom(size_t mark) {
    // a release can destroy more entities, which release their own
    while (releasing.size() > mark) {
        std::pair<ComponentArrayBase*, void*> job = releasing.back();
        releasing.pop_back();
        job.first->release(job.second);
    }
}

void EntityRegistry::resetDestroyState() {
    destroyEpoch++;
    releaseFrom(0);
    destroying.clear();
    destroyDepth = 0;
    batchDepth = 0;
    std::unordered_map<Entity, uint64_t>().swap(destroyedAt);
    componentManager.compact();
}

// ComponentArray reorders, grows and erases by moving only what cannot throw;
// the rest is copied, and a copy takes every buffer, texture and map
template<typename T>
static void registerMovable(EntityRegistry& registry){
    static_assert(std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T>,
        "engine components must move without throwing");
    registry.registerComponent<T>();
}

EntityRegistry::EntityRegistry() {
    registerMovable<MeshComponent>(*this);
    registerMovable<ModelComponent>(*this);
    registerMovable<BoneComponent>(*this);
    registerMovable<SkyComponent>(*this);
    registerMovable<FogComponent>(*this);
    registerMovable<MirrorComponent>(*this);
    registerMovable<UIContainerComponent>(*this);
    registerMovable<UILayoutComponent>(*this);
    registerMovable<SpriteComponent>(*this);
    registerMovable<SpriteAnimationComponent>(*this);
    registerMovable<Transform>(*this);
    registerMovable<CameraComponent>(*this);
    registerMovable<LightComponent>(*this);
    registerMovable<Light2DComponent>(*this);
    registerMovable<Occluder2DComponent>(*this);
    registerMovable<ActionComponent>(*this);
    registerMovable<TimedActionComponent>(*this);
    registerMovable<PositionActionComponent>(*this);
    registerMovable<RotationActionComponent>(*this);
    registerMovable<ScaleActionComponent>(*this);
    registerMovable<ColorActionComponent>(*this);
    registerMovable<AlphaActionComponent>(*this);
    registerMovable<ParticlesComponent>(*this);
    registerMovable<PointsComponent>(*this);
    registerMovable<LinesComponent>(*this);
    registerMovable<TextComponent>(*this);
    registerMovable<UIComponent>(*this);
    registerMovable<ImageComponent>(*this);
    registerMovable<ButtonComponent>(*this);
    registerMovable<PanelComponent>(*this);
    registerMovable<ScrollbarComponent>(*this);
    registerMovable<ProgressbarComponent>(*this);
    registerMovable<TextEditComponent>(*this);
    registerMovable<MeshPolygonComponent>(*this);
    registerMovable<PolygonComponent>(*this);
    registerMovable<AnimationComponent>(*this);
    registerMovable<KeyframeTracksComponent>(*this);
    registerMovable<MorphTracksComponent>(*this);
    registerMovable<RotateTracksComponent>(*this);
    registerMovable<TranslateTracksComponent>(*this);
    registerMovable<ScaleTracksComponent>(*this);
    registerMovable<ScriptComponent>(*this);
    registerMovable<TerrainComponent>(*this);
    registerMovable<SoundComponent>(*this);
    registerMovable<TilemapComponent>(*this);
    registerMovable<Bone2DComponent>(*this);
    registerMovable<IK2DComponent>(*this);
    registerMovable<IK3DComponent>(*this);
    registerMovable<Skin2DComponent>(*this);
#ifdef DORIAX_PHYSICS_2D
    registerMovable<Body2DComponent>(*this);
    registerMovable<Joint2DComponent>(*this);
    registerMovable<Ragdoll2DComponent>(*this);
#endif
#ifdef DORIAX_PHYSICS_3D
    registerMovable<Body3DComponent>(*this);
    registerMovable<Joint3DComponent>(*this);
    registerMovable<Character3DComponent>(*this);
    registerMovable<SoftBody3DComponent>(*this);
    registerMovable<Ragdoll3DComponent>(*this);
#endif
    registerMovable<InstancedMeshComponent>(*this);
    registerMovable<BundleComponent>(*this);
    registerMovable<ReflectionProbeComponent>(*this);
    registerMovable<WaterComponent>(*this);
    registerMovable<WaterExclusionComponent>(*this);
    registerMovable<SkinComponent>(*this);
    registerMovable<NetworkComponent>(*this);
}

EntityRegistry::EntityRegistry(EntityPool defaultPool) : EntityRegistry() {
    this->defaultPool = defaultPool;
}

EntityRegistry::~EntityRegistry(){
    // a crash guard may have left a destroy unfinished
    resetDestroyState();
    DestroyScope scope(*this);
    std::vector<Entity> entityList = entityManager.getEntityList();
    while(entityList.size() > 0){
        try{
            destroyEntity(entityList.front());
        }catch (...){
            // a component that keeps failing goes with its array
            entityManager.destroy(entityList.front());
        }
        // some entities can destroy other entities (ex: models)
        entityList = entityManager.getEntityList();
    }
}

void EntityRegistry::sortComponentsByTransform(Signature entitySignature){
    // Mesh component
    if (entitySignature.test(getComponentId<MeshComponent>())){
        auto meshes = componentManager.getComponentArray<MeshComponent>();
        meshes->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }

    // InstancedMesh component
    if (entitySignature.test(getComponentId<InstancedMeshComponent>())){
        auto instmeshes = componentManager.getComponentArray<InstancedMeshComponent>();
        instmeshes->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }

    // Model component
    if (entitySignature.test(getComponentId<ModelComponent>())){
        auto models = componentManager.getComponentArray<ModelComponent>();
        models->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }

    // Bone component
    if (entitySignature.test(getComponentId<BoneComponent>())){
        auto bones = componentManager.getComponentArray<BoneComponent>();
        bones->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }

    // Polygon component
    if (entitySignature.test(getComponentId<PolygonComponent>())){
        auto polygons = componentManager.getComponentArray<PolygonComponent>();
        polygons->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }

    // UI layout component
    if (entitySignature.test(getComponentId<UILayoutComponent>())){
        auto layout = componentManager.getComponentArray<UILayoutComponent>();
        layout->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }

    // UI component
    if (entitySignature.test(getComponentId<UIComponent>())){
        auto ui = componentManager.getComponentArray<UIComponent>();
        ui->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }

    // Points component
    if (entitySignature.test(getComponentId<PointsComponent>())){
        auto points = componentManager.getComponentArray<PointsComponent>();
        points->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }

    // Lines component
    if (entitySignature.test(getComponentId<LinesComponent>())){
        auto lines = componentManager.getComponentArray<LinesComponent>();
        lines->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }

    // Sound component
    if (entitySignature.test(getComponentId<SoundComponent>())){
        auto audios = componentManager.getComponentArray<SoundComponent>();
        audios->sortByComponent<Transform>(componentManager.getComponentArray<Transform>());
    }
}

void EntityRegistry::moveChildAux(Entity entity, bool increase, bool stopIfFound){
    Signature signature = entityManager.getSignature(entity);

    if (signature.test(getComponentId<Transform>())){
        auto transforms = componentManager.getComponentArray<Transform>();

        size_t entityIndex = transforms->getIndex(entity);
        //auto teste = transforms->getComponent(entity);
        Entity entityParent = transforms->getComponent(entity).parent;

        size_t nextIndex = entityIndex;
        if (increase){
            for (int i = (entityIndex+1); i < transforms->size(); i++){
                Transform& next = transforms->getComponentFromIndex(i);
                if (next.parent == entityParent){
                    nextIndex = i;
                    if (stopIfFound)
                        break;
                }
            }
            nextIndex = findBranchLastIndex(transforms->getEntity(nextIndex)) + 1;
        }else{
            for (int i = (entityIndex-1); i >= 0; i--){
                Transform& next = transforms->getComponentFromIndex(i);
                if (next.parent == entityParent){
                    nextIndex = i;
                    if (stopIfFound)
                        break;
                }
            }
        }

        moveChildToIndex(entity, nextIndex);
    }
}

void EntityRegistry::changeTransformChildren(Entity entity){
    auto transforms = componentManager.getComponentArray<Transform>();
    size_t start = transforms->entityToIndexMap.find(entity);
    if (start == SparseArray::NONE){
        return;
    }

    // its children, all in its branch, go up to its parent; runs
    // of slots removed in this destroy are jumped over
    const auto& removed = transforms->removedSlots;
    size_t next = removed.size();
    if (!removed.empty() && removed.back() > start){
        next = (removed.front() > start) ? 0 : std::upper_bound(removed.begin(), removed.end(), start) - removed.begin();
    }
    Entity newParent = transforms->componentArray[start].parent;
    for (size_t slot = start + 1; slot < transforms->componentArray.size(); slot++){
        if (next < removed.size() && removed[next] == slot){
            next = transforms->removedRunEnd(next);
            slot = removed[next - 1];
            continue;
        }
        Transform& child = transforms->componentArray[slot];
        size_t parentSlot = transforms->entityToIndexMap.find(child.parent);
        if (parentSlot == SparseArray::NONE || parentSlot < start || parentSlot >= slot){
            break;
        }
        if (child.parent == entity){
            child.parent = newParent;
            child.needUpdate = true;
        }
    }
}

Entity EntityRegistry::createEntity() {
    return (defaultPool == EntityPool::System)
        ? entityManager.createSystemEntity()
        : entityManager.createUserEntity();
}

Entity EntityRegistry::createUserEntity() {
    return entityManager.createUserEntity();
}

Entity EntityRegistry::createSystemEntity() {
    return entityManager.createSystemEntity();
}

bool EntityRegistry::isEntityCreated(Entity entity) const {
    return entityManager.isCreated(entity);
}

bool EntityRegistry::recreateEntity(Entity entity) {
    return entityManager.recreateEntity(entity);
}

void EntityRegistry::destroyEntity(Entity entity) {
    // gone already, or asked again by its own callbacks
    if (!entityManager.isCreated(entity) ||
        std::find(destroying.begin(), destroying.end(), entity) != destroying.end()) {
        return;
    }

    DestroyScope scope(*this);
    // allocated first: nothing can fail once its callbacks ran
    uint64_t* destroyedSlot = (batchDepth > 0) ? &destroyedAt[entity] : nullptr;
    const size_t releaseMark = releasing.size();
    releasing.reserve(releaseMark + componentManager.getArrayCount());
    destroying.push_back(entity);
    struct Unmark {
        EntityRegistry& registry;
        const uint32_t epoch;
        bool done = false;
        void now() {
            if (!done && epoch == registry.destroyEpoch) {
                registry.destroying.pop_back();
            }
            done = true;
        }
        ~Unmark() { now(); }
    } unmark{*this, destroyEpoch};

    onEntityDestroyed(entity, entityManager.getSignature(entity));
    // a callback cleared the registry: its id may be a new entity
    if (unmark.epoch != destroyEpoch) {
        return;
    }

    // a dead parent id would be adopted when the id is reused
    changeTransformChildren(entity);

    // out of lookups now, slots freed when the scope ends
    std::exception_ptr error;
    Signature kept = componentManager.entityDestroyed(entity, entityManager.getSignature(entity), error, releasing);
    if (error) {
        // what could not go stays, so it can be destroyed again
        entityManager.setSignature(entity, kept);
    } else {
        entityManager.destroy(entity);
        if (destroyedSlot && unmark.epoch == destroyEpoch) {
            *destroyedSlot = ++destroyCount;
        }
        // the release below may give its id to a new entity
        unmark.now();
    }

    // what its components held goes now, with the entity gone and
    // the arrays whole: it can destroy more entities
    releaseFrom(releaseMark);

    if (error) {
        std::rethrow_exception(error);
    }
}

void EntityRegistry::destroyEntities(std::vector<Entity> entities) {
    DestroyScope scope(*this);
    BatchScope batch(*this);

    const uint64_t start = destroyCount;
    for (Entity entity : entities) {
        // a callback destroyed it: the id may be a new entity
        auto it = destroyedAt.find(entity);
        if (it != destroyedAt.end() && it->second > start) {
            continue;
        }
        destroyEntity(entity);
        if (batch.epoch != destroyEpoch) {
            return;
        }
    }
}

void EntityRegistry::setEntityName(Entity entity, const std::string& name) {
    entityManager.setName(entity, name);
}

std::string EntityRegistry::getEntityName(Entity entity) const {
    return entityManager.getName(entity);
}

Entity EntityRegistry::findEntity(const std::string& name) const {
    return entityManager.findEntity(name);
}

Entity EntityRegistry::findEntity(const std::string& name, Entity parent) const {
    auto transforms = componentManager.getComponentArray<Transform>();
    size_t start = transforms->findIndex(parent);
    if (start == SparseArray::NONE){
        return NULL_ENTITY;
    }

    Entity found = NULL_ENTITY;
    for (size_t i = start + 1; i < transforms->size(); i++){
        Entity ancestor = transforms->getComponentFromIndex(i).parent;
        // a root or a parent before this one ends the branch
        if (ancestor == NULL_ENTITY){
            break;
        }
        size_t index = (ancestor == parent) ? start : transforms->findIndex(ancestor);
        if (index < start){
            break;
        }

        Entity entity = transforms->getEntity(i);
        if ((found != NULL_ENTITY && entity > found) || !entityManager.hasName(entity, name)){
            continue;
        }
        // children of a destroyed entity stay inside the branch
        size_t below = i;
        while (ancestor != parent && index > start && index < below){
            below = index;
            ancestor = transforms->getComponentFromIndex(index).parent;
            index = transforms->findIndex(ancestor);
        }
        if (ancestor == parent){
            found = entity;
        }
    }
    return found;
}

Entity EntityRegistry::findOldestParent(Entity entity){
    auto transforms = componentManager.getComponentArray<Transform>();

    size_t index = transforms->getIndex(entity);
    Entity lastParent = transforms->getComponentFromIndex(index).parent;

    for (int i = index - 1; i >= 0; i--){
        entity = transforms->getEntity(i);
        Transform& transform = transforms->getComponentFromIndex(i);
        if (entity == lastParent){
            lastParent = transform.parent;

            if (lastParent == NULL_ENTITY){
                return entity;
            }
        }
    }

    return entity;
}

bool EntityRegistry::isParentOf(Entity parent, Entity child) const {
    auto transforms = componentManager.getComponentArray<Transform>();

    if (!getSignature(parent).test(getComponentId<Transform>()) || !getSignature(child).test(getComponentId<Transform>())) {
        return false;
    }

    size_t index = transforms->getIndex(child);
    Entity lastParent = transforms->getComponentFromIndex(index).parent;

    if (lastParent == parent){
        return true;
    }
    if (lastParent == NULL_ENTITY){
        return false;
    }

    for (int i = index - 1; i >= 0; i--){
        Entity entity = transforms->getEntity(i);
        Transform& transform = transforms->getComponentFromIndex(i);
        if (entity == lastParent){
            lastParent = transform.parent;

            if (lastParent == parent){
                return true;
            }
            if (lastParent == NULL_ENTITY){
                return false;
            }
        }
    }

    return false;
}

size_t EntityRegistry::findBranchLastIndex(Entity entity){
    auto transforms = componentManager.getComponentArray<Transform>();

    // will throw error if entity has not Transform
    size_t start = transforms->getIndex(entity);

    // its descendants follow it, each after its parent
    size_t last = start;
    for (size_t i = start + 1; i < transforms->size(); i++){
        size_t parentIndex = transforms->findIndex(transforms->getComponentFromIndex(i).parent);
        if (parentIndex == SparseArray::NONE || parentIndex < start || parentIndex >= i){
            break;
        }
        last = i;
    }

    return last;
}

Entity EntityRegistry::getLastEntity() const{
    return entityManager.getLastUserEntity();
}

void EntityRegistry::setLastEntity(Entity entity){
    if (entity > entityManager.getLastUserEntity()){
        entityManager.setLastUserEntity(entity);
    }
}

std::vector<Entity> EntityRegistry::getEntityList() const{
    return entityManager.getEntityList();
}

size_t EntityRegistry::beginEntityRecord(){
    return entityManager.beginRecord();
}

std::vector<Entity> EntityRegistry::endEntityRecord(size_t record){
    return entityManager.endRecord(record);
}

void EntityRegistry::setDefaultEntityPool(EntityPool pool) { 
    defaultPool = pool;
}

EntityPool EntityRegistry::getDefaultEntityPool() const {
    return defaultPool;
}

void EntityRegistry::clear() {
    // entities a destroy is on are left to it
    DestroyScope scope(*this);
    std::vector<Entity> entities = getEntityList();
    for (Entity entity : entities) {
        // An owner's removal callbacks can destroy other entities in this snapshot.
        if (isEntityCreated(entity)) {
            destroyEntity(entity);
        }
    }
    // ids start over, as in a new registry
    entityManager.resetCounters();
}

void EntityRegistry::addEntityChild(Entity parent, Entity child, bool changeTransform){
    //----------DEBUG
    //printf("Add child - BEFORE\n");
    //auto transforms = componentManager.getComponentArray<Transform>();
    //for (int i = 0; i < transforms->size(); i++){
    //	auto transform = transforms->getComponentFromIndex(i);
    //	printf("Transform %i - Entity: %i - Parent: %i: %s\n", i, transforms->getEntity(i), transform.parent, getEntityName(transforms->getEntity(i)).c_str());
    //}
    //----------DEBUG

    Signature childSignature = entityManager.getSignature(child);
    if (childSignature.test(getComponentId<Transform>())){
        Transform& transformChild = componentManager.getComponent<Transform>(child);

        if (transformChild.parent == parent){
            return;
        }

        if (parent == NULL_ENTITY){
            size_t newIndex = findBranchLastIndex(findOldestParent(child)) + 1;
            moveChildToIndex(child, newIndex);

            Transform& transformChild = componentManager.getComponent<Transform>(child);

            transformChild.needUpdate = true;
            transformChild.parent = NULL_ENTITY;
            if (changeTransform){
                // set local position to be the same of world position
                transformChild.modelMatrix.decompose(transformChild.position, transformChild.scale, transformChild.rotation);
                // the matrix origin of a pivoted UI element is not its position
                if (UILayoutComponent* layout = findComponent<UILayoutComponent>(child)){
                    transformChild.position -= getUIPivotShift(*layout, transformChild.rotation, transformChild.scale);
                }
            }
        }else{
            Signature parentSignature = entityManager.getSignature(parent);
            if (parentSignature.test(getComponentId<Transform>())){
                // under itself, a descendant or a looped parent the hierarchy would loop
                auto transforms = componentManager.getComponentArray<Transform>();
                Entity ancestor = parent;
                for (size_t steps = 0; ancestor != NULL_ENTITY && ancestor != child && steps <= transforms->size(); steps++){
                    Transform* transform = transforms->findComponent(ancestor);
                    ancestor = transform ? transform->parent : NULL_ENTITY;
                }
                if (ancestor != NULL_ENTITY){
                    Log::error("Cannot add entity %u as child of entity %u: it would create a hierarchy cycle", child, parent);
                    return;
                }

                size_t newIndex = findBranchLastIndex(parent) + 1;
                moveChildToIndex(child, newIndex);

                Transform& transformParent = componentManager.getComponent<Transform>(parent);
                Transform& transformChild = componentManager.getComponent<Transform>(child);

                transformChild.needUpdate = true;
                if (transformChild.parent != parent) {
                    transformChild.parent = parent;

                    if (changeTransform){
                        Matrix4 localMatrix = transformParent.modelMatrix.inverse() * transformChild.modelMatrix;
                        localMatrix.decompose(transformChild.position, transformChild.scale, transformChild.rotation);
                        if (UILayoutComponent* layout = findComponent<UILayoutComponent>(child)){
                            transformChild.position -= getUIPivotShift(*layout, transformChild.rotation, transformChild.scale);
                        }
                    }

                }
            }
        }
    }

    //----------DEBUG
    //printf("Add child - AFTER\n");
    //for (int i = 0; i < transforms->size(); i++){
    //	auto transform = transforms->getComponentFromIndex(i);
    //	printf("Transform %i - Entity: %i - Parent: %i: %s\n", i, transforms->getEntity(i), transform.parent, getEntityName(transforms->getEntity(i)).c_str());
    //}
    //printf("\n");
    //----------DEBUG
}

void EntityRegistry::moveChildToIndex(Entity entity, size_t index){
    Signature signature = entityManager.getSignature(entity);

    if (signature.test(getComponentId<Transform>())){
        auto transforms = componentManager.getComponentArray<Transform>();
        size_t entityIndex = transforms->getIndex(entity);

        if (index != entityIndex){
            size_t lastChildIndex = findBranchLastIndex(entity);
            size_t length = lastChildIndex - entityIndex + 1;

            // the sort covers every component type in the branch
            Signature moved;
            for (size_t i = entityIndex; i <= lastChildIndex; i++){
                moved |= entityManager.getSignature(transforms->getEntity(i));
            }

            if (index > entityIndex){
                if (index > 0){ // Prevent underflow
                    index--;
                }
            }

            if (length == 1){
                transforms->moveEntityToIndex(entity, index);
            }else{
                if (index > entityIndex){
                    // Only adjust if moving past the entire range
                    if (index >= entityIndex + length) {
                        index = index - length + 1;
                    } else {
                        // Target is within our own range - nothing to do
                        return;
                    }
                }
                transforms->moveEntityRangeToIndex(entity, transforms->getEntity(lastChildIndex), index);
            }

            sortComponentsByTransform(moved);
        }
    }
}

void EntityRegistry::moveChildToTop(Entity entity){
    moveChildAux(entity, true, false);
}

void EntityRegistry::moveChildUp(Entity entity){
    moveChildAux(entity, true, true);
}

void EntityRegistry::moveChildDown(Entity entity){
    moveChildAux(entity, false, true);
}

void EntityRegistry::moveChildToBottom(Entity entity){
    moveChildAux(entity, false, false);
}

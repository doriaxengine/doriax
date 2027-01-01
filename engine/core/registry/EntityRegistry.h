// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef ENTITYREGISTRY_H
#define ENTITYREGISTRY_H

#include "Entity.h"
#include "EntityManager.h"
#include "ComponentManager.h"
#include "Signature.h"
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "component/MeshComponent.h"
#include "component/ModelComponent.h"
#include "component/BoneComponent.h"
#include "component/SkinComponent.h"
#include "component/SkyComponent.h"
#include "component/FogComponent.h"
#include "component/MirrorComponent.h"
#include "component/ReflectionProbeComponent.h"
#include "component/WaterComponent.h"
#include "component/WaterExclusionComponent.h"
#include "component/NetworkComponent.h"
#include "component/ImageComponent.h"
#include "component/UILayoutComponent.h"
#include "component/UIContainerComponent.h"
#include "component/SpriteComponent.h"
#include "component/SpriteAnimationComponent.h"
#include "component/Transform.h"
#include "component/LightComponent.h"
#include "component/Light2DComponent.h"
#include "component/Occluder2DComponent.h"
#include "component/ActionComponent.h"
#include "component/TimedActionComponent.h"
#include "component/PositionActionComponent.h"
#include "component/RotationActionComponent.h"
#include "component/ScaleActionComponent.h"
#include "component/ColorActionComponent.h"
#include "component/AlphaActionComponent.h"
#include "component/ParticlesComponent.h"
#include "component/PointsComponent.h"
#include "component/LinesComponent.h"
#include "component/TextComponent.h"
#include "component/UIComponent.h"
#include "component/ButtonComponent.h"
#include "component/PanelComponent.h"
#include "component/ScrollbarComponent.h"
#include "component/ScrollViewComponent.h"
#include "component/ProgressbarComponent.h"
#include "component/TextEditComponent.h"
#include "component/MeshPolygonComponent.h"
#include "component/PolygonComponent.h"
#include "component/AnimationComponent.h"
#include "component/KeyframeTracksComponent.h"
#include "component/MorphTracksComponent.h"
#include "component/RotateTracksComponent.h"
#include "component/TranslateTracksComponent.h"
#include "component/ScaleTracksComponent.h"
#include "component/ScriptComponent.h"
#include "component/TerrainComponent.h"
#include "component/SoundComponent.h"
#include "component/TilemapComponent.h"
#include "component/Body2DComponent.h"
#include "component/Joint2DComponent.h"
#include "component/Body3DComponent.h"
#include "component/Joint3DComponent.h"
#include "component/Character2DComponent.h"
#include "component/Character3DComponent.h"
#include "component/SoftBody3DComponent.h"
#include "component/Vehicle3DComponent.h"
#include "component/Ragdoll3DComponent.h"
#include "component/InstancedMeshComponent.h"
#include "component/BundleComponent.h"
#include "component/Bone2DComponent.h"
#include "component/IK2DComponent.h"
#include "component/IK3DComponent.h"
#include "component/Skin2DComponent.h"
#include "component/Ragdoll2DComponent.h"

namespace doriax {

    enum class EntityPool { User, System };

    class DORIAX_API EntityRegistry {
        friend class BundleManager;

    private:
        EntityManager entityManager;
        ComponentManager componentManager;
        EntityPool defaultPool = EntityPool::User;
        // in destroyEntity now: its callbacks cannot start it again
        std::vector<Entity> destroying;
        // the outermost destroy compacts the component arrays
        size_t destroyDepth = 0;
        // a crash guard's jump skips the scopes' destructors; a reset
        // moves the epoch, so the scopes left from before do nothing
        uint32_t destroyEpoch = 0;
        // what destroyed components held, freed once each entity is
        // gone, outside every array
        std::vector<std::pair<ComponentArrayBase*, void*>> releasing;
        // component types that moved children left unsorted
        Signature unsorted;
        bool sortDeferred = false;

        struct DestroyScope;
        void releaseFrom(size_t mark);

        void sortComponentsByTransform(Signature entitySignature);
        void moveChildAux(Entity entity, bool increase, bool stopIfFound);
        void changeTransformChildren(Entity entity);

        // entities created in between, for bundle builds
        size_t beginEntityRecord();
        std::vector<Entity> endEntityRecord(size_t record);

    protected:
        virtual void onComponentAdded(Entity entity, ComponentId componentId) { (void)entity; (void)componentId; }
        virtual void onComponentRemoved(Entity entity, ComponentId componentId) { (void)entity; (void)componentId; }
        virtual void onEntityDestroyed(Entity entity, Signature signature) { (void)entity; (void)signature; }

    public:
        EntityRegistry();
        EntityRegistry(EntityPool defaultPool);
        virtual ~EntityRegistry();

        //Entity methods

        Entity createEntity();
        Entity createUserEntity();   // 1001..0xFEFFFFFF
        Entity createSystemEntity(); // 1..1000, then from 0xFF000000
        bool recreateEntity(Entity entity); // for internal editor use only

        bool isEntityCreated(Entity entity) const;

        void destroyEntity(Entity entity);
        // destroyEntity on each, component arrays compacted once
        void destroyEntities(std::vector<Entity> entities);
        // ends unfinished destroys, as after a crash guard's jump
        void resetDestroyState(); // for internal editor use

        void addEntityChild(Entity parent, Entity child, bool changeTransform);

        // while on, moved children wait to be sorted together when it goes off
        void deferSort(bool defer); // for internal use

        void moveChildToIndex(Entity entity, size_t index); // for internal/editor use

        void moveChildToTop(Entity entity);
        void moveChildUp(Entity entity);
        void moveChildDown(Entity entity);
        void moveChildToBottom(Entity entity);

        Signature getSignature(Entity entity) const { return entityManager.getSignature(entity); }

        void setEntityName(Entity entity, const std::string& name);
        std::string getEntityName(Entity entity) const;

        // Looks up an existing entity by its name (as shown in the editor Structure panel).
        // Returns the first match, or NULL_ENTITY when no entity has that name.
        Entity findEntity(const std::string& name) const;
        // Same lookup, but restricted to descendants of 'parent'. Use this to resolve a
        // named child without depending on globally unique names.
        Entity findEntity(const std::string& name, Entity parent) const;

        Entity findOldestParent(Entity entity);
        bool isParentOf(Entity parent, Entity child) const;
        size_t findBranchLastIndex(Entity entity);

        Entity getLastEntity() const;
        // Raises the floor createUserEntity counts up from; recreateEntity is not bound by it.
        // A scene sets it past the ids it recreates, so what it creates next stays clear of them.
        void setLastEntity(Entity entity); // for internal editor use only
        void rewindLastEntity(Entity entity); // for internal editor use only
        std::vector<Entity> getEntityList() const;

        void setDefaultEntityPool(EntityPool pool);
        EntityPool getDefaultEntityPool() const;

        void clear();

        // Component methods

        template<typename T>
        void registerComponent(){
            componentManager.registerComponent<T>();
        }

        template<typename T>
        void addComponent(Entity entity){
            componentManager.addComponent<T>(entity);
            auto signature = entityManager.getSignature(entity);
            signature.set(componentManager.getComponentId<T>(), true);
            entityManager.setSignature(entity, signature);

            onComponentAdded(entity, componentManager.getComponentId<T>());
        }

        template<typename T>
        void addComponent(Entity entity, const T& component){
            componentManager.addComponent<T>(entity, component);
            auto signature = entityManager.getSignature(entity);
            signature.set(componentManager.getComponentId<T>(), true);
            entityManager.setSignature(entity, signature);

            onComponentAdded(entity, componentManager.getComponentId<T>());
        }

        template<typename T>
        void addComponent(Entity entity, T&& component){
            using Component = std::remove_cv_t<std::remove_reference_t<T>>;
            componentManager.addComponent<Component>(entity, std::forward<T>(component));
            auto signature = entityManager.getSignature(entity);
            signature.set(componentManager.getComponentId<Component>(), true);
            entityManager.setSignature(entity, signature);

            onComponentAdded(entity, componentManager.getComponentId<Component>());
        }

        template<typename T>
        void removeComponent(Entity entity){
            // the systems read the component they lose
            if (findComponent<T>(entity)) {
                onComponentRemoved(entity, componentManager.getComponentId<T>());
            }

            if (componentManager.getComponentId<T>() == getComponentId<Transform>()) {
                changeTransformChildren(entity);
            }

            void* holder = componentManager.removeComponent<T>(entity);
            // gone after a callback: a signature would bring it back
            if (entityManager.isCreated(entity)) {
                auto signature = entityManager.getSignature(entity);
                signature.set(componentManager.getComponentId<T>(), false);
                entityManager.setSignature(entity, signature);
            }
            // freed last: it can destroy this entity
            if (holder) {
                componentManager.getComponentArray<T>()->release(holder);
            }
        }

        template<typename T>
        T* findComponent(Entity entity) {
            return componentManager.findComponent<T>(entity);
        }

        template<typename T>
        T& getComponent(Entity entity) const {
            return componentManager.getComponent<T>(entity);
        }

        // C++ script of the entity, nullptr when it has none
        template<typename T>
        T* findScript(Entity entity) const {
            if (ScriptComponent* scripts = componentManager.findComponent<ScriptComponent>(entity)){
                for (const ScriptEntry& entry : scripts->scripts){
                    if (entry.typeIndex == scriptTypeIndex<T>()){
                        return static_cast<T*>(entry.instance);
                    }
                }
            }

            return nullptr;
        }

        template<typename T>
        T* findComponentFromIndex(size_t index) {
            return componentManager.findComponentFromIndex<T>(index);
        }

        template<typename T>
        T& getComponentFromIndex(size_t index) {
            return componentManager.getComponentFromIndex<T>(index);
        }

        template<typename T>
        ComponentId getComponentId() const{
            return componentManager.getComponentId<T>();
        }

        template<typename T>
        ComponentArray<T>* getComponentArray() const{
            return componentManager.getComponentArray<T>();
        }
    };

} // namespace doriax

#endif // ENTITYREGISTRY_H

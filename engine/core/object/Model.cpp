// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Model.h"

#include "io/Data.h"
#include "texture/TextureData.h"
#include "pool/TexturePool.h"

#include "subsystem/MeshSystem.h"
#include "component/ActionComponent.h"
#include "component/AnimationComponent.h"

#include <algorithm>
#include <sstream>
#include <cfloat>

using namespace doriax;

// -1 when no animation has the name
static int findAnimationIndex(Scene* scene, const ModelComponent& model, const std::string& name){
    for (size_t i = 0; i < model.animations.size(); i++){
        if (scene->findComponent<AnimationComponent>(model.animations[i]) && scene->getEntityName(model.animations[i]) == name){
            return (int)i;
        }
    }

    return -1;
}

Model::Model(Scene* scene): Mesh(scene){
    addComponent<ModelComponent>();
    getComponent<ModelComponent>().ownsParts = true;
}

Model::Model(Scene* scene, Entity entity): Mesh(scene, entity){
}

Model::~Model(){
    if (scene && isEntityOwned()){
        scene->getSystem<MeshSystem>()->destroyModelParts(entity);
    }
}

bool Model::loadModel(const std::string& filename){
    if (MeshSystem::isObjFile(filename)) {
        if (!loadOBJ(filename))
            return false;
    }else{
        if (!loadGLTF(filename))
            return false;
    }

    return true;
}

bool Model::loadOBJ(const std::string& filename){
    if (isEntityOwned() && !scene->getSystem<MeshSystem>()->destroyModelParts(entity)){
        return false;
    }

    bool ret = scene->getSystem<MeshSystem>()->loadOBJ(entity, filename);

    if (ret){
        getComponent<MeshComponent>().needReload = true;
    }else{
        getComponent<ModelComponent>().needUpdateModel = false; // the update would read it again
    }

    return ret;
}

bool Model::loadGLTF(const std::string& filename){
    // The parts are destroyed below, a reload puts their settings back
    MeshSystem::MeshSettingsByNode settings = scene->getSystem<MeshSystem>()->collectMeshSettings(entity, getComponent<ModelComponent>(), filename);

    if (isEntityOwned()){
        if (!scene->getSystem<MeshSystem>()->destroyModelParts(entity))
            return false;
        getComponent<ModelComponent>().ownsParts = true;
    }

    bool ret = scene->getSystem<MeshSystem>()->loadGLTF(entity, filename);

    ModelComponent& model = getComponent<ModelComponent>();
    if (ret){
        scene->getSystem<MeshSystem>()->applyMeshSettings(settings, entity, model);
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)){
            mesh->needReload = true;
        }
    }else{
        model.needUpdateModel = false; // the update would read it again
    }

    return ret;
}

Animation Model::getAnimation(int index){
    ModelComponent& model = getComponent<ModelComponent>();

    try{
        return Animation(scene, model.animations.at(index));
    }catch (const std::out_of_range& e){
		Log::error("Retrieving non-existent animation: %s", e.what());
		throw;
	}
}

Animation Model::findAnimation(const std::string& name){
    ModelComponent& model = getComponent<ModelComponent>();

    const int index = findAnimationIndex(scene, model, name);
    if (index >= 0){
        return Animation(scene, model.animations[index]);
    }
    Log::error("Retrieving non-existent animation: %s", name.c_str());
    throw std::out_of_range("vector animations is out of range");
}

bool Model::hasAnimation(const std::string& name) const{
    return findAnimationIndex(scene, getComponent<ModelComponent>(), name) >= 0;
}

void Model::playAnimation(int index, float fadeTime){
    ModelComponent& model = getComponent<ModelComponent>();

    Entity target;
    try{
        target = model.animations.at(index);
    }catch (const std::out_of_range& e){
        Log::error("Playing non-existent animation: %s", e.what());
        return;
    }

    // Fade out every other animation of this model that is currently running.
    for (Entity animEntity : model.animations){
        if (animEntity == target || animEntity == NULL_ENTITY || !scene->isEntityCreated(animEntity))
            continue;

        Signature signature = scene->getSignature(animEntity);
        if (!signature.test(scene->getComponentId<AnimationComponent>()) ||
            !signature.test(scene->getComponentId<ActionComponent>()))
            continue;

        const ActionComponent& action = scene->getComponent<ActionComponent>(animEntity);
        const bool fading = scene->getComponent<AnimationComponent>(animEntity).stopOnFadeOut;
        if (action.state == ActionState::Running || action.state == ActionState::Paused || action.startTrigger || fading){
            Animation(scene, animEntity).fadeOut(fadeTime);
        }
    }

    Animation(scene, target).fadeIn(fadeTime);
}

void Model::playAnimation(int index){
    ModelComponent& model = getComponent<ModelComponent>();

    float fadeTime = 0.0f;
    if (index >= 0 && index < (int)model.animations.size()){
        Entity target = model.animations[index];
        if (target != NULL_ENTITY && scene->isEntityCreated(target) &&
            scene->getSignature(target).test(scene->getComponentId<AnimationComponent>())){
            fadeTime = scene->getComponent<AnimationComponent>(target).defaultFadeTime;
        }
    }

    playAnimation(index, fadeTime);
}

void Model::playAnimation(const std::string& name, float fadeTime){
    ModelComponent& model = getComponent<ModelComponent>();

    const int index = findAnimationIndex(scene, model, name);
    if (index >= 0){
        playAnimation(index, fadeTime);
        return;
    }

    Log::error("Playing non-existent animation: %s", name.c_str());
}

void Model::playAnimation(const std::string& name){
    ModelComponent& model = getComponent<ModelComponent>();

    const int index = findAnimationIndex(scene, model, name);
    if (index >= 0){
        playAnimation(index);
        return;
    }

    Log::error("Playing non-existent animation: %s", name.c_str());
}

void Model::stopAnimations(float fadeTime){
    ModelComponent& model = getComponent<ModelComponent>();

    for (Entity animEntity : model.animations){
        if (animEntity == NULL_ENTITY || !scene->isEntityCreated(animEntity))
            continue;

        Signature signature = scene->getSignature(animEntity);
        if (!signature.test(scene->getComponentId<AnimationComponent>()) ||
            !signature.test(scene->getComponentId<ActionComponent>()))
            continue;

        const ActionComponent& action = scene->getComponent<ActionComponent>(animEntity);
        const bool fading = scene->getComponent<AnimationComponent>(animEntity).stopOnFadeOut;
        if (action.state == ActionState::Running || action.state == ActionState::Paused || action.startTrigger || fading){
            Animation(scene, animEntity).fadeOut(fadeTime);
        }
    }
}

Bone Model::getBone(const std::string& name){
    ModelComponent& model = getComponent<ModelComponent>();

    try{
        return Bone(scene, model.bonesNameMapping.at(name));
    }catch (const std::out_of_range& e){
		Log::error("Retrieving non-existent bone: %s", e.what());
		throw;
	}
}

Bone Model::getBone(int id){
    ModelComponent& model = getComponent<ModelComponent>();

    try{
        return Bone(scene, model.bonesIdMapping.at(id));
    }catch (const std::out_of_range& e){
		Log::error("Retrieving non-existent bone: %s", e.what());
		throw;
	}
}

float Model::getMorphWeight(const std::string& name){
    ModelComponent& model = getComponent<ModelComponent>();

    auto targets = scene->getSystem<MeshSystem>()->findMorphTargets(entity, model, name);
    if (!targets.empty()){
        return targets[0].first->morphWeights[targets[0].second];
    }else{
        Log::error("Retrieving non-existent morph weight '%s'", name.c_str());
    }

    return 0;
}

float Model::getMorphWeight(int id){
    if (id >= 0 && id < MAX_MORPHTARGETS){
        // the part with the targets is the one an animation sets
        for (MeshComponent* mesh : findMeshes()){
            for (unsigned int i = 0; i < mesh->numSubmeshes; i++){
                if (mesh->submeshes[i].hasMorphTarget){
                    return mesh->morphWeights[id];
                }
            }
        }
        return getMesh().morphWeights[id];
    }else{
        Log::error("Retrieving non-existent morph weight '%i'", id);
    }

    return 0;
}

void Model::setMorphWeight(const std::string& name, float value){
    ModelComponent& model = getComponent<ModelComponent>();

    auto targets = scene->getSystem<MeshSystem>()->findMorphTargets(entity, model, name);
    for (const auto& [mesh, index] : targets){
        mesh->morphWeights[index] = value;
    }
    if (targets.empty()){
        Log::error("Retrieving non-existent morph weight '%s'", name.c_str());
    }
}

void Model::setMorphWeight(int id, float value){
    if (id >= 0 && id < MAX_MORPHTARGETS){
        for (MeshComponent* mesh : findMeshes()){
            mesh->morphWeights[id] = value;
        }
    }else{
        Log::error("Retrieving non-existent morph weight '%i'", id);
    }
}

void Model::resetToBindPose(){
    ModelComponent& model = getComponent<ModelComponent>();
    scene->getSystem<MeshSystem>()->resetModelToBindPose(entity, model);
}

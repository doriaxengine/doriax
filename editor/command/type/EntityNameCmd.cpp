// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "EntityNameCmd.h"

#include "command/type/MultiPropertyCmd.h"

using namespace doriax;

editor::EntityNameCmd::EntityNameCmd(Project* project, uint32_t sceneId, Entity entity, std::string name){
    this->project = project;
    this->sceneId = sceneId;
    this->entity = entity;
    this->newName = name;
}

// 2D skins and ragdolls know their bones by name
void editor::EntityNameCmd::renameBone(Scene* scene){
    auto multiCmd = std::make_unique<MultiPropertyCmd>();
    auto rename = [&](Entity owner, Entity root, auto bones, ComponentType type, const std::string& property){
        if (root != entity && scene->findEntity(oldName, root) != entity) return;
        bool used = false;
        for (auto& bone : bones){
            if (bone.bone != oldName) continue;
            bone.bone = newName;
            used = true;
        }
        if (used) multiCmd->addPropertyCmd(project, sceneId, owner, type, property, bones);
    };

    if (scene->findComponent<Bone2DComponent>(entity)){
        auto skins = scene->getComponentArray<Skin2DComponent>();
        for (size_t i = 0; i < skins->size(); i++){
            const Skin2DComponent& skin = skins->getComponentFromIndex(i);
            rename(skins->getEntity(i), skin.skeleton, skin.bones, ComponentType::Skin2DComponent, "bones");
        }
        auto ragdolls = scene->getComponentArray<Ragdoll2DComponent>();
        for (size_t i = 0; i < ragdolls->size(); i++){
            const Entity owner = ragdolls->getEntity(i);
            rename(owner, owner, ragdolls->getComponentFromIndex(i).parts, ComponentType::Ragdoll2DComponent, "parts");
        }
    }
    multiCmd->execute();
    boneRename = std::move(multiCmd);
}

bool editor::EntityNameCmd::execute(){
    SceneProject* sceneProject = project->getScene(sceneId);
    // A Play-created entity is gone after Stop, and naming it would recreate the id
    if (!sceneProject || !sceneProject->scene->isEntityCreated(entity)){
        return false;
    }

    oldName = sceneProject->scene->getEntityName(entity);
    wasModified = project->getScene(sceneId)->isModified;

    renameBone(sceneProject->scene);
    if (project->isEntityInBundle(sceneId, entity)){
        project->bundleNameChanged(sceneId, entity, newName, false);
    }
    sceneProject->scene->setEntityName(entity, newName);

    sceneProject->isModified = true;

    return true;
}

void editor::EntityNameCmd::undo(){
    SceneProject* sceneProject = project->getScene(sceneId);
    if (!sceneProject || !sceneProject->scene->isEntityCreated(entity)){
        return;
    }

    if (project->isEntityInBundle(sceneId, entity)){
        project->bundleNameChanged(sceneId, entity, oldName, false);
    }
    sceneProject->scene->setEntityName(entity, oldName);
    boneRename->undo();

    sceneProject->isModified = wasModified;
}

bool editor::EntityNameCmd::mergeWith(editor::Command* otherCommand){
    return false;
}
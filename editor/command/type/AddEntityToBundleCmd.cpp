// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "AddEntityToBundleCmd.h"
#include "Out.h"
#include "util/ProjectUtils.h"

using namespace doriax;

editor::AddEntityToBundleCmd::AddEntityToBundleCmd(Project* project, uint32_t sceneId, Entity entity, Entity parent){
    this->project = project;
    this->sceneId = sceneId;
    this->entity = entity;
    this->parent = parent;
    this->wasModified = project->getScene(sceneId)->isModified;

    this->originalParent = NULL_ENTITY;
    this->originalTransformIndex = 0;
    this->hasTransform = false;

    SceneProject* sceneProject = project->getScene(sceneId);
    if (sceneProject) {
        Transform* transform = sceneProject->scene->findComponent<Transform>(entity);
        if (transform) {
            this->hasTransform = true;
            this->originalParent = transform->parent;
            this->originalTransformIndex = ProjectUtils::getTransformIndex(sceneProject->scene, entity);
        }
    }
}

bool editor::AddEntityToBundleCmd::execute(){
    if (project->isScenePlaying(sceneId)){
        Out::warning("Stop the scene to change the members of a bundle");
        return false;
    }

    // with the clips and tracks that act on it
    members = {entity};
    Scene* scene = project->getScene(sceneId)->scene;
    if (!scene->findComponent<BundleComponent>(entity)) {
        for (Entity action : ProjectUtils::getVirtualChildren(scene, {entity})) {
            if (!project->isEntityInBundle(sceneId, action)) members.push_back(action);
        }
    }

    bool result = project->addEntityToBundle(sceneId, members, parent, false);

    if (result){
        project->getScene(sceneId)->isModified = true;
    }

    return result;
}

void editor::AddEntityToBundleCmd::undo(){
    for (auto it = members.rbegin(); it != members.rend(); ++it) {
        project->removeEntityFromBundle(sceneId, *it, false);
    }

    if (hasTransform) {
        SceneProject* sceneProject = project->getScene(sceneId);
        if (sceneProject) {
            ProjectUtils::moveEntityOrderByTransform(sceneProject->scene, sceneProject->entities, entity, originalParent, originalTransformIndex, true);
        }
    }

    project->getScene(sceneId)->isModified = wasModified;
}

bool editor::AddEntityToBundleCmd::mergeWith(editor::Command* otherCommand){

    return false;
}

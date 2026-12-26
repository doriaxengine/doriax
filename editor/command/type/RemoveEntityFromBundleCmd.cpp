// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "RemoveEntityFromBundleCmd.h"
#include "Out.h"
#include "util/ProjectUtils.h"

using namespace doriax;

editor::RemoveEntityFromBundleCmd::RemoveEntityFromBundleCmd(Project* project, uint32_t sceneId, Entity entity, Entity parent){
    this->project = project;
    this->sceneId = sceneId;
    this->entity = entity;
    this->parent = parent;

    this->wasModified = project->getScene(sceneId)->isModified;
}

bool editor::RemoveEntityFromBundleCmd::execute(){
    if (project->isScenePlaying(sceneId)){
        Out::warning("Stop the scene to change the members of a bundle");
        return false;
    }

    const fs::path bundlePath = project->findEntityBundlePathFor(sceneId, entity);
    const EntityBundle* bundle = project->getEntityBundle(bundlePath);
    if (!bundle || bundle->getRegistryEntity(sceneId, entity) == NULL_ENTITY) {
        Out::error("Entity %u is not a member of a bundle", entity);
        return false;
    }

    // the clips and tracks that act on it leave too, before it
    recoveries.clear();
    std::vector<Entity> members = ProjectUtils::getVirtualChildren(project->getScene(sceneId)->scene, {entity});
    members.insert(members.begin(), entity);
    for (auto it = members.rbegin(); it != members.rend(); ++it) {
        if (project->findEntityBundlePathFor(sceneId, *it) == bundlePath) {
            recoveries.push_back(project->removeEntityFromBundle(sceneId, *it, false));
        }
    }

    bool result = !recoveries.back().empty();
    if (result){
        project->getScene(sceneId)->isModified = true;
    }

    return result;
}

void editor::RemoveEntityFromBundleCmd::undo(){
    for (auto it = recoveries.rbegin(); it != recoveries.rend(); ++it) {
        project->addEntityToBundle(sceneId, *it, parent, false);
    }

    project->getScene(sceneId)->isModified = wasModified;
}

bool editor::RemoveEntityFromBundleCmd::mergeWith(editor::Command* otherCommand){

    return false;
}

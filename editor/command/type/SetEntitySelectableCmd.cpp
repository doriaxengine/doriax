// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SetEntitySelectableCmd.h"

using namespace doriax;

editor::SetEntitySelectableCmd::SetEntitySelectableCmd(Project* project, uint32_t sceneId, const std::vector<Entity>& entities, bool selectable){
    this->project = project;
    this->sceneId = sceneId;
    this->entities = entities;
    this->selectable = selectable;

    SceneProject* sceneProject = project->getScene(sceneId);
    if (sceneProject){
        this->oldUnselectable = sceneProject->unselectableEntities;
        this->wasModified = sceneProject->isModified;
    }
}

bool editor::SetEntitySelectableCmd::execute(){
    SceneProject* sceneProject = project->getScene(sceneId);
    if (!sceneProject){
        return false;
    }

    for (Entity entity : entities){
        if (selectable){
            sceneProject->unselectableEntities.erase(entity);
        }else{
            sceneProject->unselectableEntities.insert(entity);
        }
    }
    sceneProject->isModified = true;

    return true;
}

void editor::SetEntitySelectableCmd::undo(){
    SceneProject* sceneProject = project->getScene(sceneId);
    if (!sceneProject){
        return;
    }

    sceneProject->unselectableEntities = oldUnselectable;
    sceneProject->isModified = wasModified;
}

bool editor::SetEntitySelectableCmd::mergeWith(editor::Command* otherCommand){

    return false;
}

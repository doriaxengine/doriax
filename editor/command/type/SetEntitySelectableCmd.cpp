// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SetEntitySelectableCmd.h"

using namespace doriax;

editor::SetEntitySelectableCmd::SetEntitySelectableCmd(Project* project, uint32_t sceneId, const std::vector<Entity>& entities, bool selectable){
    this->project = project;
    this->sceneId = sceneId;
    this->selectable = selectable;

    SceneProject* sceneProject = project->getScene(sceneId);
    if (sceneProject){
        // only the ones that change, undo leaves the others alone
        for (Entity entity : entities){
            bool wasSelectable = !sceneProject->unselectableEntities.count(entity);
            if (wasSelectable != selectable && sceneProject->scene->findComponent<Transform>(entity)) this->entities.push_back(entity);
        }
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

    for (Entity entity : entities){
        if (selectable){
            sceneProject->unselectableEntities.insert(entity);
        }else{
            sceneProject->unselectableEntities.erase(entity);
        }
    }
    sceneProject->isModified = wasModified;
}

bool editor::SetEntitySelectableCmd::mergeWith(editor::Command* otherCommand){

    return false;
}

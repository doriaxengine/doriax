// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SetEntitySelectableCmd.h"

using namespace doriax;

editor::SetEntitySelectableCmd::SetEntitySelectableCmd(Project* project, uint32_t sceneId, const std::vector<Entity>& entities, bool selectable) {
    this->project = project;
    this->sceneId = sceneId;
    this->entities = entities;
    this->newSelectable = selectable;

    SceneProject* sceneProject = project->getScene(sceneId);
    if (sceneProject) this->wasModified = sceneProject->isModified;
}

bool editor::SetEntitySelectableCmd::execute() {
    if (!project->getScene(sceneId)) {
        return false;
    }

    oldSelectable.clear();
    bool changed = false;
    for (Entity entity : entities) {
        bool oldValue = project->isEntitySelectable(sceneId, entity);
        oldSelectable.push_back(oldValue);
        if (oldValue != newSelectable) changed = true;
    }
    if (!changed) {
        return false;
    }

    for (Entity entity : entities) {
        project->setEntitySelectable(sceneId, entity, newSelectable);
    }
    return true;
}

void editor::SetEntitySelectableCmd::undo() {
    for (size_t i = 0; i < entities.size() && i < oldSelectable.size(); i++) {
        project->setEntitySelectable(sceneId, entities[i], oldSelectable[i]);
    }

    SceneProject* sceneProject = project->getScene(sceneId);
    if (sceneProject) {
        sceneProject->isModified = wasModified;
    }
}

bool editor::SetEntitySelectableCmd::mergeWith(Command* otherCommand) {
    return false;
}
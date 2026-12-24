// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "CommandHistory.h"
#include "type/GroupCmd.h"
#include <algorithm>
#include <stdio.h>

using namespace doriax;

std::function<void(size_t, bool)> editor::CommandHistory::onSceneModified = nullptr;

static void deleteFrom(std::vector<editor::Command*>& list, size_t start){
    for (size_t i = start; i < list.size(); i++){
        delete list[i];
    }
    list.resize(start);
}

editor::CommandHistory::CommandHistory(size_t sceneId): sceneId(sceneId){
}

editor::CommandHistory::~CommandHistory(){
    deleteFrom(list, 0);
    deleteFrom(editList, 0);
}

bool editor::CommandHistory::addCommand(editor::Command* cmd){
    // a pointer kept from an earlier frame: deleted, or here already
    if (!Command::isAlive(cmd)){
        return false;
    }
    if (std::find(list.begin(), list.end(), cmd) != list.end()){
        return true;
    }
    if (cmd->execute()){
        deleteFrom(list, index);

        if (list.size() > 0 && list.back()->canMerge() && cmd->canMerge()){
            if (cmd->mergeWith(list.back())){
                // what the older one held is in cmd now
                delete list.back();
                list.pop_back();
            }
        }

        list.push_back(cmd);
        index = list.size();
        totalRevision++;

        if (onSceneModified){
            onSceneModified(sceneId, cmd->affectsStructure());
        }
        return true;
    }

    delete cmd;
    return false;
}

bool editor::CommandHistory::addCommandNoMerge(Command* cmd){
    cmd->setNoMerge();
    return addCommand(cmd);
}

size_t editor::CommandHistory::getIndex() const{
    return index;
}

void editor::CommandHistory::groupFrom(size_t start){
    if (index != list.size() || start >= index) return;

    if (index - start > 1){
        GroupCmd* group = new GroupCmd(std::vector<Command*>(list.begin() + start, list.end()));
        list.resize(start);
        list.push_back(group);
        index = list.size();
    }
    list.back()->setNoMerge();
}

bool editor::CommandHistory::undo(){
    if (index > 0 && list[index-1]->canUndo()){
        const bool structural = list[index-1]->affectsStructure();
        list[index-1]->undo();
        index--;
        totalRevision++;

        if (onSceneModified){
            onSceneModified(sceneId, structural);
        }

        #ifdef _DEBUG
        printf("DEBUG: undo (%zu from %zu)\n", index, list.size());
        #endif
        return true;
    }
    return false;
}

bool editor::CommandHistory::redo(){
    if (index < list.size() && list[index]->canRedo() && list[index]->execute()){
        index++;
        totalRevision++;

        if (onSceneModified){
            onSceneModified(sceneId, list[index-1]->affectsStructure());
        }

        #ifdef _DEBUG
        printf("DEBUG: redo (%zu from %zu)\n", index, list.size());
        #endif
        return true;
    }
    return false;
}

uint64_t editor::CommandHistory::totalRevision = 0;

uint64_t editor::CommandHistory::getTotalRevision(){
    return totalRevision;
}

bool editor::CommandHistory::canUndo() const{
    return index > 0;
}

bool editor::CommandHistory::canRedo() const{
    return index < list.size();
}

void editor::CommandHistory::forEach(const std::function<void(Command*)>& function) const{
    for (const std::vector<Command*>* commands : {&editList, &list}){
        for (Command* command : *commands){
            function(command);
        }
    }
}

void editor::CommandHistory::clear(){
    deleteFrom(list, 0);
    index = 0;
    totalRevision++;
}

void editor::CommandHistory::beginPlay(){
    if (playing) return;

    playing = true;
    list.swap(editList);
    std::swap(index, editIndex);
}

void editor::CommandHistory::endPlay(){
    if (!playing) return;

    playing = false;
    // an entity made in Play stays, a redo could need its id
    if (!list.empty()){
        deleteFrom(editList, editIndex);
    }
    deleteFrom(list, 0);
    list.swap(editList);
    std::swap(index, editIndex);
    editIndex = 0;
    totalRevision++;
}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "CommandHistory.h"
#include <algorithm>
#include <stdio.h>
#include <utility>

using namespace doriax;

namespace {

    // The commands of a group, done already, as one step
    class GroupCmd : public editor::Command {
    private:
        std::vector<editor::Command*> commands;

    public:
        explicit GroupCmd(std::vector<editor::Command*> commands) : commands(std::move(commands)) {
            mergeable = false;
        }

        ~GroupCmd() override {
            for (editor::Command* command : commands) delete command;
        }

        // a redo that fails leaves nothing of the group done
        bool execute() override {
            for (size_t i = 0; i < commands.size(); i++) {
                if (commands[i]->execute()) continue;
                while (i > 0) commands[--i]->undo();
                return false;
            }
            return true;
        }

        void undo() override {
            for (auto it = commands.rbegin(); it != commands.rend(); ++it) (*it)->undo();
        }

        bool canUndo() const override {
            for (editor::Command* command : commands) {
                if (!command->canUndo()) return false;
            }
            return true;
        }

        bool canRedo() const override {
            for (editor::Command* command : commands) {
                if (!command->canRedo()) return false;
            }
            return true;
        }

        bool affectsStructure() const override {
            for (editor::Command* command : commands) {
                if (command->affectsStructure()) return true;
            }
            return false;
        }

        bool mergeWith(editor::Command*) override {
            return false;
        }
    };

}

std::function<void(size_t, bool)> editor::CommandHistory::onSceneModified = nullptr;

editor::CommandHistory::CommandHistory(size_t sceneId): sceneId(sceneId){
}

editor::CommandHistory::~CommandHistory(){
    for (int i = 0; i < list.size(); i++){
        delete list[i];
    }
}

bool editor::CommandHistory::addCommand(editor::Command* cmd){
    if (cmd->execute()){
        if (index < list.size()){
            for (auto it = list.begin() + index; it != list.end(); ++it) {
                delete *it;
            }

            list.erase(list.begin() + index, list.end());
        }

        // never with what came before a group; in one, only the steps
        // of the same change merge, whatever asked for no merge
        const bool first = grouping && list.size() <= groupStart;
        if (!first && !list.empty()){
            const bool merge = grouping ? cmd->canMergeWith(list.back()) : (list.back()->canMerge() && cmd->canMerge());
            if (merge && cmd->mergeWith(list.back())){
                // what the older one held is in cmd now
                delete list.back();
                list.pop_back();
            }
        }

        list.push_back(cmd);
        index = list.size();
        revision++;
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

void editor::CommandHistory::beginGroup(){
    endGroup();
    grouping = true;
    groupStart = index;
}

bool editor::CommandHistory::isGrouping() const{
    return grouping;
}

void editor::CommandHistory::endGroup(){
    if (!grouping) return;
    grouping = false;
    if (index != list.size() || list.size() <= groupStart) return;

    if (list.size() - groupStart > 1){
        GroupCmd* group = new GroupCmd(std::vector<Command*>(list.begin() + groupStart, list.end()));
        list.resize(groupStart);
        list.push_back(group);
        index = list.size();
    }
    list.back()->setNoMerge();
}

bool editor::CommandHistory::undo(){
    endGroup();
    if (index > 0 && list[index-1]->canUndo()){
        const bool structural = list[index-1]->affectsStructure();
        list[index-1]->undo();
        index--;
        revision++;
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
    endGroup();
    // a command that can't be redone keeps the history in place
    if (index < list.size() && list[index]->canRedo() && list[index]->execute()){
        index++;
        revision++;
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

uint64_t editor::CommandHistory::getRevision() const{
    return revision;
}

bool editor::CommandHistory::canUndo() const{
    return index > 0;
}

bool editor::CommandHistory::canRedo() const{
    return index < list.size();
}

void editor::CommandHistory::forEach(const std::function<void(Command*)>& function) const{
    for (Command* command : list){
        function(command);
    }
}

bool editor::CommandHistory::contains(const Command* command) const{
    return std::find(list.begin(), list.end(), command) != list.end();
}

void editor::CommandHistory::clear(){
    for (int i = 0; i < list.size(); i++){
        delete list[i];
    }
    list.clear();
    index = 0;
    grouping = false;
    revision++;
    totalRevision++;
}
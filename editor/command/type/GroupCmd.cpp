// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "GroupCmd.h"

using namespace doriax;

editor::GroupCmd::GroupCmd(std::vector<Command*> commands){
    this->commands = commands;
    this->mergeable = false;
}

editor::GroupCmd::~GroupCmd(){
    for (Command* command : commands){
        delete command;
    }
}

bool editor::GroupCmd::execute(){
    for (size_t i = 0; i < commands.size(); i++){
        if (!commands[i]->execute()){
            // nothing of the group stays done
            while (i > 0){
                commands[--i]->undo();
            }
            return false;
        }
    }
    return true;
}

void editor::GroupCmd::undo(){
    for (auto it = commands.rbegin(); it != commands.rend(); ++it){
        (*it)->undo();
    }
}

bool editor::GroupCmd::canUndo() const{
    for (Command* command : commands){
        if (!command->canUndo()) return false;
    }
    return true;
}

bool editor::GroupCmd::canRedo() const{
    for (Command* command : commands){
        if (!command->canRedo()) return false;
    }
    return true;
}

bool editor::GroupCmd::affectsStructure() const{
    for (Command* command : commands){
        if (command->affectsStructure()) return true;
    }
    return false;
}

bool editor::GroupCmd::mergeWith(Command* otherCommand){
    return false;
}

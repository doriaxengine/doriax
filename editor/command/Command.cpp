// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Command.h"

#include <unordered_set>

using namespace doriax;

static std::unordered_set<const editor::Command*>& liveCommands(){
    static std::unordered_set<const editor::Command*> commands;
    return commands;
}

editor::Command::Command(){
    liveCommands().insert(this);
}

editor::Command::Command(const Command& other){
    mergeable = other.mergeable;
    liveCommands().insert(this);
}

editor::Command::~Command(){
    liveCommands().erase(this);
}

bool editor::Command::isAlive(const Command* command){
    return command && liveCommands().count(command) > 0;
}

void editor::Command::seal(Command* command){
    if (isAlive(command)){
        command->setNoMerge();
    }
}

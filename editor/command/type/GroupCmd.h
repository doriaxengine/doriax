// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include <cstddef>
#include <vector>

namespace doriax::editor{

    // Commands already executed, undone and redone as one
    class GroupCmd: public Command{

    private:
        std::vector<Command*> commands;

    public:
        GroupCmd(std::vector<Command*> commands);
        virtual ~GroupCmd();

        bool execute() override;
        void undo() override;

        bool canUndo() const override;
        bool canRedo() const override;

        bool affectsStructure() const override;

        bool mergeWith(Command* otherCommand) override;
    };

}

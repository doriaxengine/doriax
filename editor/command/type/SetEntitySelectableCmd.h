// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "Project.h"

namespace doriax::editor {
    class SetEntitySelectableCmd : public Command {
    private:
        Project* project;
        uint32_t sceneId;
        std::vector<Entity> entities;
        bool newSelectable;
        std::vector<bool> oldSelectable;
        ModifiedMark wasModified;

    public:
        SetEntitySelectableCmd(Project* project, uint32_t sceneId, const std::vector<Entity>& entities, bool selectable);

        bool execute() override;
        void undo() override;

        bool mergeWith(Command* otherCommand) override;
    };
}
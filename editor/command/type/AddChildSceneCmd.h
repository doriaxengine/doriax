// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "Project.h"

namespace doriax::editor {
    class AddChildSceneCmd : public Command {
    private:
        Project* project;
        uint32_t sceneId;
        uint32_t childSceneId;

        ModifiedMark wasModified;

    public:
        AddChildSceneCmd(Project* project, uint32_t sceneId, uint32_t childSceneId);

        bool execute() override;
        void undo() override;
        bool canRedo() const override;

        bool mergeWith(Command* otherCommand) override;
    };
}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "Project.h"
#include <cstdint>
#include <string>
#include <vector>

namespace doriax::editor{

    class AddEntityToBundleCmd: public Command{

    private:
        Project* project;
        uint32_t sceneId;
        Entity entity;
        Entity parent;
        std::vector<Entity> members;

        ModifiedMark wasModified;

        Entity originalParent;
        size_t originalTransformIndex;
        bool hasTransform;

    public:
        AddEntityToBundleCmd(Project* project, uint32_t sceneId, Entity entity, Entity parent);

        bool execute() override;
        void undo() override;

        bool mergeWith(Command* otherCommand) override;
    };

}

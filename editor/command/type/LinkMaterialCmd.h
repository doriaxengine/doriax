// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "Project.h"
#include "Catalog.h"
#include <string>
#include <functional>

namespace doriax::editor{

    class LinkMaterialCmd: public Command{

    private:
        Project* project;
        uint32_t sceneId;
        Entity entity;
        ComponentType componentType;
        std::string propertyName;
        unsigned int submeshIndex;
        ModifiedMark wasModified;
        std::function<void()> onValueChanged;

        Material newMaterial;
        Material oldMaterial;
        std::string oldLinkedFilePath;
        uint32_t oldOverrideFields = 0;

    public:
        LinkMaterialCmd(Project* project, uint32_t sceneId, Entity entity, ComponentType componentType,
                        std::string propertyName, unsigned int submeshIndex,
                        Material newMaterial, std::function<void()> onValueChanged = nullptr);

        bool execute() override;
        void undo() override;

        bool mergeWith(Command* otherCommand) override;
    };

}

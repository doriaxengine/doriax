// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "Project.h"
#include "component/UILayoutComponent.h"

namespace doriax::editor{

    // Gives a layout its size back on undo, a restored preset rebuilds from it
    class UILayoutSizeCmd: public Command{

    private:
        Project* project;
        uint32_t sceneId;
        Entity entity;
        unsigned int oldWidth;
        unsigned int oldHeight;

    public:

        UILayoutSizeCmd(Project* project, uint32_t sceneId, Entity entity, unsigned int oldWidth, unsigned int oldHeight){
            this->project = project;
            this->sceneId = sceneId;
            this->entity = entity;
            this->oldWidth = oldWidth;
            this->oldHeight = oldHeight;
        }

        // the anchors and offsets set the new size
        bool execute() override{
            return true;
        }

        void undo() override{
            SceneProject* sceneProject = project->getScene(sceneId);
            if (!sceneProject){
                return;
            }
            if (UILayoutComponent* layout = sceneProject->scene->findComponent<UILayoutComponent>(entity)){
                layout->width = oldWidth;
                layout->height = oldHeight;
                layout->needUpdateSizes = true;
            }
        }

        bool affectsStructure() const override{
            return false;
        }

        bool canMergeWith(const Command* otherCommand) const override{
            const UILayoutSizeCmd* otherCmd = dynamic_cast<const UILayoutSizeCmd*>(otherCommand);
            return otherCmd != nullptr && sceneId == otherCmd->sceneId && entity == otherCmd->entity;
        }

        void getTargets(std::vector<uint32_t>& entities) const override{
            entities.push_back(entity);
        }

        bool mergeWith(Command* otherCommand) override{
            UILayoutSizeCmd* otherCmd = dynamic_cast<UILayoutSizeCmd*>(otherCommand);
            if (canMergeWith(otherCmd)){
                oldWidth = otherCmd->oldWidth;
                oldHeight = otherCmd->oldHeight;
                return true;
            }

            return false;
        }

    };

}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "Project.h"
#include <cstdint>
#include <string>

namespace doriax::editor{

    struct TransformCmdValue{
        Vector3 newPosition;
        Quaternion newRotation;
        Vector3 newScale;

        Vector3 oldPosition;
        Quaternion oldRotation;
        Vector3 oldScale;
    };

    class ObjectTransformCmd: public Command{

    private:
        Project* project;
        size_t sceneId;

        std::map<Entity, TransformCmdValue> props;

        ModifiedMark wasModified;

    public:
        ObjectTransformCmd(Project* project, size_t sceneId, Entity entity, Matrix4 localMatrix);
        ObjectTransformCmd(Project* project, size_t sceneId, Entity entity, Vector3 position, Quaternion rotation, Vector3 scale);

        bool execute() override;
        void undo() override;

        bool canMergeWith(const Command* otherCommand) const override;
        void getTargets(std::vector<uint32_t>& entities) const override;
        bool mergeWith(Command* otherCommand) override;

        // Only position/rotation/scale, and a gizmo drag issues one per frame.
        bool affectsStructure() const override { return false; }
    };

}
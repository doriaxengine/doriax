// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "Project.h"

namespace doriax::editor{

    // an edit of a sprite sheet file, which is then packed again
    class SheetEditCmd: public Command{

    private:
        Project* project;
        std::string sheetPath; // in the assets
        SpriteSheet before;
        SpriteSheet after;

        bool apply(const SpriteSheet& from, const SpriteSheet& to);

    public:
        SheetEditCmd(Project* project, const std::string& sheetPath, const SpriteSheet& before, const SpriteSheet& after);

        bool execute() override;
        void undo() override;

        bool mergeWith(Command* otherCommand) override;
        bool affectsStructure() const override { return false; }
    };

}

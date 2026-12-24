// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "command/type/DeleteFileCmd.h"
#include "Project.h"
#include <filesystem>

namespace fs = std::filesystem;

namespace doriax::editor{

    class CreateDirCmd: public Command{

    private:

        fs::path directory;
        // Undo trashes the folder, with what was saved in it since
        DeleteFileCmd deleteCmd;
        bool created = false;

    public:
        CreateDirCmd(Project* project, const fs::path& directory);

        bool execute() override;
        void undo() override;

        bool mergeWith(Command* otherCommand) override;
    };

}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "command/type/DeleteFileCmd.h"
#include "Project.h"
#include <vector>
#include <string>
#include <map>
#include <memory>
#include <filesystem>

namespace fs = std::filesystem;

namespace doriax::editor{

    struct FileCopyData{
        fs::path filename;
        fs::path sourceDirectory;
        fs::path targetDirectory;
        fs::path targetFilename; // empty until execute creates it
    };

    class CopyFileCmd: public Command{

    private:

        Project* project;
        std::vector<FileCopyData> files;
        bool copy;
        std::map<fs::path, uint32_t> sceneIds;
        // Undone copies, with the edits made in them since
        std::unique_ptr<DeleteFileCmd> trashed;

        void revert();
        void remapPaths(const fs::path& from, const fs::path& to, bool isDir, const std::string& extension);
        void assignNewSceneIds(const fs::path& sourcePath, const fs::path& copyPath, bool isDir);

    public:
        CopyFileCmd(Project* project, std::vector<std::string> sourceFiles, std::string currentDirectory, std::string targetDirectory, bool copy);
        CopyFileCmd(Project* project, std::vector<std::string> sourcePaths, std::string targetDirectory, bool copy);

        std::vector<fs::path> getTargetPaths() const;

        bool execute() override;
        void undo() override;

        bool mergeWith(Command* otherCommand) override;
    };

}

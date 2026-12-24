// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "RenameFileCmd.h"

#include "Out.h"
#include "util/FileUtils.h"
#include "util/Util.h"
#include "util/SpriteSheet.h"

using namespace doriax;

editor::RenameFileCmd::RenameFileCmd(Project* project, std::string oldName, std::string newName, std::string directory){
    this->project = project;
    this->oldFilename = fs::path(oldName).filename();
    this->newFilename = fs::path(newName).filename();
    this->directory = fs::path(directory);
}

void editor::RenameFileCmd::moveThumbnail(const fs::path& oldThumbnail, const fs::path& renamedFile){
    if (!project || oldThumbnail.empty()) {
        return;
    }

    std::error_code ec;
    // Nothing to move when the file never had a cached thumbnail.
    if (!fs::exists(oldThumbnail, ec) || ec) {
        return;
    }

    fs::path newThumbnail = project->getThumbnailPath(renamedFile);
    if (newThumbnail.empty() || newThumbnail == oldThumbnail) {
        return;
    }

    fs::create_directories(newThumbnail.parent_path(), ec);
    fs::rename(oldThumbnail, newThumbnail, ec);
}

bool editor::RenameFileCmd::execute(){
    fs::path sourceFs = directory / oldFilename;
    fs::path destFs = directory / newFilename;
    ClosedSceneRename closedScenes(project, {{sourceFs, destFs}});
    try {
        if (fs::exists(sourceFs)) {
            bool isDir = fs::is_directory(sourceFs);
            // Resolve the thumbnail path before the rename, while the source still exists.
            fs::path oldThumbnail = project ? project->getThumbnailPath(sourceFs) : fs::path();
            fs::rename(sourceFs, destFs);
            if (project) {
                moveThumbnail(oldThumbnail, destFs);
                closedScenes.moved(sourceFs, destFs);
                project->remapFilePaths(sourceFs, destFs, isDir);
                if (isDir || Util::isShaderFile(sourceFs.extension().string())) {
                    project->invalidateCustomShaders();
                }
            }
        }
    } catch (const fs::filesystem_error& e) {
        Out::error("Cannot rename \"%s\": %s", FileUtils::pathToUtf8(oldFilename).c_str(), e.code().message().c_str());
        return false;
    }

    return true;
}

void editor::RenameFileCmd::undo(){
    fs::path sourceFs = directory / newFilename;
    fs::path destFs = directory / oldFilename;
    ClosedSceneRename closedScenes(project, {{sourceFs, destFs}});
    try {
        if (fs::exists(sourceFs)) {
            bool isDir = fs::is_directory(sourceFs);
            // Resolve the thumbnail path before the rename, while the source still exists.
            fs::path oldThumbnail = project ? project->getThumbnailPath(sourceFs) : fs::path();
            fs::rename(sourceFs, destFs);
            if (project) {
                moveThumbnail(oldThumbnail, destFs);
                closedScenes.moved(sourceFs, destFs);
                project->remapFilePaths(sourceFs, destFs, isDir);
                if (isDir || Util::isShaderFile(sourceFs.extension().string())) {
                    project->invalidateCustomShaders();
                }
            }
        }
    } catch (const fs::filesystem_error& e) {
        Out::error("Cannot undo the rename of \"%s\": %s", FileUtils::pathToUtf8(oldFilename).c_str(), e.code().message().c_str());
    }
}

bool editor::RenameFileCmd::mergeWith(editor::Command* otherCommand){
    return false;
}

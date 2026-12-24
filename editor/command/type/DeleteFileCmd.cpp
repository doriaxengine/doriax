// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "DeleteFileCmd.h"

#include "Out.h"
#include "util/FileUtils.h"
#include "util/Util.h"
#include "util/TerrainMapFileWriter.h"

#include <filesystem>
#include <string>

using namespace doriax;

editor::DeleteFileCmd::DeleteFileCmd(Project* project, std::vector<fs::path> filePaths, fs::path rootPath){
    this->project = project;
    for (fs::path& file : filePaths){
        this->files.push_back({file, fs::path()});
    }
    this->trash = rootPath / ".trash";
}

fs::path editor::DeleteFileCmd::generateUniqueTrashPath(const fs::path& trashDir, const fs::path& originalFile) {
    fs::path basePath = trashDir / originalFile.filename();
    fs::path extension = originalFile.extension();
    fs::path stemPath = basePath.stem();
    
    if (!fs::exists(basePath)) {
        return basePath;
    }

    int counter = 1;
    fs::path newPath;
    do {
        newPath = trashDir / (stemPath.string() + " (" + std::to_string(counter) + ")" + extension.string());
        counter++;
    } while (fs::exists(newPath));

    return newPath;
}

bool editor::DeleteFileCmd::execute(){
    TerrainMapFileWriter::get().flushAll();

    std::vector<fs::path> deletedPaths;
    bool deletedShaderSource = false;

    for (DeleteFilesData& file : files){
        try {
            if (fs::exists(file.originalFile)) {
                const bool isDirectory = fs::is_directory(file.originalFile);
                deletedShaderSource |= isDirectory || Util::isShaderFile(file.originalFile.string());
                // Check if file is inside .trash directory or is .trash directory
                const fs::path relToTrash = fs::relative(file.originalFile, trash);
                if (file.originalFile == trash ||
                    (!relToTrash.empty() && *relToTrash.begin() != "..")) {
                    if (fs::is_directory(file.originalFile)) {
                        fs::remove_all(file.originalFile);
                    } else {
                        fs::remove(file.originalFile);
                    }
                    TerrainMapFileWriter::get().moved(file.originalFile, fs::path());
                } else {
                    // Normal deletion - move to trash with unique name
                    if (!fs::exists(trash)) {
                        fs::create_directory(trash);
                    }
                    file.trashFile = generateUniqueTrashPath(trash, file.originalFile);
                    fs::rename(file.originalFile, file.trashFile);
                    TerrainMapFileWriter::get().moved(file.originalFile, file.trashFile);
                }

                deletedPaths.push_back(file.originalFile);
            }
        } catch (const fs::filesystem_error& e) {
            Out::error("Cannot delete \"%s\": %s", FileUtils::pathToUtf8(file.originalFile.filename()).c_str(), e.code().message().c_str());
        }
    }

    if (project) {
        for (const auto& deletedPath : deletedPaths) {
            project->cleanupMaterialFilePath(deletedPath);
            project->cleanupSceneFilePath(deletedPath);
            project->cleanupEntityBundleFilePath(deletedPath);
            project->cleanupScriptFilePath(deletedPath);
            Project::ClearedTextures cleared;
            project->cleanupAssetFilePath(deletedPath, &cleared);
            for (DeleteFilesData& file : files) {
                if (file.originalFile == deletedPath) file.cleared = std::move(cleared);
            }
            project->cleanupShaderFilePath(deletedPath);
        }
        if (deletedShaderSource)
            project->invalidateCustomShaders();
    }

    return !deletedPaths.empty();
}

void editor::DeleteFileCmd::undo(){
    TerrainMapFileWriter::get().flushAll();
    bool restoredShaderSource = false;
    for (DeleteFilesData& file : files){
        try {
            // Only attempt to restore if the file was moved to trash (not permanently deleted)
            if (!file.trashFile.empty() && fs::exists(file.trashFile)) {
                if (fs::exists(file.originalFile)) {
                    throw fs::filesystem_error("cannot restore", file.originalFile, std::make_error_code(std::errc::file_exists));
                }
                fs::rename(file.trashFile, file.originalFile);
                TerrainMapFileWriter::get().moved(file.trashFile, file.originalFile);
                restoredShaderSource |= fs::is_directory(file.originalFile) ||
                                        Util::isShaderFile(file.originalFile.string());
            }
        } catch (const fs::filesystem_error& e) {
            Out::error("Cannot restore \"%s\": %s", FileUtils::pathToUtf8(file.originalFile.filename()).c_str(), e.code().message().c_str());
        }
    }
    if (project && restoredShaderSource)
        project->invalidateCustomShaders();
    // last cleared, first back: each walk sees what the next one left
    if (project) {
        for (auto it = files.rbegin(); it != files.rend(); ++it) {
            project->restoreClearedTextures(it->cleared);
            it->cleared = Project::ClearedTextures();
        }
    }
}

bool editor::DeleteFileCmd::mergeWith(editor::Command* otherCommand){
    return false;
}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "CreateDirCmd.h"

#include "Out.h"
#include "util/FileUtils.h"

using namespace doriax;

editor::CreateDirCmd::CreateDirCmd(Project* project, const fs::path& directory)
    : directory(directory), deleteCmd(project, {directory}, project->getProjectPath()){
}

bool editor::CreateDirCmd::execute(){
    if (created){
        deleteCmd.undo();
        return true;
    }

    std::error_code ec;
    created = fs::create_directory(directory, ec);
    if (ec){
        Out::error("Cannot create \"%s\": %s", FileUtils::pathToUtf8(directory.filename()).c_str(), ec.message().c_str());
    }
    return created;
}

void editor::CreateDirCmd::undo(){
    deleteCmd.execute();
}

bool editor::CreateDirCmd::mergeWith(editor::Command* otherCommand){
    return false;
}

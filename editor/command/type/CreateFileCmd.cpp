// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "CreateFileCmd.h"

#include "Out.h"
#include "util/FileUtils.h"

#include <fstream>

using namespace doriax;

editor::CreateFileCmd::CreateFileCmd(Project* project, const fs::path& file, const std::string& content)
    : file(file), content(content), deleteCmd(project, {file}, project->getProjectPath()){
}

bool editor::CreateFileCmd::execute(){
    if (created){
        deleteCmd.undo();
        return true;
    }

    std::ofstream out(file, std::ios::binary);
    if (!out.is_open()){
        Out::error("Cannot create \"%s\"", FileUtils::pathToUtf8(file.filename()).c_str());
        return false;
    }

    out << content;
    out.close();

    created = true;
    return true;
}

void editor::CreateFileCmd::undo(){
    deleteCmd.execute();
}

bool editor::CreateFileCmd::mergeWith(editor::Command* otherCommand){
    return false;
}

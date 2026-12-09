// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SheetEditCmd.h"

#include "util/FileUtils.h"

using namespace doriax;

editor::SheetEditCmd::SheetEditCmd(Project* project, const std::string& sheetPath, const SpriteSheet& before, const SpriteSheet& after)
    : project(project), sheetPath(sheetPath), before(before), after(after){
}

bool editor::SheetEditCmd::apply(const SpriteSheet& from, const SpriteSheet& to){
    if (!to.save(project->resolveAssetPath(FileUtils::pathFromUtf8(sheetPath)))){
        return false;
    }
    // sprites keep a renamed frame
    project->renameSheetFrames(sheetPath, SpriteSheet::getRenamedFrames(from, to));
    // a sheet that cannot be packed is still saved, and reported
    project->importSpriteSheet(sheetPath);
    return true;
}

bool editor::SheetEditCmd::execute(){
    return apply(before, after);
}

void editor::SheetEditCmd::undo(){
    apply(after, before);
}

bool editor::SheetEditCmd::mergeWith(editor::Command* otherCommand){
    return false;
}

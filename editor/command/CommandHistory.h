// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "Command.h"
#include <vector>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace doriax::editor{

    class CommandHistory{

    private:
        std::vector<Command*> list;
        size_t index = 0; // real index is (index-1)
        // the ones from before Play, while it runs
        std::vector<Command*> editList;
        size_t editIndex = 0;
        bool playing = false;
        static uint64_t totalRevision;
        size_t sceneId = 0;

    public:
        // Called after any command apply/undo/redo with the scene id and affectsStructure().
        static std::function<void(size_t, bool)> onSceneModified;

        explicit CommandHistory(size_t sceneId = 0);
        virtual ~CommandHistory();

        // false when the command did not execute, it is deleted then
        bool addCommand(Command* cmd);
        bool addCommandNoMerge(Command* cmd);

        // The commands added since the history was at start become one
        size_t getIndex() const;
        void groupFrom(size_t start);

        // false when the history did not move, also when the command refused
        bool undo();
        bool redo();

        bool canUndo() const;
        static uint64_t getTotalRevision();
        bool canRedo() const;

        void clear();

        // Play has steps of its own, gone at Stop
        void beginPlay();
        void endPlay();

        // every command it keeps, done or undone
        void forEach(const std::function<void(Command*)>& function) const;
    };

}


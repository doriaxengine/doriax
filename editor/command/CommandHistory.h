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
        uint64_t revision = 0;
        static uint64_t totalRevision;
        size_t sceneId = 0;
        bool grouping = false;
        size_t groupStart = 0;

    public:
        // Called after any command apply/undo/redo with the scene id and affectsStructure().
        static std::function<void(size_t, bool)> onSceneModified;

        explicit CommandHistory(size_t sceneId = 0);
        virtual ~CommandHistory();

        // false when the command did not execute, it is deleted then
        bool addCommand(Command* cmd);
        bool addCommandNoMerge(Command* cmd);

        void beginGroup();
        void endGroup();
        bool isGrouping() const;

        // false when the history did not move, also when the command refused
        bool undo();
        bool redo();

        bool canUndo() const;
        uint64_t getRevision() const;
        static uint64_t getTotalRevision();
        bool canRedo() const;

        void clear();

        // every command it keeps, done or undone
        void forEach(const std::function<void(Command*)>& function) const;
        bool contains(const Command* command) const;
    };

}


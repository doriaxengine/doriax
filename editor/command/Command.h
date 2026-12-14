// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <vector>

namespace doriax::editor{

    class Command{
    protected:
        bool mergeable = true;

    public:
        Command();
        Command(const Command& other);
        virtual ~Command();

        virtual bool execute() = 0;
        virtual void undo() = 0;

        // False when undoing or redoing now would break the project, so the history stays put
        virtual bool canUndo() const { return true; }
        virtual bool canRedo() const { return true; }

        virtual bool mergeWith(Command* olderCommand) = 0;
        virtual bool canMergeWith(const Command* olderCommand) const { return false; }
        // Entities it changes, for merges inside a MultiPropertyCmd
        virtual void getTargets(std::vector<uint32_t>& entities) const {}

        // True if this can change what the Structure tree shows. Defaults to true so a
        // new command is never silently stale.
        virtual bool affectsStructure() const { return true; }

        void setNoMerge() { mergeable = false; }
        bool canMerge() const { return mergeable; }

        // A pointer kept across frames may be of a deleted command
        static bool isAlive(const Command* command);
        static void seal(Command* command);
    };

}


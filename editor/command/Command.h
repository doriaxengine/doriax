// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

namespace doriax::editor{

    class Command{
    protected:
        bool mergeable = true;

    public:
        virtual ~Command() {}

        virtual bool execute() = 0;
        virtual void undo() = 0;

        // False when undoing or redoing now would break the project, so the history stays put
        virtual bool canUndo() const { return true; }
        virtual bool canRedo() const { return true; }

        virtual bool mergeWith(Command* olderCommand) = 0;
        // Whether mergeWith() would take olderCommand, changing neither
        virtual bool canMergeWith(const Command* olderCommand) const { return false; }

        // True if this can change what the Structure tree shows. Defaults to true so a
        // new command is never silently stale.
        virtual bool affectsStructure() const { return true; }

        void setNoMerge() { mergeable = false; }
        bool canMerge() const { return mergeable; }
    };

}


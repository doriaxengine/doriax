// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "registry/EntityRegistry.h"

namespace doriax::editor {

    // A redo gives its entities the ids of the first run, later commands keep them
    class ScopedRedoEntityIds {
    public:
        ScopedRedoEntityIds(EntityRegistry& r, Entity& firstRun)
            : reg(r), last(r.getLastEntity()) {
            if (firstRun == NULL_ENTITY) firstRun = last;
            reg.rewindLastEntity(firstRun);
        }
        ~ScopedRedoEntityIds() { reg.setLastEntity(last); }
    private:
        EntityRegistry& reg;
        Entity last;
    };

}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RESOURCEPRELOADER_H
#define RESOURCEPRELOADER_H

#include "Export.h"
#include "ResourceList.h"
#include <functional>
#include <memory>
#include <vector>

namespace doriax {

    // Loads a list of files in the background and holds them until released
    class DORIAX_API ResourcePreloader {
    private:
        bool started = false;
        size_t total = 0;
        ResourceList pending;
        std::vector<std::shared_ptr<void>> held;
        // removes a loaded file from its pool when no scene uses it
        std::vector<std::function<void()>> releases;

    public:
        // the files of more that list does not have yet
        static void addFiles(ResourceList& list, const ResourceList& more);

        bool isStarted() const;
        void start(ResourceList resources);
        // false when a synchronous load took this frame
        bool update();
        float getProgress() const;
        void release();
    };

}

#endif //RESOURCEPRELOADER_H

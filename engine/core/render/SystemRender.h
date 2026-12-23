// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SystemRender_h
#define SystemRender_h

#include "Export.h"
#include <stddef.h>
#include <stdint.h>

namespace doriax{
    class DORIAX_API SystemRender{
    public:
        static void setup();
        static bool preferFragmentBloomAndGTAO();
        static void commitQueue();
        static void executeQueue();
        static void commit();
        static void shutdown();
        // in this frame, without waiting for the GPU
        static bool hasUploadRoom(size_t size);

        static void scheduleCleanup(void (*cleanupFunc)(void* cleanupData), void* cleanupData, int32_t numFramesToDefer = 0);
        static void addQueueCommand(void (*custom_cb)(void* custom_data), void* custom_data);
    };
}

#endif /* SystemRender_h */
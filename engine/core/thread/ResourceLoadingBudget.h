// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RESOURCELOADINGBUDGET_H
#define RESOURCELOADINGBUDGET_H

#include "Export.h"
#include <stddef.h>

namespace doriax {

    // Main thread time a frame gives to resources that finished loading
    class DORIAX_API ResourceLoadingBudget {
    private:
        static double used;
        static double longest;
        static double lastUsed;
        static double lastLongest;
        static double budget;
        static double frameTime;
        static bool turnTaken;
        static int atOnce;

    public:
        // spends the time it lives
        class DORIAX_API Scope {
        private:
            const double start;

        public:
            Scope();
            ~Scope();
        };

        // the loads of its life do not wait, nor take the turn of others
        class DORIAX_API AtOnce {
        private:
            const bool active;

        public:
            AtOnce(bool active);
            ~AtOnce();
        };

        // a larger texture is sent in parts, over several frames
        static constexpr size_t UPLOAD_PART = 8 * 1024 * 1024;

        static void beginFrame();
        // the first of a frame always, the next ones while time and GPU upload room are left
        static bool canProcess(size_t uploadSize = 0);

        // of this frame so far, in seconds
        static double getUsed();
        // of the last frame
        static double getLastUsed();
        static double getLastLongest();
    };

}

#endif //RESOURCELOADINGBUDGET_H

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RESOURCELOADINGBUDGET_H
#define RESOURCELOADINGBUDGET_H

#include "Export.h"

namespace doriax {

    // Main thread time a frame gives to resources that finished loading
    class DORIAX_API ResourceLoadingBudget {
    private:
        static double used;
        static double budget;
        static double frameTime;

    public:
        // spends the time it lives
        class DORIAX_API Scope {
        private:
            const double start;

        public:
            Scope();
            ~Scope();
        };

        static void beginFrame();
        // the first of a frame always, the next ones while time is left
        static bool canProcess();
    };

}

#endif //RESOURCELOADINGBUDGET_H

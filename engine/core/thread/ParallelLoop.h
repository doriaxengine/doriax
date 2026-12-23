// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef PARALLELLOOP_H
#define PARALLELLOOP_H

#include "Export.h"
#include <cstddef>
#include <functional>
#include <memory>

namespace doriax {

    // Calls a function for each index on the workers, finish() helps and waits,
    // and throws again what a call threw
    class DORIAX_API ParallelLoop {
    private:
        struct State;

        std::shared_ptr<State> state;

    public:
        ParallelLoop();
        ~ParallelLoop();
        ParallelLoop(const ParallelLoop&) = delete;
        ParallelLoop& operator=(const ParallelLoop&) = delete;

        void start(size_t count, std::function<void(size_t)> function);
        bool isDone() const;
        void finish();

        static void run(size_t count, std::function<void(size_t)> function);
    };

}

#endif //PARALLELLOOP_H

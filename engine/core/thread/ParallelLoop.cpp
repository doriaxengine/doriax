// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ParallelLoop.h"

#include "Engine.h"
#include "ThreadPoolManager.h"

#include <algorithm>
#include <exception>

using namespace doriax;

struct ParallelLoop::State {
    std::function<void(size_t)> function;
    size_t count = 0;
    std::atomic<size_t> next{0};
    std::atomic<size_t> done{0};
    std::mutex mutex;
    std::condition_variable finished;
    std::exception_ptr error; // the first one, for finish()

    void work() {
        for (size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1)) {
            try {
                function(i);
            } catch (...) {
                std::lock_guard<std::mutex> lock(mutex);
                if (!error)
                    error = std::current_exception();
            }
            if (done.fetch_add(1) + 1 == count) {
                std::lock_guard<std::mutex> lock(mutex);
                finished.notify_all();
            }
        }
    }
};

ParallelLoop::ParallelLoop() {
}

ParallelLoop::~ParallelLoop() {
    try {
        finish();
    } catch (...) {
        // nobody is left to take it
    }
}

void ParallelLoop::start(size_t count, std::function<void(size_t)> function) {
    finish();

    state = std::make_shared<State>();
    state->function = std::move(function);
    state->count = count;

#ifndef NO_THREAD_SUPPORT
    // a late worker finds nothing to do, it keeps the state alive
    const size_t workers = std::min(count, (size_t)std::max(std::thread::hardware_concurrency(), 2u) - 1);
    for (size_t i = 0; i < workers; i++) {
        ThreadPoolManager::getInstance().enqueue([shared = state] { shared->work(); });
    }
#else
    state->work();
#endif
}

bool ParallelLoop::isDone() const {
    return !state || state->done.load() == state->count;
}

void ParallelLoop::finish() {
    if (!state)
        return;

    state->work();

    std::unique_lock<std::mutex> lock(state->mutex);
    state->finished.wait(lock, [this] { return state->done.load() == state->count; });
    const std::exception_ptr error = state->error;
    lock.unlock();
    state.reset();

    if (error)
        std::rethrow_exception(error);
}

void ParallelLoop::run(size_t count, std::function<void(size_t)> function) {
    ParallelLoop loop;
    loop.start(count, std::move(function));
    loop.finish();
}

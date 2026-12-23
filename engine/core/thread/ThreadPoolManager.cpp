// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ThreadPoolManager.h"
#include "ResourceLoad.h"

#include <algorithm>

using namespace doriax;

std::unique_ptr<ThreadPoolManager> ThreadPoolManager::instance = nullptr;
std::mutex ThreadPoolManager::instanceMutex;

ThreadPoolManager::ThreadPoolManager(size_t numThreads): running(numThreads) {
    for(size_t i = 0; i < numThreads; ++i) {
        // one worker stays free of Low tasks for the game's own loads
        const bool reserved = i == 0 && numThreads > 1;
        workers.emplace_back([this, i, reserved] {
            for(;;) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(this->queueMutex);
                    this->running[i] = nullptr;
                    this->finished.notify_all();
                    size_t index = 0;
                    this->condition.wait(lock, [this, reserved, &index]{ 
                        index = findTask(reserved);
                        return this->stop || index < this->tasks.size(); 
                    });
                    
                    if(index == this->tasks.size())
                        return;
                        
                    task = std::move(this->tasks[index].run);
                    this->running[i] = std::move(this->tasks[index].token);
                    this->tasks.erase(this->tasks.begin() + index);
                    this->taken++;
                }
                task();
            }
        });
    }
}

void ThreadPoolManager::push(std::function<void()> run, std::shared_ptr<ResourceLoadToken> token) {
    {
        std::lock_guard<std::mutex> lock(queueMutex);

        if(stop)
            throw std::runtime_error("enqueue on stopped ThreadPool");

        tasks.push_back({std::move(run), std::move(token)});
    }
    // all, the reserved one may not take it
    condition.notify_all();
}

size_t ThreadPoolManager::findTask(bool reserved) const {
    size_t best = tasks.size();
    TaskPriority bestPriority = TaskPriority::Low;
    for (size_t i = 0; i < tasks.size(); i++) {
        const ResourceLoadToken* token = tasks[i].token.get();
        const TaskPriority priority = token ? token->priority.load() : TaskPriority::High;
        if (reserved && priority == TaskPriority::Low)
            continue;
        if (best == tasks.size() || priority < bestPriority) {
            best = i;
            bestPriority = priority;
        }
        // none goes before a High one, and every eighth is the oldest
        if (bestPriority == TaskPriority::High || taken % 8 == 0)
            break;
    }

    return best;
}

void ThreadPoolManager::notifyWorkers() {
    // under the lock, so no worker is between its check and its wait
    { std::lock_guard<std::mutex> lock(queueMutex); }
    condition.notify_all();
}

ThreadPoolManager& ThreadPoolManager::getInstance() {
    std::lock_guard<std::mutex> lock(instanceMutex);
    if (!instance) {
        instance = std::unique_ptr<ThreadPoolManager>(new ThreadPoolManager());
    }
    return *instance;
}

void ThreadPoolManager::initialize(size_t maxThreads) {
    std::lock_guard<std::mutex> lock(instanceMutex);
    if (!instance) {
        instance = std::unique_ptr<ThreadPoolManager>(new ThreadPoolManager(maxThreads));
    }
}

size_t ThreadPoolManager::getQueueSize() const {
    std::lock_guard<std::mutex> lock(queueMutex);  // Now works because queueMutex is mutable
    return tasks.size();
}

size_t ThreadPoolManager::getQueuedLoads() const {
    std::lock_guard<std::mutex> lock(queueMutex);
    return std::count_if(tasks.begin(), tasks.end(), [](const Task& task) { return task.token != nullptr; });
}

void ThreadPoolManager::shutdown() {
    std::unique_ptr<ThreadPoolManager> closing;
    {
        std::lock_guard<std::mutex> lock(instanceMutex);
        closing = std::move(instance);
    }
    // joined here without the lock, which a task may ask for
}

void ThreadPoolManager::waitCancelled() {
    ThreadPoolManager* pool;
    {
        std::lock_guard<std::mutex> lock(instanceMutex);
        pool = instance.get();
    }
    if (!pool) return;

    std::unique_lock<std::mutex> lock(pool->queueMutex);
    pool->finished.wait(lock, [pool] {
        return std::none_of(pool->running.begin(), pool->running.end(), [](const auto& token) {
            return token && token->cancelled;
        });
    });
}

ThreadPoolManager::~ThreadPoolManager() {
    stop = true;
    notifyWorkers();
    for(std::thread &worker: workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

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
        workers.emplace_back([this, i] {
            for(;;) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(this->queueMutex);
                    this->running[i] = nullptr;
                    this->finished.notify_all();
                    this->condition.wait(lock, [this]{ 
                        return this->stop || !this->tasks.empty(); 
                    });
                    
                    if(this->stop && this->tasks.empty())
                        return;
                        
                    task = std::move(this->tasks.front().run);
                    this->running[i] = std::move(this->tasks.front().token);
                    this->tasks.pop();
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

        tasks.push({std::move(run), std::move(token)});
    }
    condition.notify_one();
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

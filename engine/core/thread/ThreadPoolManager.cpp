// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ThreadPoolManager.h"

using namespace doriax;

std::unique_ptr<ThreadPoolManager> ThreadPoolManager::instance = nullptr;
std::mutex ThreadPoolManager::instanceMutex;

ThreadPoolManager::ThreadPoolManager(size_t numThreads) {
    for(size_t i = 0; i < numThreads; ++i) {
        workers.emplace_back([this] {
            for(;;) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lock(this->queueMutex);
                    this->condition.wait(lock, [this]{ 
                        return this->stop || !this->tasks.empty(); 
                    });
                    
                    if(this->stop && this->tasks.empty())
                        return;
                        
                    task = std::move(this->tasks.front());
                    this->tasks.pop();
                }
                task();
            }
        });
    }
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

ThreadPoolManager::~ThreadPoolManager() {
    stop = true;
    notifyWorkers();
    for(std::thread &worker: workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

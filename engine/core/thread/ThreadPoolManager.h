// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef threadpoolmanager_h
#define threadpoolmanager_h

#include "Export.h"
#include <queue>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <future>
#include <functional>
#include <atomic>
#include <memory>
#include <vector>

namespace doriax {

    struct ResourceLoadToken;

    class DORIAX_API ThreadPoolManager {
    private:
        struct Task {
            std::function<void()> run;
            std::shared_ptr<ResourceLoadToken> token; // null when it is not a load
        };

        static std::unique_ptr<ThreadPoolManager> instance;
        static std::mutex instanceMutex;
        
        std::vector<std::thread> workers;
        std::queue<Task> tasks;
        std::vector<std::shared_ptr<ResourceLoadToken>> running; // by worker
        mutable std::mutex queueMutex;  // Added mutable for const methods
        std::condition_variable condition;
        std::condition_variable finished;
        std::atomic<bool> stop{false};
        
        ThreadPoolManager(size_t numThreads = std::thread::hardware_concurrency());

        void push(std::function<void()> run, std::shared_ptr<ResourceLoadToken> token);
        
    public:
        static ThreadPoolManager& getInstance();
        static void initialize(size_t maxThreads = std::thread::hardware_concurrency());
        static void shutdown();
        // until no worker runs a cancelled load
        static void waitCancelled();

        // Best-effort cleanup must not create a pool after shutdown.
        template<class F>
        static void enqueueIfRunning(F&& task) {
            std::lock_guard<std::mutex> lock(instanceMutex);
            if (instance && !instance->stop) {
                instance->enqueue(std::forward<F>(task));
            }
        }
        
        template<class F, class... Args>
        auto enqueue(F&& f, Args&&... args) 
            -> std::future<std::invoke_result_t<F, Args...>>;
            
        // a load, which its token can cancel
        template<class F>
        auto enqueueLoad(std::shared_ptr<ResourceLoadToken> token, F&& f)
            -> std::future<std::invoke_result_t<F>>;

        void notifyWorkers();

        size_t getQueueSize() const;
        ~ThreadPoolManager();
    };

    // Template implementation must be in the header
    template<class F, class... Args>
    auto ThreadPoolManager::enqueue(F&& f, Args&&... args) 
        -> std::future<std::invoke_result_t<F, Args...>> {
        
        using return_type = std::invoke_result_t<F, Args...>;
        
        auto task = std::make_shared<std::packaged_task<return_type()>>(
            std::bind(std::forward<F>(f), std::forward<Args>(args)...)
        );
        
        std::future<return_type> res = task->get_future();
        push([task](){ (*task)(); }, nullptr);
        return res;
    }

    template<class F>
    auto ThreadPoolManager::enqueueLoad(std::shared_ptr<ResourceLoadToken> token, F&& f)
        -> std::future<std::invoke_result_t<F>> {

        auto task = std::make_shared<std::packaged_task<std::invoke_result_t<F>()>>(std::forward<F>(f));
        auto res = task->get_future();
        push([task](){ (*task)(); }, std::move(token));
        return res;
    }

}

#endif /* threadpoolmanager_h */

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RESOURCELOAD_H
#define RESOURCELOAD_H

#include "Export.h"
#include "ResourceProgress.h"
#include "ThreadPoolManager.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace doriax {

    enum class TaskPriority {
        High,
        Normal,
        Low
    };

    // shared by a load and its worker, which stops early once cancelled
    struct DORIAX_API ResourceLoadToken {
        std::atomic<bool> cancelled{false};
        std::atomic<TaskPriority> priority;
        const uint64_t buildId;

        ResourceLoadToken();

        // between the steps of a worker, throws once cancelled
        void step(float progress) const;

        // High while a scene loads, Low inside a BackgroundScope
        static TaskPriority getRequestPriority();

        struct DORIAX_API BackgroundScope {
            BackgroundScope();
            ~BackgroundScope();
        };
    };

    template<typename Future>
    struct PendingResourceLoad {
        Future future;
        std::shared_ptr<ResourceLoadToken> token = std::make_shared<ResourceLoadToken>();
        int releasedFrames = -1; // negative while wanted

        // asked for again, maybe by a more urgent user
        void poll(){
            releasedFrames = -1;
            const TaskPriority requested = ResourceLoadToken::getRequestPriority();
            if (requested < token->priority){
                token->priority = requested;
                ThreadPoolManager::getInstance().notifyWorkers();
            }
        }

        // ends in a few frames unless another user polls it
        void release(){
            releasedFrames = 0;
        }

        void cancel(){
            token->cancelled = true;
            ResourceProgress::failBuild(token->buildId);
        }
    };

    // called each frame
    template<typename Loads>
    void cancelReleasedLoads(Loads& loads){
        constexpr int unwantedFrames = 10;
        for (auto it = loads.begin(); it != loads.end();){
            if (it->second.releasedFrames >= 0 && ++it->second.releasedFrames > unwantedFrames){
                it->second.cancel();
                it = loads.erase(it);
            }else{
                ++it;
            }
        }
    }

    // waits for the ones already running, those cancelled before too
    template<typename Loads>
    void cancelAllLoads(Loads& loads, std::mutex& mutex){
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto& [key, load] : loads){
                load.cancel();
            }
            loads.clear();
        }
        ThreadPoolManager::waitCancelled();
    }

}

#endif //RESOURCELOAD_H

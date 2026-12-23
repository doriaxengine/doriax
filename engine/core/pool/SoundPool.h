// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SOUNDPOOL_H
#define SOUNDPOOL_H

#include "Engine.h"
#include "thread/ResourceLoad.h"

#include <atomic>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace SoLoud{
    class AudioSource;
}

namespace doriax{

    typedef std::map<std::string, std::shared_ptr<SoLoud::AudioSource>> sounds_t;

    struct SoundLoadResult {
        std::string id;
        ResourceLoadState state = ResourceLoadState::NotStarted;
        std::string errorMessage;
        std::shared_ptr<SoLoud::AudioSource> data = nullptr;

    };

    typedef std::unordered_map<std::string, PendingResourceLoad<std::future<SoundLoadResult>>> pending_sounds_t;

    class DORIAX_API SoundPool{
    private:
        // never destroyed, sounds released at exit still use them
        static sounds_t& getMap();
        static pending_sounds_t& getPendingBuilds();
        static std::unordered_set<std::string>& getFailedBuilds();
        static std::mutex& getCacheMutex();
        static std::atomic<bool> shutdownRequested;

        static SoundLoadResult loadSoundInternal(const std::string& filename, bool streaming, const ResourceLoadToken* token);
        static std::string getSoundDisplayName(const std::string& path);

    public:
        // a streamed file has its own entry
        static std::string getId(const std::string& filename, bool streaming);
        // streamed, the file stays compressed and is decoded while it plays
        // without workers, an urgent one does not wait for a later frame
        static SoundLoadResult loadFromFile(const std::string& id, const std::string& filename, bool streaming = false, bool urgent = false);
        static double getLength(SoLoud::AudioSource& source);
        // A failed file is not tried again until this or remove()
        static void retry(const std::string& id);

        static void requestShutdown();
        // re-allows async loads after a recreated view
        static void cancelShutdown();

        static void remove(const std::string& id);
        // a load in flight ends unless asked for again
        static void release(const std::string& id);
        // called each frame
        static void cancelReleased();

        // necessary for engine shutdown
        static void clear();
        // removes only entries no one else references (safe while other scenes are alive)
        static void clearUnused();
    };
}

#endif /* SOUNDPOOL_H */
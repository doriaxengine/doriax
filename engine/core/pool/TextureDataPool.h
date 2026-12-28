// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TEXTUREDATAPOOL_H
#define TEXTUREDATAPOOL_H

#include "Engine.h"
#include "render/TextureRender.h"
#include "texture/TextureData.h"
#include "thread/ResourceLoad.h"

#include <functional>
#include <map>
#include <memory>
#include <array>

#include <mutex>
#include <future>
#include <set>
#include <unordered_map>
#include <vector>
#include <atomic>

namespace doriax{

    typedef std::map< std::string, std::shared_ptr<std::array<TextureData,6>> > texturesdata_t;

    struct TextureLoadResult {
        std::string id;
        ResourceLoadState state = ResourceLoadState::NotStarted;
        std::string errorMessage;
        std::shared_ptr<std::array<TextureData, 6>> data = nullptr;

        TextureLoadResult() = default;

        explicit operator bool() const {
            return state == ResourceLoadState::Finished;
        }
    };

    typedef std::unordered_map<std::string, PendingResourceLoad<std::future<TextureLoadResult>>> pending_texturesdata_t;

    // what an id was read from, to read it again
    struct TextureFiles {
        std::array<std::string, 6> paths;
        size_t numFaces = 1;
        bool fixAlphaBorder = false;
        bool heightMap = false;
    };

    class DORIAX_API TextureDataPool{
    private:
        // never destroyed, textures released at exit still use them
        static texturesdata_t& getMap();
        static pending_texturesdata_t& getPendingBuilds();
        static std::mutex& getCacheMutex();

        // kept for the session, an id comes back from the same files
        static std::map<std::string, TextureFiles> files;
        // each array a file id was read into, copies hold the old ones
        static std::unordered_map<std::string, std::vector<std::weak_ptr<std::array<TextureData,6>>>> fileCopies;
        // what gives the pixels of an id that is in no file
        static std::unordered_map<std::string, std::function<std::shared_ptr<std::array<TextureData,6>>()>> sources;
        static std::atomic<bool> shutdownRequested;

        static bool hasTexturePixels(const std::shared_ptr<std::array<TextureData,6>>& data, size_t numFaces);
        static size_t getTextureFaces(std::array<TextureData,6>& data);
        // with the cache mutex held
        static void addFileCopy(const std::string& id, const std::shared_ptr<std::array<TextureData,6>>& data);

        static TextureLoadResult loadTextureInternal(const std::array<std::string, 6>& paths, size_t numFaces, bool fixAlphaBorder, bool heightMap, bool mipmaps, const ResourceLoadToken* token);
        static std::string getTextureDisplayName(const std::string& path);
        static std::string validateTextureFaces(std::array<TextureData,6>& data, size_t numFaces);

    public:
        static std::shared_ptr<std::array<TextureData,6>> get(const std::string& id);
        static std::shared_ptr<std::array<TextureData,6>> get(const std::string& id, std::array<TextureData,6> data);
        // Inserts an already-built face array without copying it (used to hand pre-decoded model
        // textures to the pool). No-op if the id is already cached with pixels.
        static void put(const std::string& id, std::shared_ptr<std::array<TextureData,6>> data);

        // mipmaps: a loading thread makes them too, for a 2D texture
        static TextureLoadResult loadFromFile(const std::string& id, const std::array<std::string, 6>& paths, size_t numFaces, bool fixAlphaBorder = false, bool heightMap = false, bool mipmaps = false);
        static std::map<std::string, TextureFiles> getFiles();
        // given as pixels, not read from a file or a model
        static std::set<std::string> getDataIds();
        // null when the id was not read from files or they fail now
        static std::shared_ptr<std::array<TextureData,6>> reloadFromFile(const std::string& id);
        // Where freed pixels come from again, for a copy drawn after them
        static void setSource(const std::string& id, std::function<std::shared_ptr<std::array<TextureData,6>>()> source);
        static std::shared_ptr<std::array<TextureData,6>> reloadFromSource(const std::string& id);
        // copies take data's size and transparency; true if changed
        static bool updateFileCopies(const std::string& id, const std::shared_ptr<std::array<TextureData,6>>& data);

        static void requestShutdown();
        // re-allows async loads after a recreated view
        static void cancelShutdown();

        static void remove(const std::string& id);
        // a load in flight ends unless asked for again
        static void release(const std::string& id);
        // called each frame
        static void cancelReleased();
        // Drops the entry even while others hold it, so the next load decodes again
        static void invalidate(const std::string& id);
        static void clear();
        // removes only entries no one else references (safe while other scenes are alive)
        static void clearUnused();
    };
}

#endif /* TEXTUREDATAPOOL_H */

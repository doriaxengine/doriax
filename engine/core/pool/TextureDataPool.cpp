// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "TextureDataPool.h"

#include "Engine.h"
#include "Log.h"
#include "thread/ResourceLoadingBudget.h"
#include "thread/ResourceProgress.h"
#include "thread/ThreadPoolManager.h"

#include <algorithm>
#include <filesystem>
#include <vector>

using namespace doriax;

std::map<std::string, TextureFiles> TextureDataPool::files;
std::unordered_map<std::string, std::vector<std::weak_ptr<std::array<TextureData,6>>>> TextureDataPool::fileCopies;
std::unordered_map<std::string, std::function<std::shared_ptr<std::array<TextureData,6>>()>> TextureDataPool::sources;
std::atomic<bool> TextureDataPool::shutdownRequested{false};

texturesdata_t& TextureDataPool::getMap(){
    //To prevent similar problem of static init fiasco but on deinitialization
    //https://isocpp.org/wiki/faq/ctors#static-init-order-on-first-use
    static texturesdata_t* map = new texturesdata_t();
    return *map;
};

pending_texturesdata_t& TextureDataPool::getPendingBuilds(){
    static pending_texturesdata_t* builds = new pending_texturesdata_t();
    return *builds;
}

std::mutex& TextureDataPool::getCacheMutex(){
    static std::mutex* mutex = new std::mutex();
    return *mutex;
}

bool TextureDataPool::hasTexturePixels(const std::shared_ptr<std::array<TextureData,6>>& data, size_t numFaces) {
    if (!data) {
        return false;
    }

    for (size_t f = 0; f < numFaces; f++) {
        TextureData& face = data->at(f);
        if (!face.getData() || face.getSize() == 0) {
            return false;
        }
    }

    return true;
}

size_t TextureDataPool::getTextureFaces(std::array<TextureData,6>& data) {
    for (size_t f = 1; f < 6; f++) {
        if (data.at(f).getData() && data.at(f).getSize() > 0) {
            return 6;
        }
    }

    return 1;
}

std::shared_ptr<std::array<TextureData,6>> TextureDataPool::get(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto& map = getMap();
    auto it = map.find(id);

    if (it != map.end() && it->second){
        return it->second;
    }

    return nullptr;
}

void TextureDataPool::put(const std::string& id, std::shared_ptr<std::array<TextureData,6>> data){
    if (!data){
        return;
    }

    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto& map = getMap();
    auto it = map.find(id);
    if (it != map.end() && it->second && hasTexturePixels(it->second, getTextureFaces(*it->second))){
        return; // already cached with pixels; keep the existing entry
    }

    map[id] = std::move(data);
}

std::shared_ptr<std::array<TextureData,6>> TextureDataPool::get(const std::string& id, std::array<TextureData,6> data){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto& map = getMap();
    auto it = map.find(id);
    std::shared_ptr<std::array<TextureData,6>> shared = (it != map.end()) ? it->second : nullptr;
    size_t numFaces = getTextureFaces(data);

    if (shared && hasTexturePixels(shared, numFaces)){
		return shared;
	}

	shared = std::make_shared<std::array<TextureData,6>>(data);
    map[id] = shared;

	return shared;
}

TextureLoadResult TextureDataPool::loadFromFile(const std::string& id, const std::array<std::string, 6>& paths, size_t numFaces, bool fixAlphaBorder, bool heightMap) {
    TextureLoadResult result;
    result.id = id;

    {
        std::lock_guard<std::mutex> lock(getCacheMutex());
        auto& shared = getMap()[id];
        if (shared && shared.use_count() > 0 && hasTexturePixels(shared, numFaces)) {
            result.state = ResourceLoadState::Finished;
            result.data = shared;
            return result;
        }
    }

    // The pool entry may still exist while other Texture instances hold the old
    // shared_ptr, even after releaseDataAfterLoad freed the pixel buffer. In
    // that case, keep the stale object alive for existing holders but replace
    // the cached map entry with a freshly loaded copy.

    if (Engine::isAsyncLoading()) {
        std::lock_guard<std::mutex> lock(getCacheMutex());

        if (shutdownRequested.load()) {
            throw std::runtime_error("Shutdown requested");
        }

        // Check if already building
        auto& pendingBuilds = getPendingBuilds();
        auto it = pendingBuilds.find(id);
        if (it != pendingBuilds.end()) {
            auto& future = it->second.future;
            it->second.poll();
            if (future.valid() && future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                // Build finished, move to cache
                try {
                    auto& shared = getMap()[id];
                    shared = future.get();
                    pendingBuilds.erase(it);
                    addFileCopy(id, shared);

                    result.state = ResourceLoadState::Finished;
                    result.data = shared;
                    return result;
                } catch (const std::exception& e) {
                    pendingBuilds.erase(it);

                    result.state = ResourceLoadState::Failed;
                    result.errorMessage = e.what();
                    return result;
                }
            } else if (future.valid()) {
                // Still building
                result.state = ResourceLoadState::Loading;
                return result;
            } else {
                // Invalid future, remove it
                pendingBuilds.erase(it);
                result.state = ResourceLoadState::Failed;
                result.errorMessage = "Invalid future";
                return result;
            }
        }

        if (shutdownRequested.load()) {
            throw std::runtime_error("Shutdown requested");
        }

        // Start new async build
        files[id] = {paths, numFaces, fixAlphaBorder, heightMap};
        std::string textureName = getTextureDisplayName(paths[0].empty() ? id : paths[0]);

        auto& load = pendingBuilds[id];
        ResourceProgress::startBuild(load.token->buildId, ResourceType::Texture, textureName);

        load.future = ThreadPoolManager::getInstance().enqueueLoad(load.token,
            [paths, numFaces, fixAlphaBorder, heightMap, token = load.token]() {
                return loadTextureInternal(paths, numFaces, fixAlphaBorder, heightMap, token.get());
            }
        );

    } else {
        // deferred without workers, a few per frame
        if (!ResourceLoadingBudget::canProcess()) {
            result.state = ResourceLoadState::Loading;
            return result;
        }

        try {
            ResourceLoadingBudget::Scope budget;
            auto shared = loadTextureInternal(paths, numFaces, fixAlphaBorder, heightMap, nullptr);
            {
                std::lock_guard<std::mutex> lock(getCacheMutex());
                getMap()[id] = shared;
                files[id] = {paths, numFaces, fixAlphaBorder, heightMap};
                addFileCopy(id, shared);
            }

            result.state = ResourceLoadState::Finished;
            result.data = shared;
            return result;
        } catch (const std::exception& e) {
            result.state = ResourceLoadState::Failed;
            result.errorMessage = e.what();
            return result;
        }
    }

    result.state = ResourceLoadState::Loading;
    return result;
}

std::map<std::string, TextureFiles> TextureDataPool::getFiles() {
    std::lock_guard<std::mutex> lock(getCacheMutex());

    return files;
}

std::shared_ptr<std::array<TextureData,6>> TextureDataPool::reloadFromFile(const std::string& id) {
    TextureFiles source;
    {
        std::lock_guard<std::mutex> lock(getCacheMutex());
        auto it = files.find(id);
        if (it == files.end()) {
            return nullptr;
        }
        source = it->second;
    }

    try {
        return loadTextureInternal(source.paths, source.numFaces, source.fixAlphaBorder, source.heightMap, nullptr);
    } catch (const std::exception&) {
        // logged where it failed
        return nullptr;
    }
}

void TextureDataPool::setSource(const std::string& id, std::function<std::shared_ptr<std::array<TextureData,6>>()> source) {
    std::lock_guard<std::mutex> lock(getCacheMutex());
    sources[id] = std::move(source);
}

std::shared_ptr<std::array<TextureData,6>> TextureDataPool::reloadFromSource(const std::string& id) {
    std::shared_ptr<std::array<TextureData,6>> data = get(id);
    if (data && hasTexturePixels(data, getTextureFaces(*data))) {
        return data; // another copy did it
    }

    std::function<std::shared_ptr<std::array<TextureData,6>>()> source;
    {
        std::lock_guard<std::mutex> lock(getCacheMutex());
        auto it = sources.find(id);
        if (it == sources.end()) {
            return nullptr;
        }
        source = it->second;
    }

    data = source();
    put(id, data);
    return data;
}

void TextureDataPool::addFileCopy(const std::string& id, const std::shared_ptr<std::array<TextureData,6>>& data) {
    auto& copies = fileCopies[id];
    copies.erase(std::remove_if(copies.begin(), copies.end(), [](const auto& copy) { return copy.expired(); }), copies.end());
    copies.push_back(data);
}

bool TextureDataPool::updateFileCopies(const std::string& id, const std::shared_ptr<std::array<TextureData,6>>& data) {
    TextureData& info = data->at(0);
    bool changed = false;
    bool found = false;

    std::lock_guard<std::mutex> lock(getCacheMutex());
    for (const auto& copy : fileCopies[id]) {
        if (std::shared_ptr<std::array<TextureData,6>> held = copy.lock()) {
            TextureData& face = held->at(0);
            changed = changed || face.getOriginalWidth() != info.getOriginalWidth() ||
                face.getOriginalHeight() != info.getOriginalHeight() || face.isTransparent() != info.isTransparent();
            face = info;
            found = true;
        }
    }

    // copies with no data of their own read it here
    auto& shared = getMap()[id];
    if (!shared) {
        shared = data;
        addFileCopy(id, data);
    }

    // nothing to compare with
    return changed || !found;
}

std::shared_ptr<std::array<TextureData,6>> TextureDataPool::loadTextureInternal(const std::array<std::string, 6>& paths, size_t numFaces, bool fixAlphaBorder, bool heightMap, const ResourceLoadToken* token) {
    const uint64_t buildId = token ? token->buildId : 0;

    if (token) {
        // Calculate starting progress based on number of faces
        // Single face: start at 0.5, Multiple faces: start proportionally
        float startProgress = numFaces == 1 ? 0.5f : (1.0f / (numFaces * 2.0f));
        token->step(startProgress);
    }

    auto shared = std::make_shared<std::array<TextureData,6>>();
    std::array<TextureData,6>& data = *shared;
    // frees the pixels even if the load fails or is never used
    for (TextureData& face : data) {
        face.setDataOwned(true);
    }

    bool isSingleFileCube = (!paths[0].empty());
    for (int f = 1; f < 6 && isSingleFileCube; f++){
        if (!paths[f].empty())
            isSingleFileCube = false;
    }

    if (numFaces == 6 && isSingleFileCube) {
        if (!TextureData::loadCubeMapFromSingleFile(paths[0].c_str(), data)){
            if (token) {
                ResourceProgress::failBuild(buildId);
            }
            Log::error("Failed to load cube texture from file: %s", paths[0].c_str());
            throw std::runtime_error("Failed to load cube texture from file: " + paths[0]);
        }

        std::string validationError = validateTextureFaces(data, numFaces);
        if (!validationError.empty()) {
            if (token) {
                ResourceProgress::failBuild(buildId);
            }
            Log::error("%s in cubemap: %s", validationError.c_str(), paths[0].c_str());
            throw std::runtime_error(validationError + " in cubemap: " + paths[0]);
        }

        if (token) {
            token->step(1.0f);
            ResourceProgress::completeBuild(buildId);
        }

        return shared;
    }

    for (size_t f = 0; f < numFaces; f++) {
        if (paths[f].empty()) {
            if (token) {
                ResourceProgress::failBuild(buildId);
            }
            Log::error("Texture is missing texture for face %zu", f);
            throw std::runtime_error("Texture is missing texture for face " + std::to_string(f));
        }

        bool success = heightMap ? data[f].loadHeightMapFromFile(paths[f].c_str())
                                 : data[f].loadTextureFromFile(paths[f].c_str());
        if (!success) {
            if (token) {
                ResourceProgress::failBuild(buildId);
            }
            if (numFaces == 1){
                Log::error("Failed to load texture from file: %s", paths[f].c_str());
                throw std::runtime_error("Failed to load texture from file: " + paths[f]);
            }else{
                Log::error("Failed to load texture face %zu from file: %s", f, paths[f].c_str());
                throw std::runtime_error("Failed to load texture face " + std::to_string(f) + " from file: " + paths[f]);
            }
        }

        if (fixAlphaBorder) {
            data[f].fixAlphaBorder();
        }

        // Apply texture strategy
        if (Engine::getTextureStrategy() == TextureStrategy::RESIZE) {
            data[f].resizePowerOfTwo();
        }

        // Cubemap faces must be square; resize to the larger dimension if needed
        if (numFaces == 6) {
            data[f].resizeToSquare();
        }

        if (token) {
            // Calculate progress with better distribution
            float faceProgress;
            if (numFaces == 1) {
                // For single face: go from 0.5 to 0.95
                faceProgress = 0.5f + (0.45f * (f + 1) / static_cast<float>(numFaces));
            } else {
                // For multiple faces: use more granular progress
                float startProgress = 1.0f / (numFaces * 2.0f);
                float workingRange = 0.9f - startProgress;
                faceProgress = startProgress + (workingRange * (f + 1) / static_cast<float>(numFaces));
            }

            token->step(faceProgress);
        }
    }

    // a cube has one format for its faces
    const bool allHDR = std::all_of(data.begin(), data.begin() + numFaces, [](TextureData& face) { return face.getColorFormat() == ColorFormat::RGB9E5; });
    if (!allHDR) {
        for (size_t f = 0; f < numFaces; f++) {
            data[f].convertHDRToRGBA();
        }
    }

    std::string validationError = validateTextureFaces(data, numFaces);
    if (!validationError.empty()) {
        if (token) {
            ResourceProgress::failBuild(buildId);
        }
        Log::error("%s", validationError.c_str());
        throw std::runtime_error(validationError);
    }

    if (token) {
        token->step(1.0f);  // Completing
        ResourceProgress::completeBuild(buildId);
    }

    return shared;
}

std::string TextureDataPool::getTextureDisplayName(const std::string& path) {
    std::filesystem::path filePath(path);
    return filePath.filename().string();
}

std::string TextureDataPool::validateTextureFaces(std::array<TextureData,6>& data, size_t numFaces) {
    if (numFaces != 6) {
        return "";
    }

    const int expectedWidth = data[0].getWidth();
    const int expectedHeight = data[0].getHeight();
    const int expectedChannels = data[0].getChannels();
    const ColorFormat expectedFormat = data[0].getColorFormat();

    if (expectedWidth <= 0 || expectedHeight <= 0) {
        return "Invalid cubemap face 0: empty texture data";
    }

    if (expectedWidth != expectedHeight) {
        return "Invalid cubemap face 0: cubemap faces must be square, got "
            + std::to_string(expectedWidth) + "x" + std::to_string(expectedHeight);
    }

    for (size_t f = 1; f < numFaces; f++) {
        const int width = data[f].getWidth();
        const int height = data[f].getHeight();

        if (width <= 0 || height <= 0) {
            return "Invalid cubemap face " + std::to_string(f) + ": empty texture data";
        }

        if (width != height) {
            return "Invalid cubemap face " + std::to_string(f)
                + ": cubemap faces must be square, got "
                + std::to_string(width) + "x" + std::to_string(height);
        }

        if (width != expectedWidth || height != expectedHeight) {
            return "Invalid cubemap face " + std::to_string(f)
                + ": all cubemap faces must share the same dimensions, expected "
                + std::to_string(expectedWidth) + "x" + std::to_string(expectedHeight)
                + ", got " + std::to_string(width) + "x" + std::to_string(height);
        }

        if (data[f].getChannels() != expectedChannels || data[f].getColorFormat() != expectedFormat) {
            return "Invalid cubemap face " + std::to_string(f)
                + ": all cubemap faces must share the same pixel format";
        }
    }

    return "";
}

void TextureDataPool::requestShutdown() {
    shutdownRequested = true;
    cancelAllLoads(getPendingBuilds(), getCacheMutex());
}

void TextureDataPool::cancelShutdown() {
    std::lock_guard<std::mutex> lock(getCacheMutex());
    shutdownRequested = false;
}

void TextureDataPool::release(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto& pendingBuilds = getPendingBuilds();
    auto pendingIt = pendingBuilds.find(id);
    if (pendingIt != pendingBuilds.end()) {
        pendingIt->second.release();
    }
}

void TextureDataPool::cancelReleased(){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    cancelReleasedLoads(getPendingBuilds());
}

void TextureDataPool::remove(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    bool removedPending = false;
    auto& pendingBuilds = getPendingBuilds();
    auto pendingIt = pendingBuilds.find(id);
    if (pendingIt != pendingBuilds.end()) {
        pendingIt->second.release();
        removedPending = true;
    }

    auto& map = getMap();
    auto it = map.find(id);
    if (it != map.end()){
        if (!it->second || it->second.use_count() <= 1){
            map.erase(it);
            sources.erase(id);
        }
	}else if (!removedPending){
		if (Engine::isViewLoaded()){
			Log::debug("Trying to destroy a non existent texture data: %s", id.c_str());
		}
	}
}

void TextureDataPool::invalidate(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto& pendingBuilds = getPendingBuilds();
    auto pendingIt = pendingBuilds.find(id);
    if (pendingIt != pendingBuilds.end()) {
        // the files changed, a new load reads them again
        pendingIt->second.cancel();
        pendingBuilds.erase(pendingIt);
    }
    sources.erase(id);
    getMap().erase(id);
}

void TextureDataPool::clear(){
    cancelAllLoads(getPendingBuilds(), getCacheMutex());
	std::lock_guard<std::mutex> lock(getCacheMutex());
	files.clear();
	fileCopies.clear();
	// the sources stay, a recreated view takes the pixels from them
	getMap().clear();
}

void TextureDataPool::clearUnused(){
    cancelAllLoads(getPendingBuilds(), getCacheMutex());

	std::vector<std::string> ids;
	{
		std::lock_guard<std::mutex> lock(getCacheMutex());
		ids.reserve(getMap().size());
		for (const auto& [id, _] : getMap()) {
			ids.push_back(id);
		}
	}
	for (const auto& id : ids) {
		remove(id);
	}
}

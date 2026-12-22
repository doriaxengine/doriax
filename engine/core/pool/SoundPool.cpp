// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SoundPool.h"

#include "Engine.h"
#include "Log.h"
#include "io/Data.h"
#include "thread/ResourceLoadingBudget.h"
#include "thread/ResourceProgress.h"
#include "thread/ThreadPoolManager.h"
#include "util/AudioStream.h"

#include "soloud.h"
#include "soloud_wav.h"
#include "dr_wav.h"

#include <filesystem>
#include <vector>

using namespace doriax;

std::atomic<bool> SoundPool::shutdownRequested{false};

namespace{
    // SoLoud would write past its buffers
    bool hasTooManyChannels(Data& file){
        drwav wav;
        if (!drwav_init_memory(&wav, file.getMemPtr(), file.length(), nullptr)){
            return false;
        }
        const bool tooMany = wav.channels > MAX_CHANNELS;
        drwav_uninit(&wav);
        return tooMany;
    }
}

sounds_t& SoundPool::getMap(){
    //To prevent similar problem of static init fiasco but on deinitialization
    //https://isocpp.org/wiki/faq/ctors#static-init-order-on-first-use
    static sounds_t* map = new sounds_t();
    return *map;
};

pending_sounds_t& SoundPool::getPendingBuilds(){
    static pending_sounds_t* builds = new pending_sounds_t();
    return *builds;
}

std::unordered_set<std::string>& SoundPool::getFailedBuilds(){
    static std::unordered_set<std::string>* builds = new std::unordered_set<std::string>();
    return *builds;
}

std::mutex& SoundPool::getCacheMutex(){
    static std::mutex* mutex = new std::mutex();
    return *mutex;
}

std::string SoundPool::getId(const std::string& filename, bool streaming){
    return streaming ? filename + "|stream" : filename;
}

double SoundPool::getLength(SoLoud::AudioSource& source){
    if (AudioStream* stream = dynamic_cast<AudioStream*>(&source)){
        return stream->getLength();
    }
    if (SoLoud::Wav* wav = dynamic_cast<SoLoud::Wav*>(&source)){
        return wav->getLength();
    }

    return 0;
}

SoundLoadResult SoundPool::loadFromFile(const std::string& id, const std::string& filename, bool streaming){
    auto& shared = getMap()[id];

    SoundLoadResult result;
    result.id = id;

    if (shared){
        result.state = ResourceLoadState::Finished;
        result.data = shared;
        return result;
    }

    {
        std::lock_guard<std::mutex> lock(getCacheMutex());
        if (getFailedBuilds().count(id)) {
            result.state = ResourceLoadState::Failed;
            return result;
        }
    }

    if (Engine::isAsyncLoading()) {
        std::lock_guard<std::mutex> lock(getCacheMutex());

        if (shutdownRequested.load()) {
            throw std::runtime_error("Shutdown requested");
        }

        auto& pendingBuilds = getPendingBuilds();
        auto it = pendingBuilds.find(id);
        if (it != pendingBuilds.end()) {
            auto& future = it->second.future;
            it->second.poll();
            if (future.valid() && future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                try {
                    shared = future.get();
                    pendingBuilds.erase(it);

                    result.state = ResourceLoadState::Finished;
                    result.data = shared;
                    return result;
                } catch (const std::exception& e) {
                    pendingBuilds.erase(it);
                    getFailedBuilds().insert(id);

                    result.state = ResourceLoadState::Failed;
                    result.errorMessage = e.what();
                    return result;
                }
            } else if (future.valid()) {
                result.state = ResourceLoadState::Loading;
                return result;
            } else {
                pendingBuilds.erase(it);
                result.state = ResourceLoadState::Failed;
                result.errorMessage = "Invalid future";
                return result;
            }
        }

        if (shutdownRequested.load()) {
            throw std::runtime_error("Shutdown requested");
        }

        std::string soundName = getSoundDisplayName(filename);

        auto& load = pendingBuilds[id];
        ResourceProgress::startBuild(load.token->buildId, ResourceType::Sound, soundName);

        load.future = ThreadPoolManager::getInstance().enqueueLoad(load.token,
            [filename, streaming, token = load.token]() {
                return loadSoundInternal(filename, streaming, token.get());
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
            shared = loadSoundInternal(filename, streaming, nullptr);

            result.state = ResourceLoadState::Finished;
            result.data = shared;
            return result;
        } catch (const std::exception& e) {
            {
                std::lock_guard<std::mutex> lock(getCacheMutex());
                getFailedBuilds().insert(id);
            }

            result.state = ResourceLoadState::Failed;
            result.errorMessage = e.what();
            return result;
        }
    }

    result.state = ResourceLoadState::Loading;
    return result;
}

void SoundPool::retry(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    getFailedBuilds().erase(id);
}

std::shared_ptr<SoLoud::AudioSource> SoundPool::loadSoundInternal(const std::string& filename, bool streaming, const ResourceLoadToken* token){
    const uint64_t buildId = token ? token->buildId : 0;

    if (token) token->step(0.35f);

    Data filedata;

    if (filedata.open(filename.c_str()) != FileErrors::FILEDATA_OK){
        if (token) {
            ResourceProgress::failBuild(buildId);
        }
        Log::error("Sound file not found: %s", filename.c_str());
        throw std::runtime_error("Sound file not found: " + filename);
    }

    if (token) token->step(0.7f);

    std::shared_ptr<SoLoud::AudioSource> sound;
    SoLoud::result res;
    if (hasTooManyChannels(filedata)){
        res = SoLoud::SOLOUD_ERRORS::FILE_LOAD_FAILED;
    }else if (streaming){
        auto stream = std::make_shared<AudioStream>();
        res = stream->load(filedata.getMemPtr(), filedata.length());
        sound = stream;
    }else{
        auto wav = std::make_shared<SoLoud::Wav>();
        res = wav->loadMem(filedata.getMemPtr(), filedata.length(), false, false);
        sound = wav;
    }
    // an empty one would hang the mixer when it loops
    if (res == SoLoud::SOLOUD_ERRORS::SO_NO_ERROR && getLength(*sound) == 0){
        res = SoLoud::SOLOUD_ERRORS::FILE_LOAD_FAILED;
    }

    if (res == SoLoud::SOLOUD_ERRORS::FILE_LOAD_FAILED){
        if (token) {
            ResourceProgress::failBuild(buildId);
        }
        Log::error("Sound file type of '%s' could not be loaded", filename.c_str());
        throw std::runtime_error("Sound file type of '" + filename + "' could not be loaded");
    }else if (res == SoLoud::SOLOUD_ERRORS::OUT_OF_MEMORY){
        if (token) {
            ResourceProgress::failBuild(buildId);
        }
        Log::error("Out of memory when loading '%s'", filename.c_str());
        throw std::runtime_error("Out of memory when loading '" + filename + "'");
    }else if (res != SoLoud::SOLOUD_ERRORS::SO_NO_ERROR){
        if (token) {
            ResourceProgress::failBuild(buildId);
        }
        Log::error("Error %i when loading '%s'", (int)res, filename.c_str());
        throw std::runtime_error("Error when loading '" + filename + "'");
    }

    sound->setSingleInstance(true);
    sound->setVolume(1.0);

    if (token) {
        token->step(1.0f);
        ResourceProgress::completeBuild(buildId);
    }

    return sound;
}

std::string SoundPool::getSoundDisplayName(const std::string& path){
    std::filesystem::path filePath(path);
    return filePath.filename().string();
}

void SoundPool::requestShutdown(){
    shutdownRequested = true;
    cancelAllLoads(getPendingBuilds(), getCacheMutex());
}

void SoundPool::cancelShutdown(){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    shutdownRequested = false;
}

void SoundPool::release(const std::string& id){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    auto& pendingBuilds = getPendingBuilds();
    auto pendingIt = pendingBuilds.find(id);
    if (pendingIt != pendingBuilds.end()) {
        pendingIt->second.release();
    }
}

void SoundPool::cancelReleased(){
    std::lock_guard<std::mutex> lock(getCacheMutex());
    cancelReleasedLoads(getPendingBuilds());
}

void SoundPool::remove(const std::string& id){
    bool removedPending = false;
    {
        std::lock_guard<std::mutex> lock(getCacheMutex());
        auto& pendingBuilds = getPendingBuilds();
        auto pendingIt = pendingBuilds.find(id);
        if (pendingIt != pendingBuilds.end()) {
            pendingIt->second.release();
            removedPending = true;
        }
        getFailedBuilds().erase(id);
    }

    auto it = getMap().find(id);
    if (it != getMap().end()){
        if (!it->second || it->second.use_count() <= 1){
            getMap().erase(it);
        }
    }else if (!removedPending){
        if (Engine::isViewLoaded()){
            Log::debug("Trying to destroy a non existent sound: %s", id.c_str());
        }
    }
}

void SoundPool::clear(){
    cancelAllLoads(getPendingBuilds(), getCacheMutex());
    {
        std::lock_guard<std::mutex> lock(getCacheMutex());
        getFailedBuilds().clear();
    }
    getMap().clear();
}

void SoundPool::clearUnused(){
    cancelAllLoads(getPendingBuilds(), getCacheMutex());
    {
        std::lock_guard<std::mutex> lock(getCacheMutex());
        getFailedBuilds().clear();
    }

    std::vector<std::string> ids;
    ids.reserve(getMap().size());
    for (const auto& [id, _] : getMap()) {
        ids.push_back(id);
    }
    for (const auto& id : ids) {
        remove(id);
    }
}

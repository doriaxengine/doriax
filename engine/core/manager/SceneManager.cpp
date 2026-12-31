// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SceneManager.h"
#include "BundleManager.h"
#include "Engine.h"
#include "Scene.h"
#include "object/ui/Image.h"
#include "Log.h"
#include "subsystem/RenderSystem.h"
#include "subsystem/AudioSystem.h"
#include "subsystem/UISystem.h"
#include "thread/ResourceLoadingBudget.h"
#include "thread/ResourceProgress.h"

#include <algorithm>
#include <cmath>
#include <utility>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#if defined(DORIAX_LINUX) && defined(__GLIBC__)
#include <malloc.h>
#endif

using namespace doriax;

std::vector<SceneManager::SceneEntry> SceneManager::entries;
uint32_t SceneManager::currentId = 0;
std::optional<uint32_t> SceneManager::pendingId;
std::map<uint32_t, Scene*> SceneManager::scenePtrs;

uint32_t SceneManager::loadingSceneId = 0;
float SceneManager::loadingDelay = 0.0f;
float SceneManager::loadingTimeout = 5.0f;
SceneManager::LoadingState SceneManager::loadingState = SceneManager::LoadingState::None;
bool SceneManager::loadingSceneShown = false;
bool SceneManager::loadingSceneReady = false;
double SceneManager::loadingStateTime = 0.0;
size_t SceneManager::loadingCount = 0;
double SceneManager::loadingWait = 0.0;
float SceneManager::loadingProgress = 0.0f;
int SceneManager::loadingHolds = 0;

std::vector<SceneManager::Preload> SceneManager::preloads;

#ifndef DORIAX_NO_SPLASH
// A factory can replace the entire game stack while the overlay is visible.
// Web exports with an HTML cover don't need a second renderer.
struct SceneManager::SplashScreen {
    struct Visuals {
        Scene scene{Scene::Overlay{}};
        Image background{&scene};
        Image logo{&scene};
        float aspect = 1.0f;
        int width = 0;
        int height = 0;
    };
    // Keep the compressed image while the splash is live. A replacement
    // graphics context needs fresh resources, but the same startup state.
    std::vector<unsigned char> logo;
    Vector3 background;
    std::unique_ptr<Visuals> visuals;

    bool createVisuals() {
        TextureData data;
        data.setDataOwned(true);
        if (!data.loadTextureFromMemory(logo.data(), (unsigned int)logo.size())) return false;
        visuals = std::make_unique<Visuals>();
        visuals->background.setColor(background.x, background.y, background.z);
        visuals->logo.setTexture("doriax://splash", data);
        visuals->aspect = (float)data.getWidth() / data.getHeight();
        return true;
    }

    float duration;
    float fadeIn;
    float fadeOut;
    double start = -1;
    double fading = -1;
    bool covered = false;
    bool started = false;
};

std::unique_ptr<SceneManager::SplashScreen> SceneManager::splash;
bool SceneManager::playView = true;

bool SceneManager::waitingForFirstScene() {
    return splash && !splash->started;
}

void SceneManager::showSplashScreen(std::vector<unsigned char> logo, Vector3 background,
                                    float duration, float fadeIn, float fadeOut) {
#ifndef DORIAX_HEADLESS
    if (logo.empty()) return;
    splash = std::make_unique<SplashScreen>();
    splash->duration = std::max(0.0f, duration);
    splash->fadeIn = std::max(0.0f, fadeIn);
    splash->fadeOut = std::max(0.0f, fadeOut);
#ifdef __EMSCRIPTEN__
    const double elapsed = EM_ASM_DOUBLE({
        const cover = document.getElementById('doriax-splash');
        return cover ? (performance.now() - Number(cover.dataset.start || 0)) / 1000 : -1;
    });
    if (elapsed >= 0) {
        splash->start = Engine::getSystemTime() - elapsed;
        return;
    }
#endif
    splash->logo = std::move(logo);
    splash->background = background;
    if (!splash->createVisuals()) clearSplashScreen();
#endif
}

bool SceneManager::hasSplashScreen() {
    return splash != nullptr;
}

bool SceneManager::isPlayView() {
    return playView;
}

void SceneManager::setPlayView(bool playView) {
    SceneManager::playView = playView;
}

bool SceneManager::splashHoldsUpdates() {
    // a script that holds the load may need its updates to release it
    return splash && loadingState == LoadingState::Loaded && loadingHolds == 0 && splash->fading < 0;
}

void SceneManager::releaseSplashView() {
    if (splash) splash->visuals.reset();
}

void SceneManager::clearSplashScreen() {
#ifdef __EMSCRIPTEN__
    if (splash && splash->logo.empty()) {
        EM_ASM({
            const cover = document.getElementById('doriax-splash');
            if (cover) cover.dismiss();
        });
    }
#endif
    splash.reset();
}

void SceneManager::drawSplashScreen() {
    SplashScreen& screen = *splash;
    const int w = Engine::getCanvasWidth();
    const int h = Engine::getCanvasHeight();
    if (w <= 0 || h <= 0) return;

    const double now = Engine::getSystemTime();
    const float opacity = screen.fading < 0 ? 1.0f :
        std::max(0.0f, 1.0f - (float)(now - screen.fading) / screen.fadeOut);
#ifdef __EMSCRIPTEN__
    if (screen.logo.empty()) {
        screen.covered = now - screen.start >= screen.fadeIn;
        EM_ASM({ document.documentElement.style.setProperty('--doriax-splash-opacity', $0); }, opacity);
        return;
    }
#endif
    if (!screen.visuals && !screen.createVisuals()) {
        clearSplashScreen();
        return;
    }
    auto& view = *screen.visuals;
    if (view.width == 0) {
        view.scene.load();
        if (screen.start < 0) screen.start = now;
    }
    if (view.width != w || view.height != h) {
        view.width = w;
        view.height = h;
        view.scene.updateCameraSize();
        view.background.setSize(w, h);
        const float height = std::min(h * 0.32f, w * 0.60f / view.aspect);
        const int logoW = std::max(1, (int)std::round(height * view.aspect));
        const int logoH = std::max(1, (int)std::round(height));
        view.logo.setSize(logoW, logoH);
        view.logo.setPosition((w - logoW) * 0.5f, (h - logoH) * 0.5f);
    }

    const float intro = screen.fadeIn > 0 ? std::min(1.0f, (float)(now - screen.start) / screen.fadeIn) : 1.0f;
    view.background.setAlpha(opacity);
    view.logo.setAlpha(intro * opacity);
    view.scene.update(0);
    view.scene.draw();

    if (!screen.covered && intro >= 1.0f &&
            (view.scene.getSystem<RenderSystem>()->isAllLoaded() || now - screen.start >= loadingTimeout)) {
        screen.covered = true;
    }
}
#endif

std::vector<uint32_t> SceneManager::buildSceneStackIds(uint32_t id, const std::vector<uint32_t>& sceneIds) {
    std::vector<uint32_t> result;
    result.reserve(sceneIds.size() + 1);

    auto addId = [&result](uint32_t sceneId) {
        if (std::find(result.begin(), result.end(), sceneId) == result.end()) {
            result.push_back(sceneId);
        }
    };

    addId(id);
    for (uint32_t sceneId : sceneIds) {
        addId(sceneId);
    }

    return result;
}

void SceneManager::registerScene(uint32_t id, const std::string& name, std::function<void()> loadFactory) {
    registerScene(id, name, std::move(loadFactory), nullptr, std::vector<uint32_t>{id});
}

void SceneManager::registerScene(uint32_t id, const std::string& name, std::function<void()> loadFactory, const std::vector<uint32_t>& sceneIds) {
    registerScene(id, name, std::move(loadFactory), nullptr, sceneIds);
}

void SceneManager::registerScene(uint32_t id, const std::string& name, std::function<void()> loadFactory, std::initializer_list<uint32_t> sceneIds) {
    registerScene(id, name, std::move(loadFactory), nullptr, std::vector<uint32_t>(sceneIds));
}

void SceneManager::registerScene(uint32_t id, const std::string& name, std::function<void()> loadFactory, std::function<void()> addFactory) {
    registerScene(id, name, std::move(loadFactory), std::move(addFactory), std::vector<uint32_t>{id});
}

void SceneManager::registerScene(uint32_t id, const std::string& name, std::function<void()> loadFactory, std::function<void()> addFactory, const std::vector<uint32_t>& sceneIds, std::function<ResourceList()> resources) {
    std::vector<uint32_t> stackSceneIds = buildSceneStackIds(id, sceneIds);

    // Overwrite if the id already exists
    for (auto& entry : entries) {
        if (entry.id == id) {
            entry.name = name;
            entry.loadFactory = std::move(loadFactory);
            entry.addFactory = std::move(addFactory);
            entry.sceneIds = std::move(stackSceneIds);
            entry.resources = std::move(resources);
            return;
        }
    }
    entries.push_back({id, name, std::move(loadFactory), std::move(addFactory), std::move(stackSceneIds), std::move(resources)});
}

bool SceneManager::loadScene(const std::string& name) {
    for (int i = 0; i < (int)entries.size(); ++i) {
        if (entries[i].name == name) {
            return loadScene(entries[i].id);
        }
    }
    Log::error("SceneManager: scene '%s' not found", name.c_str());
    return false;
}

SceneManager::SceneEntry* SceneManager::findEntry(uint32_t id) {
    for (auto& entry : entries) {
        if (entry.id == id) return &entry;
    }
    return nullptr;
}

void SceneManager::runFactory(uint32_t id) {
    SceneEntry* entry = findEntry(id);
    if (!entry) return;

    // Copied for the same reason as in addChildScene: the factory runs scripts
    std::function<void()> loadFactory = entry->loadFactory;

    std::vector<Scene*> loadingScenes;
    if (loadingSceneShown) {
        loadingScenes = getRunningScenes(loadingSceneId);
    }

    Engine::removeAllScenes();

    // still running, so the factory does not delete them
    for (Scene* scene : loadingScenes) {
        Engine::addSceneLayer(scene);
    }

    currentId = id;
    loadFactory();

    if (loadingSceneShown) {
        raiseLoadingScene();
    }
}

bool SceneManager::loadScene(uint32_t id) {
    if (!findEntry(id)) {
        Log::error("SceneManager: scene id %u not found", id);
        return false;
    }

    // input callbacks run between frames, but still inside the scenes being replaced, and the
    // start scene waits for the first frame when a loading scene can cover it
    const bool coverStart = hasSplashScreen() || (loadingSceneId != 0 && canShowLoadingScene(id));
    if (Engine::isFrameRunning() || Engine::getMainScene() || coverStart) {
        if (pendingId && *pendingId != id) {
            Log::warn("SceneManager: scene %u replaces pending scene %u", id, *pendingId);
        }
        pendingId = id;
        return true;
    }

    startLoading(id);
    return true;
}

bool SceneManager::isLoadPending() {
    return pendingId.has_value();
}

void SceneManager::applyPendingLoad() {
#ifndef DORIAX_NO_SPLASH
    // Present the logo before a synchronous factory can block the first frame.
    if (splash) {
        // The game may set its scene directly. Requests from the first
        // factory or onSceneLoaded wait for the normal loading scene.
        if (!splash->started && splash->covered) {
            splash->started = true;
            if (pendingId) startLoading(*pendingId);
        }
        return;
    }
#endif
    if (!pendingId) return;

    uint32_t id = *pendingId;
    if (loadingState != LoadingState::Covering && canShowLoadingScene(id) && addChildScene(loadingSceneId)) {
        raiseLoadingScene();
        loadingSceneShown = true;
        loadingSceneReady = false;
        loadingState = LoadingState::Covering;
        loadingStateTime = Engine::getSystemTime();
        resetLoadProgress();
        return;
    }

    if (loadingState == LoadingState::Covering) {
        // the switch freezes on the last presented frame, which must show the loading scene
        if (!loadingSceneReady || Engine::getSystemTime() - loadingStateTime < loadingDelay) {
            return;
        }
    }

    startLoading(id);
}

std::vector<Scene*> SceneManager::getRunningScenes(uint32_t id) {
    std::vector<Scene*> scenes;
    SceneEntry* entry = findEntry(id);
    if (!entry) return scenes;

    for (uint32_t sceneId : entry->sceneIds) {
        Scene* scene = getScenePtr(sceneId);
        if (scene && Engine::isSceneRunning(scene)) {
            scenes.push_back(scene);
        }
    }

    return scenes;
}

bool SceneManager::canShowLoadingScene(uint32_t id) {
    SceneEntry* loadingEntry = findEntry(loadingSceneId);
    SceneEntry* entry = findEntry(id);
    if (!loadingEntry || !entry) return false;

    // not for a stack that includes it
    for (uint32_t sceneId : loadingEntry->sceneIds) {
        if (std::find(entry->sceneIds.begin(), entry->sceneIds.end(), sceneId) != entry->sceneIds.end()) {
            return false;
        }
    }

    return true;
}

void SceneManager::raiseLoadingScene() {
    for (Scene* scene : getRunningScenes(loadingSceneId)) {
        if (scene == Engine::getMainScene()) continue;
        Engine::removeScene(scene);
        Engine::addSceneLayer(scene);
    }
}

void SceneManager::startLoading(uint32_t id) {
    pendingId.reset();
    // before the factory, so the scripts it builds see isLoading()
    loadingState = LoadingState::Loading;
    runFactory(id);
    resetLoadProgress();
}

void SceneManager::resetLoadProgress() {
    // no count yet, so the first check starts the clock
    loadingCount = SIZE_MAX;
    loadingWait = 0.0;
    loadingProgress = 0.0f;
}

bool SceneManager::isLoadProgressing(size_t loaded) {
    if (loaded != loadingCount || ResourceProgress::hasActiveBuilds()) {
        loadingCount = loaded;
        loadingWait = 0.0;
    } else {
        // neither loading on this thread nor a hidden page is a wait
        loadingWait += std::max(0.0, Engine::getDeltatime() - ResourceLoadingBudget::getLastUsed());
    }

    return loadingWait < loadingTimeout;
}

void SceneManager::getLoadCount(uint32_t id, size_t& loaded, size_t& total) {
    loaded = 0;
    total = 0;

    auto scenes = getRunningScenes(id);
    // A script can replace the main scene directly without changing currentId.
    if (hasSplashScreen() && id == currentId && loadingState == LoadingState::Loading) {
        Scene* main = Engine::getMainScene();
        if (main && std::find(scenes.begin(), scenes.end(), main) == scenes.end()) {
            scenes.push_back(main);
        }
    }

    for (Scene* scene : scenes) {
        size_t sceneLoaded = 0;
        size_t sceneTotal = 0;
        scene->getSystem<RenderSystem>()->getLoadCount(sceneLoaded, sceneTotal);
        loaded += sceneLoaded;
        total += sceneTotal;

        scene->getSystem<AudioSystem>()->getLoadCount(sceneLoaded, sceneTotal);
        loaded += sceneLoaded;
        total += sceneTotal;

        // not counted above until their files tell their size
        if (scene->getSystem<UISystem>()->hasUnloadedImages()) {
            total++;
        }
    }
}

bool SceneManager::setLoadingScene(const std::string& name) {
    if (name.empty()) {
        loadingSceneId = 0;
        return true;
    }

    uint32_t id = getSceneId(name);
    if (id == 0) {
        Log::error("SceneManager: scene '%s' not found", name.c_str());
        return false;
    }

    return setLoadingScene(id);
}

bool SceneManager::setLoadingScene(uint32_t id) {
    if (id != 0 && !findEntry(id)) {
        Log::error("SceneManager: scene id %u not found", id);
        return false;
    }

    loadingSceneId = id;
    return true;
}

uint32_t SceneManager::getLoadingSceneId() {
    return loadingSceneId;
}

void SceneManager::setLoadingDelay(float seconds) {
    loadingDelay = std::max(0.0f, seconds);
}

float SceneManager::getLoadingDelay() {
    return loadingDelay;
}

void SceneManager::setLoadingTimeout(float seconds) {
    loadingTimeout = std::max(0.0f, seconds);
}

float SceneManager::getLoadingTimeout() {
    return loadingTimeout;
}

bool SceneManager::isLoading() {
    return pendingId.has_value() || loadingState != LoadingState::None;
}

float SceneManager::getLoadingProgress() {
    if (pendingId || loadingState == LoadingState::Covering) return 0.0f;
    if (loadingState == LoadingState::Loading) return loadingProgress;

    return 1.0f;
}

bool SceneManager::holdLoading() {
    if (!isLoading()) return false;

    loadingHolds++;
    return true;
}

void SceneManager::releaseLoading() {
    if (loadingHolds > 0) loadingHolds--;
}

bool SceneManager::isCoveredByLoading(Scene* scene) {
    if (hasSplashScreen()) return true;
    if (!loadingSceneShown) return false;

    std::vector<Scene*> loadingScenes = getRunningScenes(loadingSceneId);
    return std::find(loadingScenes.begin(), loadingScenes.end(), scene) == loadingScenes.end();
}

void SceneManager::setCurrentScene(uint32_t id) {
#ifndef DORIAX_NO_SPLASH
    // Play already has its initial scene.
    if (splash) splash->started = true;
#endif
    pendingId.reset();
    currentId = id;
    loadingState = LoadingState::Loading;
    resetLoadProgress();
}

SceneManager::Preload* SceneManager::findPreload(uint32_t id) {
    for (auto& preload : preloads) {
        if (preload.id == id) return &preload;
    }
    return nullptr;
}

bool SceneManager::preloadScene(const std::string& name) {
    uint32_t id = getSceneId(name);
    if (id == 0) {
        Log::error("SceneManager: scene '%s' not found", name.c_str());
        return false;
    }

    return preloadScene(id);
}

bool SceneManager::preloadScene(uint32_t id) {
    if (!findEntry(id)) {
        Log::error("SceneManager: scene id %u not found", id);
        return false;
    }

    // started at the end of the frame, not inside the calling script
    if (!findPreload(id)) {
        preloads.push_back({id});
    }
    return true;
}

float SceneManager::getPreloadProgress(const std::string& name) {
    return getPreloadProgress(getSceneId(name));
}

float SceneManager::getPreloadProgress(uint32_t id) {
    Preload* preload = findPreload(id);
    return preload ? preload->preloader.getProgress() : 0.0f;
}

void SceneManager::cancelPreload(const std::string& name) {
    cancelPreload(getSceneId(name));
}

void SceneManager::cancelPreload(uint32_t id) {
    for (auto it = preloads.begin(); it != preloads.end(); ++it) {
        if (it->id == id) {
            it->preloader.release();
            preloads.erase(it);
            return;
        }
    }
}

void SceneManager::startPreload(uint32_t id) {
    SceneEntry* entry = findEntry(id);
    if (!entry) return;

    // copied, a resource function can register scenes and add preloads
    std::vector<uint32_t> sceneIds = entry->sceneIds;
    ResourceList pending;

    for (uint32_t sceneId : sceneIds) {
        // a running scene has its files already
        Scene* scene = getScenePtr(sceneId);
        if (scene && Engine::isSceneRunning(scene)) continue;

        SceneEntry* sceneEntry = findEntry(sceneId);
        if (!sceneEntry || !sceneEntry->resources) continue;

        ResourcePreloader::addFiles(pending, sceneEntry->resources());
    }

    if (Preload* preload = findPreload(id)) {
        preload->preloader.start(std::move(pending));
    }
}

void SceneManager::updatePreloads() {
    // by index, a resource function can add a preload
    for (size_t i = 0; i < preloads.size(); i++) {
        if (!preloads[i].preloader.isStarted()) {
            startPreload(preloads[i].id);
        }
        if (!preloads[i].preloader.update()) return;
    }

    BundleManager::updatePreloads();
}

void SceneManager::updateLoading() {
    // An editor tab without the Play stack would appear to have zero resources.
    if (!isPlayView()) return;
    updatePreloads();

    // a splash without a load still has to end
    if (loadingState == LoadingState::None && !hasSplashScreen()) return;

    double now = Engine::getSystemTime();

    if (loadingState == LoadingState::Covering) {
        if (!loadingSceneReady) {
            size_t loaded;
            size_t total;
            getLoadCount(loadingSceneId, loaded, total);
            loadingSceneReady = loaded >= total || !isLoadProgressing(loaded);
        }
        return;
    }

    if (loadingState == LoadingState::Loading) {
        size_t loaded;
        size_t total;
        getLoadCount(currentId, loaded, total);

        // never moves back when the stack creates more to load
        if (total > 0) {
            loadingProgress = std::max(loadingProgress, (float)loaded / (float)total);
        }

        if (loaded < total) {
            if (isLoadProgressing(loaded)) return;
            Log::warn("SceneManager: %zu of %zu resources of '%s' did not load",
                total - loaded, total, getSceneName(currentId).c_str());
        }

        loadingState = LoadingState::Loaded;
        // a handler can hold the load or start another one
        Engine::onSceneLoaded.call();
    }

#ifndef DORIAX_NO_SPLASH
    if (loadingHolds > 0) {
        if (splash) splash->fading = -1;
        return;
    }

    if (splash) {
        if (!splash->covered || now - splash->start < splash->duration) return;
        if (splash->fading < 0) splash->fading = now;
        if (now - splash->fading < splash->fadeOut) return;
        clearSplashScreen();
    }
    if (pendingId || loadingState == LoadingState::None) return;
#else
    if (loadingHolds > 0 || pendingId) return;
#endif

    if (loadingSceneShown) {
        removeChildScene(loadingSceneId);
        loadingSceneShown = false;
    }
    loadingState = LoadingState::None;

    // the new scenes hold their own files now
    cancelPreload(currentId);
#if defined(DORIAX_LINUX) && defined(__GLIBC__)
    // give back the free pages decoders and replaced scenes left in malloc arenas
    malloc_trim(0);
#endif
}

bool SceneManager::addChildScene(uint32_t id) {
    SceneEntry* entry = findEntry(id);
    if (!entry) {
        Log::error("SceneManager: scene id %u not found", id);
        return false;
    }

    // The factory runs scripts, which can register scenes and reallocate entries
    std::vector<uint32_t> sceneIds = entry->sceneIds;
    std::function<void()> addFactory = entry->addFactory;

    // Even when the scenes exist: a registered pointer does not mean the stack is ready to
    // show. The editor keeps the pointers of a stack it switched away from after tearing its
    // scripts down, and only the factory puts them back. Both factories are idempotent.
    if (addFactory) {
        addFactory();
    }

    for (uint32_t sceneId : sceneIds) {
        if (!getScenePtr(sceneId)) {
            Log::error("SceneManager: scene id %u is not loaded", sceneId);
            return false;
        }
    }

    // In stack order, so the root stays below the layers it owns
    for (uint32_t sceneId : sceneIds) {
        Engine::addSceneLayer(getScenePtr(sceneId));
    }

    // a script may add it while the loading scene covers the screen
    if (loadingSceneShown) {
        raiseLoadingScene();
    }

    return true;
}

bool SceneManager::addChildScene(const std::string& name) {
    uint32_t id = getSceneId(name);
    if (id == 0) {
        Log::error("SceneManager: scene '%s' not found", name.c_str());
        return false;
    }

    return addChildScene(id);
}

bool SceneManager::removeChildScene(uint32_t id) {
    for (const auto& entry : entries) {
        if (entry.id != id) {
            continue;
        }

        bool removedScene = false;
        for (auto it = entry.sceneIds.rbegin(); it != entry.sceneIds.rend(); ++it) {
            Scene* scene = getScenePtr(*it);
            if (!scene || scene == Engine::getMainScene() || !Engine::isSceneRunning(scene)) {
                continue;
            }

            Engine::removeScene(scene);
            removedScene = true;
        }

        return removedScene;
    }

    Log::error("SceneManager: scene id %u not found", id);
    return false;
}

bool SceneManager::removeChildScene(const std::string& name) {
    uint32_t id = getSceneId(name);
    if (id == 0) {
        Log::error("SceneManager: scene '%s' not found", name.c_str());
        return false;
    }

    return removeChildScene(id);
}

uint32_t SceneManager::getSceneId(const std::string& name) {
    for (int i = 0; i < (int)entries.size(); ++i) {
        if (entries[i].name == name) return entries[i].id;
    }
    return 0;
}

std::string SceneManager::getSceneName(uint32_t id) {
    for (int i = 0; i < (int)entries.size(); ++i) {
        if (entries[i].id == id) return entries[i].name;
    }
    return "";
}

std::vector<std::string> SceneManager::getSceneNames() {
    std::vector<std::string> names;
    names.reserve(entries.size());
    for (const auto& entry : entries) {
        names.push_back(entry.name);
    }
    return names;
}

int SceneManager::getSceneCount() {
    return (int)entries.size();
}

uint32_t SceneManager::getCurrentSceneId() {
    return currentId;
}

std::string SceneManager::getCurrentSceneName() {
    return getSceneName(currentId);
}

void SceneManager::clearAll() {
#ifndef DORIAX_NO_SPLASH
    clearSplashScreen();
#endif
    entries.clear();
    currentId = 0;
    pendingId.reset();
    scenePtrs.clear();

    loadingSceneId = 0;
    loadingDelay = 0.0f;
    loadingTimeout = 5.0f;
    loadingState = LoadingState::None;
    loadingSceneShown = false;
    loadingHolds = 0;

    for (Preload& preload : preloads) {
        preload.preloader.release();
    }
    preloads.clear();
}

void SceneManager::setScenePtr(uint32_t id, Scene* scene) {
    if (scene) {
        scenePtrs[id] = scene;
    } else {
        scenePtrs.erase(id);
    }
}

Scene* SceneManager::getScenePtr(uint32_t id) {
    auto it = scenePtrs.find(id);
    return (it != scenePtrs.end()) ? it->second : nullptr;
}

uint32_t SceneManager::getScenePtrId(Scene* scene) {
    for (const auto& entry : scenePtrs) {
        if (entry.second == scene) return entry.first;
    }
    return 0;
}

void SceneManager::removeScenePtr(uint32_t id) {
    scenePtrs.erase(id);
}

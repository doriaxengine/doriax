// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Engine.h"
#include "Log.h"
#include "Scene.h"
#include "Input.h"
#include "service/AdMob.h"
#include "service/InAppPurchase.h"
#include "service/WebPortal.h"
#include "service/NativePlugin.h"
#include "render/SystemRender.h"
#ifdef DORIAX_LUA
#include "script/LuaBinding.h"
#endif
#include "manager/SceneManager.h"
#include "networking/Network.h"
#include "subsystem/ActionSystem.h"
#include "subsystem/AudioSystem.h"
#include "subsystem/MeshSystem.h"
#include "subsystem/PhysicsSystem.h"
#include "subsystem/RenderSystem.h"
#include "subsystem/UISystem.h"
#include "component/ButtonComponent.h"
#include "component/UIComponent.h"
#include "component/PanelComponent.h"
#include "component/ScrollbarComponent.h"
#include "component/TextEditComponent.h"
#include "component/TextComponent.h"
#include "component/ScrollViewComponent.h"
#include "component/SoundComponent.h"
#include "component/ActionComponent.h"
#include "pool/TexturePool.h"
#include "pool/SoundPool.h"
#include "pool/TextureDataPool.h"
#include "pool/ShaderPool.h"
#include "pool/FontPool.h"
#include "pool/ModelPool.h"
#include "pool/MeshLodPool.h"
#include "thread/ResourceLoadingBudget.h"
#ifndef NO_THREAD_SUPPORT
    #include "thread/ThreadPoolManager.h"
#endif

#include "sokol_time.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

using namespace doriax;

static constexpr double UI_NAVIGATION_DELAY = 0.4;
static constexpr double UI_NAVIGATION_RATE = 0.1;
static constexpr int UI_KEYBOARD = -1; // submit source that isn't a gamepad

#ifndef DORIAX_NO_SPLASH
// Compare the first observed state to the final state once the game can listen.
static std::map<int, bool> initialGamepads;
static bool pauseSkipped = false; // its resume is skipped too
#endif

// thread_local cannot be a data member of a DLL-exported class (MSVC C2492).
// Keep the TLS counter as file-local storage and expose it via a plain function.
static unsigned int& getAsyncThreadDepthStorage() {
    thread_local unsigned int asyncThreadDepth = 0;
    return asyncThreadDepth;
}

//-----Doriax user config-----
std::vector<Scene*> Engine::scenes;
std::unordered_set<Scene*> Engine::oneTimeScenes;
std::mutex Engine::sceneListMutex;

Scene* Engine::mainScene = NULL;

int Engine::canvasWidth;
int Engine::canvasHeight;

int Engine::preferredCanvasWidth;
int Engine::preferredCanvasHeight;

Rect Engine::viewRect;
Vector2 Engine::integerScaleSize;
Vector2 Engine::integerRenderSize;

Scaling Engine::scalingMode = Scaling::FITWIDTH;
TextureStrategy Engine::textureStrategy = TextureStrategy::NONE;
int Engine::maxAnisotropy = 4;
int Engine::vulkanUploadBudgetMiB = Engine::defaultVulkanUploadBudgetMiB;

bool Engine::callMouseInTouchEvent = false;
bool Engine::callTouchInMouseEvent = false;
static std::set<int> mouseTouches; // the fingers that hold the mouse button
bool Engine::useDegrees = true;
bool Engine::allowEventsOutCanvas = false;
bool Engine::ignoreEventsHandledByUI = true;

bool Engine::uiEventReceived = false;

NavigationDirection Engine::heldNavigation = NavigationDirection::NONE;
double Engine::navigationRepeatTime = 0;
std::unordered_map<int, Engine::StickNavigation> Engine::stickNavigation;
Engine::SubmitSource Engine::submitSource = {false, UI_KEYBOARD, 0};
std::set<std::pair<int, int>> Engine::navigationSources;

uint64_t Engine::lastTime = 0;
uint64_t Engine::lastEditTime = 0;
double Engine::updateTimeCount = 0;
int Engine::fixedStepsLeft = 0;

double Engine::deltatime = 0;
float Engine::framerate = 0;
Engine::FrameStats Engine::frameStats;
Engine::FrameStats Engine::currentFrameStats;

// Upper bound for the delta time exposed to gameplay and the update loop.
// A frame that stalls (scene load, debugger break, alt-tab) is clamped so scripts
// and physics never receive a giant step that teleports objects or triggers the
// spiral of death.
double Engine::maxDeltatime = 0.25;

double Engine::updateTime = 1.0 / 60.0; //60Hz

std::atomic<bool> Engine::viewLoaded = false;
std::atomic<bool> Engine::paused = false;
std::atomic<bool> Engine::asyncLoading = false;
float Engine::resourceLoadingBudget = 0.0f;
bool Engine::frameRunning = false;

CursorType Engine::mouseCursorType = CursorType::ARROW;
MouseMode Engine::mouseMode = MouseMode::NORMAL;

Semaphore Engine::drawSemaphore;

Framebuffer* Engine::framebuffer = nullptr;
Framebuffer Engine::compositeFramebuffer;

//-----Doriax user events-----
FunctionSubscribe<void()> Engine::onViewLoaded;
FunctionSubscribe<void()> Engine::onViewChanged;
FunctionSubscribe<void()> Engine::onViewDestroyed;
FunctionSubscribe<void()> Engine::onDraw;
FunctionSubscribe<void()> Engine::onUpdate;
FunctionSubscribe<void()> Engine::onFixedUpdate;
FunctionSubscribe<void()> Engine::onPostUpdate;
FunctionSubscribe<void()> Engine::onPause;
FunctionSubscribe<void()> Engine::onResume;
FunctionSubscribe<void()> Engine::onShutdown;
FunctionSubscribe<void()> Engine::onSceneLoaded;
FunctionSubscribe<void(int,float,float)> Engine::onTouchStart;
FunctionSubscribe<void(int,float,float)> Engine::onTouchEnd;
FunctionSubscribe<void(int,float,float)> Engine::onTouchMove;
FunctionSubscribe<void(int,float,float)> Engine::onTouchCancel;
FunctionSubscribe<void(int,float,float,int)> Engine::onMouseDown;
FunctionSubscribe<void(int,float,float,int)> Engine::onMouseUp;
FunctionSubscribe<void(float,float,int)> Engine::onMouseScroll;
FunctionSubscribe<void(float,float,int)> Engine::onMouseMove;
FunctionSubscribe<void()> Engine::onMouseEnter;
FunctionSubscribe<void()> Engine::onMouseLeave;
FunctionSubscribe<void(int,bool,int)> Engine::onKeyDown;
FunctionSubscribe<void(int,bool,int)> Engine::onKeyUp;
FunctionSubscribe<void(wchar_t)> Engine::onCharInput;
FunctionSubscribe<void(int)> Engine::onGamepadConnect;
FunctionSubscribe<void(int)> Engine::onGamepadDisconnect;
FunctionSubscribe<void(int,int)> Engine::onGamepadButtonDown;
FunctionSubscribe<void(int,int)> Engine::onGamepadButtonUp;
FunctionSubscribe<void(int,int,float)> Engine::onGamepadAxisMove;
FunctionSubscribe<void(std::string)> Engine::onActionDown;
FunctionSubscribe<void(std::string)> Engine::onActionUp;

FunctionSubscribe<void()>& Engine::getOnInit() {
    // This static variable is guaranteed to be created the first time this function is called
    static FunctionSubscribe<void()> onInit;
    return onInit;
}

FunctionSubscribe<void()>& Engine::getOnPluginsInit() {
    // filled by static initializers, like getOnInit
    static FunctionSubscribe<void()> onPluginsInit;
    return onPluginsInit;
}

void Engine::setScene(Scene* scene){
    if (Engine::isAsyncThread())
        drawSemaphore.acquire();

    {
        std::lock_guard<std::mutex> lock(sceneListMutex);

        if (mainScene){
            scenes.erase(std::remove(scenes.begin(), scenes.end(), mainScene), scenes.end());
        }

        if (scene){
            // a scene already registered as a layer would be updated twice per frame
            scenes.erase(std::remove(scenes.begin(), scenes.end(), scene), scenes.end());

            //main scene is allways first scene
            scenes.insert(scenes.begin(), scene);
        }
        mainScene = scene;
    }

    // includeScene() runs scene->load(), which can re-enter the scene list, so it stays
    // outside sceneListMutex. Same reasoning in addSceneLayer and executeSceneOnce.
    if (scene)
        includeScene(0, scene);

    if (Engine::isAsyncThread())
        drawSemaphore.release();
}

Scene* Engine::getScene(){
    std::lock_guard<std::mutex> lock(sceneListMutex);
    if (scenes.empty()) return nullptr;
    return Engine::scenes[0];
}

std::vector<Scene*> Engine::getScenesSnapshot(){
    std::lock_guard<std::mutex> lock(sceneListMutex);
    return scenes;
}

void Engine::addSceneLayer(Scene* scene){
    if (Engine::isAsyncThread())
        drawSemaphore.acquire();

    size_t index = 0;
    bool linked = false;

    {
        std::lock_guard<std::mutex> lock(sceneListMutex);

        auto it = std::find(scenes.begin(), scenes.end(), scene);
        if (scene && (it == scenes.end())) {
            scenes.push_back(scene);
            index = scenes.size()-1;
            linked = true;
        }
    }

    if (linked)
        includeScene(index, scene);

    if (Engine::isAsyncThread())
        drawSemaphore.release();
}

void Engine::executeSceneOnce(Scene* scene) {
    if (Engine::isAsyncThread())
        drawSemaphore.acquire();

    size_t index = 0;
    bool linked = false;

    {
        std::lock_guard<std::mutex> lock(sceneListMutex);

        if (scene) {
            oneTimeScenes.insert(scene);

            auto it = std::find(scenes.begin(), scenes.end(), scene);
            if (it == scenes.end()) {
                scenes.push_back(scene);
                index = scenes.size()-1;
                linked = true;
            }
        }
    }

    if (linked)
        includeScene(index, scene);

    if (Engine::isAsyncThread())
        drawSemaphore.release();
}

void Engine::removeScene(Scene* scene){
    if (Engine::isAsyncThread())
        drawSemaphore.acquire();

    bool unlinked = false;

    {
        std::lock_guard<std::mutex> lock(sceneListMutex);

        if (scene){
            auto it = std::find(scenes.begin(), scenes.end(), scene);

            if (it != scenes.end()) {
                scenes.erase(it);
                unlinked = true;
            }

            if (mainScene == scene){
                mainScene = NULL;
            }

            // A scene removed explicitly must not remain in the one-shot registry.
            // Callers may destroy it immediately after this function returns.
            oneTimeScenes.erase(scene);
        }
    }

    if (unlinked){
        std::shared_ptr<UISystem> uisystem = scene->getSystem<UISystem>();
        uisystem->resetButtonStates();
        // shown again by the next key or gamepad press, or a setFocus before it comes back
        uisystem->hideFocus();
    }

    if (Engine::isAsyncThread())
        drawSemaphore.release();
}

void Engine::removeAllSceneLayers(bool removeOneTimeScenes){
    if (Engine::isAsyncThread())
        drawSemaphore.acquire();

    {
        std::lock_guard<std::mutex> lock(sceneListMutex);

        scenes.erase(
            std::remove_if(scenes.begin(), scenes.end(),
                [removeOneTimeScenes](Scene* scene) {
                    // Keep main scene
                    if (scene == mainScene)
                        return false;

                    // If removeOneTimeScenes is false, keep scenes in oneTimeScenes
                    if (!removeOneTimeScenes && oneTimeScenes.find(scene) != oneTimeScenes.end())
                        return false;

                    // Remove all other scenes
                    return true;
                }),
            scenes.end()
        );

        if (removeOneTimeScenes){
            // A one-shot dropped from the draw list can never finish loading, so leaving it
            // registered would keep hasScenesToExecuteOnce() true forever.
            for (auto it = oneTimeScenes.begin(); it != oneTimeScenes.end(); ){
                if (*it != mainScene){
                    it = oneTimeScenes.erase(it);
                }else{
                    ++it;
                }
            }
        }
    }

    if (Engine::isAsyncThread())
        drawSemaphore.release();
}

void Engine::removeAllScenes(){
    if (Engine::isAsyncThread())
        drawSemaphore.acquire();

    {
        std::lock_guard<std::mutex> lock(sceneListMutex);

        scenes.clear();
        mainScene = NULL;
        oneTimeScenes.clear();
    }

    if (Engine::isAsyncThread())
        drawSemaphore.release();
}

bool Engine::isSceneRunning(Scene* scene){
    if (!scene) {
        return false;
    }

    std::lock_guard<std::mutex> lock(sceneListMutex);
    auto it = std::find(scenes.begin(), scenes.end(), scene);
    return it != scenes.end();
}

bool Engine::hasScenesToExecuteOnce(){
    std::lock_guard<std::mutex> lock(sceneListMutex);
    return !oneTimeScenes.empty();
}

Scene* Engine::getMainScene(){
    return mainScene;
}

Scene* Engine::getLastScene(){
    std::lock_guard<std::mutex> lock(sceneListMutex);
    if (scenes.empty()) return nullptr;
    return scenes.back();
}

void Engine::pauseGameEvents(bool pause) {
    // Pause ALL subscriptions for game events
    // Don't pause drawing and lifecycle events
    onUpdate.setEnabled(!pause);
    onFixedUpdate.setEnabled(!pause);
    onPostUpdate.setEnabled(!pause);
    onTouchStart.setEnabled(!pause);
    onTouchEnd.setEnabled(!pause);
    onTouchMove.setEnabled(!pause);
    onTouchCancel.setEnabled(!pause);
    onMouseDown.setEnabled(!pause);
    onMouseUp.setEnabled(!pause);
    onMouseMove.setEnabled(!pause);
    onMouseScroll.setEnabled(!pause);
    onKeyDown.setEnabled(!pause);
    onKeyUp.setEnabled(!pause);
    onCharInput.setEnabled(!pause);
    onGamepadButtonDown.setEnabled(!pause);
    onGamepadButtonUp.setEnabled(!pause);
    onGamepadAxisMove.setEnabled(!pause);
    onActionDown.setEnabled(!pause);
    onActionUp.setEnabled(!pause);
}

void Engine::includeScene(size_t index, Scene* scene){
    // a scene that ran before may still hold what its release never reached
    std::shared_ptr<UISystem> uisystem = scene->getSystem<UISystem>();
    uisystem->resetButtonStates();
    uisystem->cancelPointers();

    if (viewLoaded){
        scene->load();
        scene->updateCameraSize();
    }
}

int Engine::getCanvasWidth(){
    return Engine::canvasWidth;
}

int Engine::getCanvasHeight(){
    return Engine::canvasHeight;
}

void Engine::setCanvasSize(int canvasWidth, int canvasHeight){
    Engine::preferredCanvasWidth = canvasWidth;
    Engine::preferredCanvasHeight = canvasHeight;

    if (viewLoaded){
        calculateView();
    }else{
        // Scenes and scripts can start before the view exists; the screen refines this once it loads
        Engine::canvasWidth = canvasWidth;
        Engine::canvasHeight = canvasHeight;
    }
}

int Engine::getPreferredCanvasWidth(){
    return Engine::preferredCanvasWidth;
}

int Engine::getPreferredCanvasHeight(){
    return Engine::preferredCanvasHeight;
}

Rect Engine::getViewRect(){
    return viewRect;
}

Rect Engine::getSafeArea(){
    if (viewRect.getWidth() <= 0 || viewRect.getHeight() <= 0){
        return Rect(0, 0, canvasWidth, canvasHeight);
    }

    const Vector4 insets = System::instance().getSafeInsets();
    const float unitX = canvasWidth / viewRect.getWidth();
    const float unitY = canvasHeight / viewRect.getHeight();
    const float restX = System::instance().getScreenWidth() - viewRect.getX() - viewRect.getWidth();
    const float restY = System::instance().getScreenHeight() - viewRect.getY() - viewRect.getHeight();

    // bars around the view already keep it away, and a crop leaves some of the canvas out
    const float left = std::ceil(std::max(insets.x - viewRect.getX(), 0.0f) * unitX);
    const float top = std::ceil(std::max(insets.y - viewRect.getY(), 0.0f) * unitY);
    const float right = std::ceil(std::max(insets.z - restX, 0.0f) * unitX);
    const float bottom = std::ceil(std::max(insets.w - restY, 0.0f) * unitY);

    return Rect(left, top, std::max(canvasWidth - left - right, 0.0f), std::max(canvasHeight - top - bottom, 0.0f));
}

Vector2 Engine::getIntegerScaleRenderSize(){
    return integerRenderSize;
}

void Engine::setScalingMode(Scaling scalingMode){
    Engine::scalingMode = scalingMode;

    if (viewLoaded){
        calculateView();
    }
}

Scaling Engine::getScalingMode(){
    return scalingMode;
}

void Engine::setTextureStrategy(TextureStrategy textureStrategy){
    // the deprecated FIT is RESIZE
    Engine::textureStrategy = (textureStrategy == TextureStrategy::NONE) ? TextureStrategy::NONE : TextureStrategy::RESIZE;
}

TextureStrategy Engine::getTextureStrategy(){
    return textureStrategy;
}

void Engine::setMaxAnisotropy(int maxAnisotropy){
    Engine::maxAnisotropy = std::clamp(maxAnisotropy, 1, 16);
}

int Engine::getMaxAnisotropy(){
    return maxAnisotropy;
}

void Engine::setVulkanUploadBudgetMiB(int mib){
    if (viewLoaded){
        Log::warn("Set the Vulkan upload budget before graphics initialization");
        return;
    }
    vulkanUploadBudgetMiB = std::clamp(mib, minVulkanUploadBudgetMiB, maxVulkanUploadBudgetMiB);
}

int Engine::getVulkanUploadBudgetMiB(){
    return vulkanUploadBudgetMiB;
}

void Engine::setCallMouseInTouchEvent(bool callMouseInTouchEvent){
    Engine::callMouseInTouchEvent = callMouseInTouchEvent;
}

bool Engine::isCallMouseInTouchEvent(){
    return Engine::callMouseInTouchEvent;
}

void Engine::setCallTouchInMouseEvent(bool callTouchInMouseEvent){
    Engine::callTouchInMouseEvent = callTouchInMouseEvent;
}

bool Engine::isCallTouchInMouseEvent(){
    return Engine::callTouchInMouseEvent;
}

void Engine::setUseDegrees(bool useDegrees){
    Engine::useDegrees = useDegrees;
}

bool Engine::isUseDegrees(){
    return Engine::useDegrees;
}

void Engine::setAllowEventsOutCanvas(bool allowEventsOutCanvas){
    Engine::allowEventsOutCanvas = allowEventsOutCanvas;
}

bool Engine::isAllowEventsOutCanvas(){
    return allowEventsOutCanvas;
}

void Engine::setIgnoreEventsHandledByUI(bool ignoreEventsHandledByUI){
    Engine::ignoreEventsHandledByUI = ignoreEventsHandledByUI;
}

bool Engine::isIgnoreEventsHandledByUI(){
    return ignoreEventsHandledByUI;
}

bool Engine::isUIEventReceived(){
    return uiEventReceived;
}

void Engine::setUpdateTimeMS(unsigned int updateTimeMS){
    if (updateTimeMS == 0){
        Log::warn("Engine::setUpdateTimeMS: zero is invalid, ignoring");
        return;
    }
    Engine::updateTime = updateTimeMS / 1000.0;
}

void Engine::setUpdateTime(float updateTime){
    if (!(updateTime > 0.0f) || std::isnan(updateTime) || std::isinf(updateTime)){
        Log::warn("Engine::setUpdateTime: non-positive or non-finite value (%f) ignored", updateTime);
        return;
    }
    Engine::updateTime = updateTime;
}

float Engine::getUpdateTime(){
    return (float)Engine::updateTime;
}

int Engine::getFixedStepsLeft(){
    return std::max(fixedStepsLeft, 1);
}

bool Engine::isInFixedUpdate(){
    return fixedStepsLeft > 0;
}

double Engine::getInterpolationAlpha(){
    if (updateTime <= 0.0) return 0.0;
    double alpha = updateTimeCount / updateTime;
    if (alpha < 0.0) alpha = 0.0;
    if (alpha > 1.0) alpha = 1.0;
    return alpha;
}

void Engine::setMouseCursor(CursorType type){
    if (viewLoaded){
        System::instance().setMouseCursor(type);
    }
    mouseCursorType = type;
}

CursorType Engine::getMouseCursor(){
    return mouseCursorType;
}

void Engine::setMouseMode(MouseMode mode){
    Engine::mouseMode = mode;
    if (viewLoaded){
        System::instance().setMouseMode(mode);
    }
}

MouseMode Engine::getMouseMode(){
    return mouseMode;
}

void Engine::setMousePosition(float x, float y){
    Input::setMousePosition(x, y);

    if (!viewLoaded)
        return;

    float screenX = viewRect.getX();
    float screenY = viewRect.getY();
    if (canvasWidth != 0)
        screenX += (x / (float)canvasWidth) * viewRect.getWidth();
    if (canvasHeight != 0)
        screenY += (y / (float)canvasHeight) * viewRect.getHeight();

    System::instance().setMousePosition(screenX, screenY);
}

Platform Engine::getPlatform(){
#if defined(WIN32) || defined(_WIN32) || defined(__WIN32__) || defined(__NT__)
    return Platform::Windows;
#elif __APPLE__
    #include <TargetConditionals.h>
    #if TARGET_OS_SIMULATOR
    return Platform::iOS;
    #elif TARGET_OS_IPHONE
    return Platform::iOS;
    #elif TARGET_OS_MAC
    return Platform::MacOS;
    #endif
#elif __ANDROID__
    return Platform::Android;
#elif __EMSCRIPTEN__
    return Platform::Web;
#elif __linux__
    return Platform::Linux;
#endif
}

GraphicBackend Engine::getGraphicBackend(){
// a headless server loads the shaders of an OpenGL export and draws none
#if defined(SOKOL_GLCORE) || defined(DORIAX_HEADLESS)
    return GraphicBackend::GLCORE;
#elif defined(SOKOL_GLES3)
    return GraphicBackend::GLES3;
#elif defined(SOKOL_D3D11)
    return GraphicBackend::D3D11;
#elif defined(SOKOL_METAL)
    return GraphicBackend::METAL;
#elif defined(SOKOL_WGPU)
    return GraphicBackend::WGPU;
#elif defined(SOKOL_VULKAN)
    return GraphicBackend::VULKAN;
#elif defined(DORIAX_APPLE) //Xcode template
    return GraphicBackend::METAL;
#endif
}

bool Engine::isOpenGL(){
    GraphicBackend gbackend = getGraphicBackend();

    if (gbackend == GraphicBackend::GLCORE)
        return true;
    if (gbackend == GraphicBackend::GLES3)
        return true;

    return false;
}

float Engine::getFramerate(){
    return framerate;
}

float Engine::getDeltatime(){
    return deltatime;
}

void Engine::beginFrameStats(){
    frameStats = currentFrameStats;
    frameStats.loadingTime = (float)(ResourceLoadingBudget::getLastUsed() * 1000.0);
    frameStats.longestLoad = (float)(ResourceLoadingBudget::getLastLongest() * 1000.0);
    currentFrameStats = FrameStats();
}

void Engine::addDrawStats(uint32_t instances, uint64_t triangles){
    currentFrameStats.drawCalls++;
    currentFrameStats.instances += instances;
    currentFrameStats.triangles += triangles;
}

const Engine::FrameStats& Engine::getFrameStats(){
    return frameStats;
}

float Engine::getMaxDeltatime(){
    return (float)maxDeltatime;
}

void Engine::setMaxDeltatime(float seconds){
    if (seconds > 0.0f)
        maxDeltatime = seconds;
}

double Engine::getSystemTime(){
    return stm_sec(stm_now());
}

void Engine::setAsyncLoading(bool enable){
    // without threads, loads wait for later frames
    asyncLoading = enable;
}

bool Engine::isAsyncLoading(){
    #ifndef NO_THREAD_SUPPORT
        return asyncLoading;
    #else
        return false;
    #endif
}

bool Engine::isDeferredLoading(){
    return asyncLoading;
}

void Engine::startAsyncThread(){
    #ifndef NO_THREAD_SUPPORT
        getAsyncThreadDepthStorage()++;
    #else
        Log::warn("Threads are not available");
    #endif
}

void Engine::commitThreadQueue(){
    SystemRender::commitQueue();
}

void Engine::endAsyncThread(){
    #ifndef NO_THREAD_SUPPORT
        unsigned int& asyncThreadDepth = getAsyncThreadDepthStorage();
        if (asyncThreadDepth == 0){
            Log::warn("Engine::endAsyncThread called without matching startAsyncThread");
            return;
        }

        asyncThreadDepth--;
        if (asyncThreadDepth == 0){
            commitThreadQueue();
        }
    #endif
}

bool Engine::isAsyncThread(){
    return getAsyncThreadDepthStorage() > 0;
}

bool Engine::isFrameRunning(){
    return frameRunning;
}

bool Engine::isViewLoaded(){
    return viewLoaded;
}

void Engine::setMaxResourceLoadingThreads(size_t maxThreads) {
    #ifndef NO_THREAD_SUPPORT
        ThreadPoolManager::shutdown();
        ThreadPoolManager::initialize(maxThreads);
    #endif
}

size_t Engine::getQueuedResourceCount() {
    #ifndef NO_THREAD_SUPPORT
        return ThreadPoolManager::getInstance().getQueuedLoads();
    #else
        return 0;
    #endif
}

void Engine::setResourceLoadingBudget(float milliseconds){
    resourceLoadingBudget = milliseconds;
}

float Engine::getResourceLoadingBudget(){
    return resourceLoadingBudget;
}

void Engine::setFramebuffer(Framebuffer* framebuffer){
    Engine::framebuffer = framebuffer;
}

Framebuffer* Engine::getFramebuffer(){
    return Engine::framebuffer;
}

bool Engine::canStackOffscreen(){
#if defined(SOKOL_VULKAN)
    const bool stacks = scenes.size() > 1 || SceneManager::getLoadingSceneId() != 0;
    return framebuffer == &compositeFramebuffer || (!framebuffer && stacks);
#else
    return false;
#endif
}

bool Engine::ensureCompositeFramebuffer(){
    const unsigned int width = System::instance().getScreenWidth();
    const unsigned int height = System::instance().getScreenHeight();
    if (width == 0 || height == 0)
        return false;

    if (compositeFramebuffer.isCreated() && compositeFramebuffer.getWidth() == width
            && compositeFramebuffer.getHeight() == height)
        return true;

    compositeFramebuffer.destroy();
    compositeFramebuffer.setWidth(width);
    compositeFramebuffer.setHeight(height);
    compositeFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    compositeFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    compositeFramebuffer.create();

    return compositeFramebuffer.isCreated();
}

void Engine::beginCompositeFramebuffer(){
// each scene opens its own swapchain pass and the sokol Vulkan backend takes only one
// per commit, so stacked scenes draw offscreen and are presented once. The other
// backends draw them straight to the swapchain (re-check when sokol_gfx is updated)
#if defined(SOKOL_VULKAN)
    if (framebuffer || scenes.size() + (SceneManager::hasSplashScreen() && SceneManager::isPlayView()) <= 1)
        return;

    if (ensureCompositeFramebuffer())
        framebuffer = &compositeFramebuffer;
#endif
}

void Engine::endCompositeFramebuffer(){
    if (framebuffer != &compositeFramebuffer)
        return;

    framebuffer = nullptr;

    // the loading scene covers the start as a layer, before there is a main scene
    Scene* scene = mainScene;
    if (!scene){
        std::lock_guard<std::mutex> lock(sceneListMutex);
        scene = scenes.empty() ? nullptr : scenes.front();
    }
    if (scene)
        scene->getSystem<RenderSystem>()->presentFramebufferToSwapchain(&compositeFramebuffer);
}

void Engine::clearPools(){
    TexturePool::clear();
    SoundPool::clear();
    TextureDataPool::clear();
    ShaderPool::clear();
    FontPool::clear();
    ModelPool::clear();
    MeshLodPool::clear();
}

void Engine::clearUnusedPools(){
    TexturePool::clearUnused();
    SoundPool::clearUnused();
    TextureDataPool::clearUnused();
    ShaderPool::clearUnused();
    FontPool::clearUnused();
    ModelPool::clearUnused();
    MeshLodPool::clearUnused();
}

void Engine::removeSubscriptionsByTag(const std::string& substring) {
    onUpdate.removeByTagSubstring(substring);
    onFixedUpdate.removeByTagSubstring(substring);
    onPostUpdate.removeByTagSubstring(substring);

    onTouchStart.removeByTagSubstring(substring);
    onTouchEnd.removeByTagSubstring(substring);
    onTouchMove.removeByTagSubstring(substring);
    onTouchCancel.removeByTagSubstring(substring);

    onMouseDown.removeByTagSubstring(substring);
    onMouseUp.removeByTagSubstring(substring);
    onMouseScroll.removeByTagSubstring(substring);
    onMouseMove.removeByTagSubstring(substring);
    onMouseEnter.removeByTagSubstring(substring);
    onMouseLeave.removeByTagSubstring(substring);

    onKeyDown.removeByTagSubstring(substring);
    onKeyUp.removeByTagSubstring(substring);
    onCharInput.removeByTagSubstring(substring);

    onGamepadConnect.removeByTagSubstring(substring);
    onGamepadDisconnect.removeByTagSubstring(substring);
    onGamepadButtonDown.removeByTagSubstring(substring);
    onGamepadButtonUp.removeByTagSubstring(substring);
    onGamepadAxisMove.removeByTagSubstring(substring);

    onActionDown.removeByTagSubstring(substring);
    onActionUp.removeByTagSubstring(substring);

    onViewLoaded.removeByTagSubstring(substring);
    onViewChanged.removeByTagSubstring(substring);
    onViewDestroyed.removeByTagSubstring(substring);
    onDraw.removeByTagSubstring(substring);
    onPause.removeByTagSubstring(substring);
    onResume.removeByTagSubstring(substring);
    onShutdown.removeByTagSubstring(substring);
    onSceneLoaded.removeByTagSubstring(substring);

    AdMob::removeSubscriptionsByTag(substring);
    InAppPurchase::removeSubscriptionsByTag(substring);
    WebPortal::removeSubscriptionsByTag(substring);
    NativePlugin::removeSubscriptionsByTag(substring);
    Network::removeSubscriptionsByTag(substring);
}

void Engine::clearAllSubscriptions(bool includeLifecycle) {
    // Gameplay/input/update events
    onUpdate.clear();
    onFixedUpdate.clear();
    onPostUpdate.clear();
    onSceneLoaded.clear();

    onTouchStart.clear();
    onTouchEnd.clear();
    onTouchMove.clear();
    onTouchCancel.clear();

    onMouseDown.clear();
    onMouseUp.clear();
    onMouseScroll.clear();
    onMouseMove.clear();
    onMouseEnter.clear();
    onMouseLeave.clear();

    onKeyDown.clear();
    onKeyUp.clear();
    onCharInput.clear();

    onGamepadConnect.clear();
    onGamepadDisconnect.clear();
    onGamepadButtonDown.clear();
    onGamepadButtonUp.clear();
    onGamepadAxisMove.clear();

    onActionDown.clear();
    onActionUp.clear();

    AdMob::clearSubscriptions();
    InAppPurchase::clearSubscriptions();
    WebPortal::clearSubscriptions();
    NativePlugin::clearSubscriptions();
    Network::clearSubscriptions();

    if (includeLifecycle) {
        onViewLoaded.clear();
        onViewChanged.clear();
        onViewDestroyed.clear();
        onDraw.clear();
        onPause.clear();
        onResume.clear();
        onShutdown.clear();

        // the project stopped, its connections end with it
        Network::reset();
    }
}

// A script can leave callbacks on components (button.onPress.add(...)) that outlive it, and the
// code behind them goes away with the project library or the Lua state
void Engine::clearComponentSubscriptions(Scene* scene) {
    if (!scene)
        return;

    auto buttons = scene->getComponentArray<ButtonComponent>();
    for (size_t i = 0; i < buttons->size(); i++) {
        ButtonComponent& button = buttons->getComponentFromIndex(i);
        button.onPress.clear();
        button.onRelease.clear();
    }

    auto uis = scene->getComponentArray<UIComponent>();
    for (size_t i = 0; i < uis->size(); i++) {
        UIComponent& ui = uis->getComponentFromIndex(i);
        ui.onGetFocus.clear();
        ui.onLostFocus.clear();
        ui.onPointerEnter.clear();
        ui.onPointerLeave.clear();
        ui.onPointerMove.clear();
        ui.onPointerDown.clear();
        ui.onPointerUp.clear();
        ui.onClick.clear();
        ui.onDoubleClick.clear();
        ui.onDragStart.clear();
        ui.onDrag.clear();
        ui.onDragEnd.clear();
    }

    auto panels = scene->getComponentArray<PanelComponent>();
    for (size_t i = 0; i < panels->size(); i++) {
        PanelComponent& panel = panels->getComponentFromIndex(i);
        panel.onMove.clear();
        panel.onResize.clear();
    }

    auto scrollbars = scene->getComponentArray<ScrollbarComponent>();
    for (size_t i = 0; i < scrollbars->size(); i++) {
        scrollbars->getComponentFromIndex(i).onChange.clear();
    }

    auto textEdits = scene->getComponentArray<TextEditComponent>();
    for (size_t i = 0; i < textEdits->size(); i++) {
        TextEditComponent& textEdit = textEdits->getComponentFromIndex(i);
        textEdit.onChange.clear();
        textEdit.onSubmit.clear();
    }

    auto texts = scene->getComponentArray<TextComponent>();
    for (size_t i = 0; i < texts->size(); i++) {
        TextComponent& text = texts->getComponentFromIndex(i);
        text.onLinkClick.clear();
        text.onLinkEnter.clear();
        text.onLinkLeave.clear();
        text.onHintEnter.clear();
        text.onHintLeave.clear();
    }

    auto views = scene->getComponentArray<ScrollViewComponent>();
    for (size_t i = 0; i < views->size(); i++) {
        views->getComponentFromIndex(i).onScroll.clear();
    }

    auto sounds = scene->getComponentArray<SoundComponent>();
    for (size_t i = 0; i < sounds->size(); i++) {
        SoundComponent& sound = sounds->getComponentFromIndex(i);
        sound.onStart.clear();
        sound.onPause.clear();
        sound.onStop.clear();
    }

    auto actions = scene->getComponentArray<ActionComponent>();
    for (size_t i = 0; i < actions->size(); i++) {
        ActionComponent& action = actions->getComponentFromIndex(i);
        action.onStart.clear();
        action.onPause.clear();
        action.onStop.clear();
        action.onStep.clear();
    }

    scene->getSystem<PhysicsSystem>()->clearSubscriptions();
    scene->getSystem<ActionSystem>()->onPostAnimation.clear();
}

void Engine::calculateCanvas(){
    Engine::canvasWidth = preferredCanvasWidth;
    Engine::canvasHeight = preferredCanvasHeight;

    int screenWidth = System::instance().getScreenWidth();
    int screenHeight = System::instance().getScreenHeight();
    // a pixel-art scene's image is what the canvas follows
    int scale = 0;
    int width = 0;
    int height = 0;
    Vector2 fitSize((float)screenWidth, (float)screenHeight);
    if (fitIntegerScale(screenWidth, screenHeight, scale, width, height)){
        screenWidth = scale * width;
        screenHeight = scale * height;
        fitSize = integerScaleSize * (float)scale;
    }

    //When canvas size is changed
    if (screenWidth != 0 && screenHeight != 0){
        if (scalingMode == Scaling::FITWIDTH){
            Engine::canvasWidth = preferredCanvasWidth;
            Engine::canvasHeight = screenHeight * preferredCanvasWidth / screenWidth;
        }
        if (scalingMode == Scaling::FITHEIGHT){
            Engine::canvasHeight = preferredCanvasHeight;
            Engine::canvasWidth = screenWidth * preferredCanvasHeight / screenHeight;
        }
        if (scalingMode == Scaling::EXPAND){
            // the whole canvas fits, and what is left shows more
            const float unit = std::max(preferredCanvasWidth / fitSize.x, preferredCanvasHeight / fitSize.y);
            Engine::canvasWidth = (int)std::round(screenWidth * unit);
            Engine::canvasHeight = (int)std::round(screenHeight * unit);
        }
        if (scalingMode == Scaling::NATIVE){
            Engine::canvasHeight = screenHeight;
            Engine::canvasWidth = screenWidth;
        }
    }
}

void Engine::systemInit(int argc, char* argv[], System* system){
    #ifndef NO_THREAD_SUPPORT
        size_t maxThreads = std::max(1u, std::thread::hardware_concurrency() - 1);
        ThreadPoolManager::initialize(maxThreads);
    #endif

    System::setSystemInstance(system);

    Engine::setCanvasSize(1000,480);

    lastTime = 0;
    lastEditTime = 0;
    updateTimeCount = 0;
    viewLoaded = false;
    paused = false;

    drawSemaphore.release();

    stm_setup();
    
    std::vector<std::string> args(argv, argv + argc);
    System::instance().args = args;

#ifdef DORIAX_LUA
    LuaBinding::createLuaState();
#endif

    // so main.lua and init() find the plugins
    getOnPluginsInit().call();

#if defined(DORIAX_LUA) && !defined(NO_LUA_INIT)
    LuaBinding::init();
#endif
    #ifndef NO_CPP_INIT
    getOnInit().call();
    #endif
}

void Engine::systemViewLoaded(){
    SystemRender::setup();

    if (mouseCursorType != CursorType::ARROW){
        System::instance().setMouseCursor(mouseCursorType);
    }
    if (mouseMode != MouseMode::NORMAL){
        System::instance().setMouseMode(mouseMode);
    }

    getAsyncThreadDepthStorage() = 0;

    // systemViewDestroyed stopped async loads; a recreated view needs them again
    SoundPool::cancelShutdown();
    TextureDataPool::cancelShutdown();

    viewLoaded = true;
    if (SceneManager::isPlayView() && !SceneManager::waitingForFirstScene()) onViewLoaded.call();

    if (framebuffer){
        framebuffer->create();
    }
    
    for (Scene* scene : getScenesSnapshot()){
        scene->load();
    }
}

// the canvas, the view rect and the cameras, without a callback
void Engine::calculateView(){
    calculateCanvas();

    int screenWidth = System::instance().getScreenWidth();
    int screenHeight = System::instance().getScreenHeight();
    
    int viewX = 0;
    int viewY = 0;
    int viewWidth = screenWidth;
    int viewHeight = screenHeight;
    
    float screenAspect = (float)screenWidth / (float)screenHeight;
    float canvasAspect = (float)Engine::getPreferredCanvasWidth() / (float)Engine::getPreferredCanvasHeight();
    // a minimized window or an empty canvas has no shape to fit
    const bool hasShape = screenWidth > 0 && screenHeight > 0 && preferredCanvasWidth > 0 && preferredCanvasHeight > 0;
    
    //When canvas size is not changed
    if (hasShape && Engine::getScalingMode() == Scaling::LETTERBOX){
        if (screenAspect < canvasAspect){
            float aspect = (float)screenWidth / (float)Engine::getPreferredCanvasWidth();
            int newHeight = (int)((float)Engine::getPreferredCanvasHeight() * aspect);
            int dif = screenHeight - newHeight;
            viewY = (dif/2);
            viewHeight = screenHeight-(viewY*2); //diff could be odd, for this use view*2
        }else{
            float aspect = (float)screenHeight / (float)Engine::getPreferredCanvasHeight();
            int newWidth = (int)((float)Engine::getPreferredCanvasWidth() * aspect);
            int dif = screenWidth - newWidth;
            viewX = (dif/2);
            viewWidth = screenWidth-(viewX*2);
        }
    }
    
    if (hasShape && Engine::getScalingMode() == Scaling::CROP){
        if (screenAspect > canvasAspect){
            float aspect = (float)screenWidth / (float)Engine::getPreferredCanvasWidth();
            int newHeight = (int)((float)Engine::getPreferredCanvasHeight() * aspect);
            int dif = screenHeight - newHeight;
            viewY = (dif/2);
            viewHeight = screenHeight-(viewY*2);
        }else{
            float aspect = (float)screenHeight / (float)Engine::getPreferredCanvasHeight();
            int newWidth = (int)((float)Engine::getPreferredCanvasWidth() * aspect);
            int dif = screenWidth - newWidth;
            viewX = (dif/2);
            viewWidth = screenWidth-(viewX*2);
        }
    }
    
    // S_SCALING_STRETCH do not need nothing

    // a pixel-art resolution by a whole number, shaped by the mode
    int scale = 0;
    int width = 0;
    int height = 0;
    integerRenderSize = Vector2(0, 0);
    if (fitIntegerScale(screenWidth, screenHeight, scale, width, height)){
        integerRenderSize = Vector2((float)width, (float)height);
        viewWidth = scale * width;
        viewHeight = scale * height;
        viewX = (screenWidth - viewWidth) / 2;
        viewY = (screenHeight - viewHeight) / 2;
    }

    viewRect.setRect(viewX, viewY, viewWidth, viewHeight);

    updateCameraSizes();
}

void Engine::systemViewChanged(){
    integerScaleSize = getIntegerScaleSize();
    calculateView();

    if (framebuffer){
        const int screenWidth = System::instance().getScreenWidth();
        const int screenHeight = System::instance().getScreenHeight();
        const unsigned int fbWidth = static_cast<unsigned int>(std::max(screenWidth, 0));
        const unsigned int fbHeight = static_cast<unsigned int>(std::max(screenHeight, 0));
        const bool sizeChanged = framebuffer->getWidth() != fbWidth
            || framebuffer->getHeight() != fbHeight;
        framebuffer->setWidth(fbWidth);
        framebuffer->setHeight(fbHeight);

        // Create on first use as well as on resize so the editor viewport
        // is not left at the default 512x512.
        if (fbWidth > 0 && fbHeight > 0 && (sizeChanged || !framebuffer->isCreated())){
            if (framebuffer->isCreated()){
                framebuffer->destroy();
            }
            framebuffer->create();
        }
    }

    if (SceneManager::isPlayView() && !SceneManager::waitingForFirstScene()) onViewChanged.call();
}

Vector2 Engine::getIntegerScaleSize(){
    if (!mainScene || !mainScene->isFixedResolutionEnabled() || !mainScene->isFixedResolutionIntegerScale() ||
            mainScene->getFixedResolutionScale() > 0 || mainScene->getSystem<RenderSystem>()->isDisableFixedResolution())
        return Vector2(0, 0);
    // a camera drawing into a texture has no fixed resolution
    const CameraComponent* camera = mainScene->findComponent<CameraComponent>(mainScene->getRenderCamera());
    if (!camera || camera->renderToTexture)
        return Vector2(0, 0);

    return Vector2((float)mainScene->getFixedResolutionWidth(), (float)mainScene->getFixedResolutionHeight());
}

// fit modes fill their free side, expand fills both, crop covers, the others add bars
bool Engine::fitIntegerScale(int screenWidth, int screenHeight, int& scale, int& width, int& height){
    width = (int)integerScaleSize.x;
    height = (int)integerScaleSize.y;
    if (screenWidth <= 0 || screenHeight <= 0 || width <= 0 || height <= 0)
        return false;

    if (scalingMode == Scaling::FITWIDTH){
        scale = screenWidth / width;
        height = (scale >= 1) ? screenHeight / scale : 0;
    }else if (scalingMode == Scaling::FITHEIGHT){
        scale = screenHeight / height;
        width = (scale >= 1) ? screenWidth / scale : 0;
    }else if (scalingMode == Scaling::CROP){
        scale = std::max((screenWidth + width - 1) / width, (screenHeight + height - 1) / height);
    }else{
        scale = std::min(screenWidth / width, screenHeight / height);
        if (scalingMode == Scaling::EXPAND && scale >= 1){
            width = screenWidth / scale;
            height = screenHeight / scale;
        }
    }

    return scale >= 1 && width > 0 && height > 0;
}

void Engine::updateCameraSizes(){
    for (Scene* scene : getScenesSnapshot()){
        scene->updateCameraSize();
    }
}

void Engine::systemDraw(){
    runFrame(true);
}

void Engine::systemUpdate(){
    runFrame(false);
}

void Engine::runFrame(bool draw){
    const int MAX_UPDATES_PER_FRAME = 100;

    //Deltatime in seconds
    // other editor tabs have their own, or they would take time from Play
    double rawDelta = stm_sec(stm_laptime(SceneManager::isPlayView() ? &lastTime : &lastEditTime));
    framerate = (rawDelta > 0.0) ? (float)(1.0 / rawDelta) : 0.0f;

    // Cap the delta exposed to gameplay (Engine::getDeltatime) and the update loop.
    // Anything bigger than maxDeltatime gets clamped; the simulation effectively
    // skips the lost time instead of teleporting objects on a stalled frame.
    deltatime = (rawDelta > maxDeltatime) ? maxDeltatime : rawDelta;

    drawSemaphore.acquire();

    // async uploads of the last frame, while the scenes that queued them still exist
    SystemRender::executeQueue();
    ResourceLoadingBudget::beginFrame();
    TextureDataPool::cancelReleased();
    SoundPool::cancelReleased();
    MeshSystem::cancelReleasedModelLoads();

    frameRunning = true;

    // The editor may render several tabs in one frame. Only Play owns game
    // events and the loading state. Other tabs still update their own scenes.
    const bool playView = SceneManager::isPlayView();
    const bool starting = SceneManager::waitingForFirstScene();
#ifndef DORIAX_NO_SPLASH
    auto drawSplash = [playView] {
        if (playView && SceneManager::hasSplashScreen()){
            // Cover even the bars of a letterboxed game, in screen pixels.
            const Rect gameRect = viewRect;
            const int gameWidth = canvasWidth, gameHeight = canvasHeight;
            canvasWidth = System::instance().getScreenWidth();
            canvasHeight = System::instance().getScreenHeight();
            viewRect.setRect(0, 0, canvasWidth, canvasHeight);
            SceneManager::drawSplashScreen();
            viewRect = gameRect;
            canvasWidth = gameWidth;
            canvasHeight = gameHeight;
        }
    };

    // Until the factory runs there is no game scene for callbacks to access.
    // Keep presenting the cover, then deliver the deferred view events once.
    if (starting && playView) {
        SceneManager::applyPendingLoad();
        if (SceneManager::waitingForFirstScene()) {
            if (draw) {
                beginFrameStats();
                drawSplash();
            }
            SystemRender::commit();
            frameRunning = false;
            drawSemaphore.release();
            return;
        }
        if (viewLoaded) {
            onViewLoaded.call();
            systemViewChanged();
        }
    }
#endif

    if (playView) {
        NativePlugin::updatePlugins();

        // ad, purchase and plugin events the platform sent since the last frame
        AdMob::dispatchEvents();
        InAppPurchase::dispatchEvents();
        WebPortal::dispatchEvents();
        NativePlugin::dispatchEvents();

        // what the peers sent since the last frame
        Network::update();

        // the actions changed by a handler, or while the events were paused
        Input::tellActions();

        // a transition requested during the last frame; one requested by its factory waits again
        if (!starting) SceneManager::applyPendingLoad();

#ifndef DORIAX_NO_SPLASH
        if (!initialGamepads.empty()){
            for (const auto& [gamepad, wasConnected] : std::exchange(initialGamepads, {})){
                const bool connected = Input::isGamepadConnected(gamepad);
                if (connected == wasConnected) continue;
                if (connected) onGamepadConnect.call(gamepad);
                else onGamepadDisconnect.call(gamepad);
            }
        }
#endif
    }

    // the main scene changed what its view fits to
    if (viewLoaded && getIntegerScaleSize() != integerScaleSize){
        systemViewChanged();
    }

    // before the update, which bakes the PIP_RTT pipelines from the target in use
    if (draw)
        beginCompositeFramebuffer();

    // avoid increment updateTimeCount after resume
    if (!playView && !paused) {
        for (Scene* scene : scenes) scene->update(deltatime);
    } else if (!paused && !SceneManager::splashHoldsUpdates()) {
        // a duplicated scene advances its systems more than once per frame
        static bool warnedDuplicatedScene = false;
        if (!warnedDuplicatedScene) {
            for (size_t i = 0; i < scenes.size() && !warnedDuplicatedScene; i++) {
                for (size_t j = i + 1; j < scenes.size(); j++) {
                    if (scenes[i] == scenes[j]) {
                        Log::warn("Scene %p is registered more than once - it will run faster than real time", (void*)scenes[i]);
                        warnedDuplicatedScene = true;
                        break;
                    }
                }
            }
        }

        double frameDelta = deltatime;

        // 1) Fixed-timestep phase (deterministic). Runs zero or more times per frame.
        //    Used for physics, networking, and any subsystem overriding fixedUpdate().
        if (updateTime > 0.0) {
            updateTimeCount += frameDelta;

            for (int i = 0; i < scenes.size(); i++) {
                scenes[i]->getSystem<PhysicsSystem>()->resolveMovedTransforms();
            }

            int fixedLoops = 0;
            while (updateTimeCount >= updateTime && fixedLoops < MAX_UPDATES_PER_FRAME) {
                // counted like this loop, so its last step sees 1
                fixedStepsLeft = 0;
                for (double remaining = updateTimeCount; remaining >= updateTime && fixedLoops + fixedStepsLeft < MAX_UPDATES_PER_FRAME; remaining -= updateTime) {
                    fixedStepsLeft++;
                }

                Engine::onFixedUpdate.call();
                for (int i = 0; i < scenes.size(); i++) {
                    scenes[i]->fixedUpdate(updateTime);
                }
                // the next step starts as one in a frame of its own
                for (int i = 0; fixedStepsLeft > 1 && i < scenes.size(); i++) {
                    scenes[i]->getSystem<PhysicsSystem>()->settlePlacedBodies(1.0);
                    scenes[i]->getSystem<PhysicsSystem>()->resolveMovedTransforms(true);
                }
                updateTimeCount -= updateTime;
                fixedLoops++;
            }

            fixedStepsLeft = 0;

            if (fixedLoops >= MAX_UPDATES_PER_FRAME) {
                Log::warn("Dropping fixed-update steps - more than %i per frame", MAX_UPDATES_PER_FRAME);
                // Discard remaining backlog so we don't fall further behind next frame.
                updateTimeCount = 0.0;
            }

            double alpha = getInterpolationAlpha();
            for (int i = 0; i < scenes.size(); i++) {
                scenes[i]->getSystem<PhysicsSystem>()->interpolate(alpha);
                scenes[i]->getSystem<PhysicsSystem>()->settlePlacedBodies(alpha);
            }
        }

        // 2) Variable-timestep phase. Runs exactly once per frame with the real frame delta.
        //    Used for animation, input, UI, and any subsystem overriding update().
        repeatNavigation(frameDelta);
        Engine::onUpdate.call();
        for (int i = 0; i < scenes.size(); i++) {
            scenes[i]->updateBeforePostUpdate(frameDelta);
        }
        // what it moves is drawn in this frame
        if (Engine::onPostUpdate.isEnabled() && !Engine::onPostUpdate.empty()) {
            // the poses and camera views it reads are this frame's
            for (int i = 0; i < scenes.size(); i++) {
                std::shared_ptr<RenderSystem> render = scenes[i]->getSystem<RenderSystem>();
                if (!render->isPaused()) {
                    render->updateTransforms();
                    render->updateCameras();
                }
            }
            Engine::onPostUpdate.call();
        }
        for (int i = 0; i < scenes.size(); i++) {
            scenes[i]->updateAfterPostUpdate(frameDelta);
        }
    }

    // RPCs of this frame leave now, not with the next one
    if (playView) Network::flush();

    if (draw){
        if (playView) Engine::onDraw.call();

        // again for a scene stack loaded during the update
        beginCompositeFramebuffer();

        beginFrameStats();
        for (int i = 0; i < scenes.size(); i++){
            scenes[i]->draw();
        }

#ifndef DORIAX_NO_SPLASH
        drawSplash();
#endif
        endCompositeFramebuffer();
    }else{
        // draw() moves the waves; this frame has no draw
        for (int i = 0; i < scenes.size(); i++){
            scenes[i]->getSystem<RenderSystem>()->advanceWaters();
        }
    }

    SystemRender::commit();

    if (draw){
        std::lock_guard<std::mutex> lock(sceneListMutex);

        // Retire one-shots that finished loading: they got the frame they asked for.
        for (auto it = oneTimeScenes.begin(); it != oneTimeScenes.end(); ) {
            Scene* scene = *it;

            auto renderSystem = scene->getSystem<RenderSystem>();
            if (!renderSystem->isAllLoaded() || renderSystem->hasPendingTextures() || scene->getSystem<UISystem>()->hasUnloadedImages()) {
                ++it;
                continue;
            }

            // The main scene draws every frame regardless, so only drop the registration.
            if (scene != mainScene) {
                auto sceneIt = std::find(scenes.begin(), scenes.end(), scene);
                if (sceneIt != scenes.end()) {
                    scenes.erase(sceneIt);
                }
            }

            it = oneTimeScenes.erase(it);
        }
    }

    // after the draw, so the new scenes are drawn loaded before the loading scene goes
    SceneManager::updateLoading();

    frameRunning = false;

    drawSemaphore.release();
}

void Engine::systemViewDestroyed(){
    SoundPool::requestShutdown();
    TextureDataPool::requestShutdown();

    drawSemaphore.acquire();
    
    MeshSystem::cancelAllAsyncModelLoads();

    viewLoaded = false;
    if (!SceneManager::waitingForFirstScene()) Engine::onViewDestroyed.call();
#ifndef DORIAX_NO_SPLASH
    SceneManager::releaseSplashView();
#endif

    //TODO: must destroy all scenes (even if not a layer)
    for (int i = 0; i < scenes.size(); i++){
        scenes[i]->destroy();
    }

    {
        std::lock_guard<std::mutex> lock(sceneListMutex);
        oneTimeScenes.clear();
    }

    RenderSystem::destroyEmptyTextures();
    SystemRender::shutdown();

    compositeFramebuffer.destroy();

    clearPools();

    drawSemaphore.release();

    #ifndef NO_THREAD_SUPPORT
        ThreadPoolManager::shutdown();
    #endif
}

void Engine::systemShutdown(){
    Engine::onShutdown.call();
#ifndef DORIAX_NO_SPLASH
    SceneManager::clearSplashScreen();
    initialGamepads.clear();
    pauseSkipped = false;
#endif

    // before the Lua state closes under their callbacks
    AdMob::clearSubscriptions();
    AdMob::reset();
    InAppPurchase::clearSubscriptions();
    InAppPurchase::reset();
    WebPortal::clearSubscriptions();
    WebPortal::reset();
    // before the plugins, which may own its transport
    Network::clearSubscriptions();
    Network::reset();
    NativePlugin::clearSubscriptions();
    NativePlugin::reset();

#ifdef DORIAX_LUA
    LuaBinding::cleanup();
#endif

    removeAllSceneLayers(true);
}

void Engine::systemPause(){
    // first, so audio the game pauses here stays paused after the resume
#ifndef DORIAX_NO_SPLASH
    pauseSkipped = SceneManager::waitingForFirstScene();
    if (!pauseSkipped) Engine::onPause.call();
#else
    Engine::onPause.call();
#endif
    AudioSystem::systemPause();
    NativePlugin::pausePlugins();
    paused = true;
}

void Engine::systemResume(){
    AudioSystem::systemResume();
    NativePlugin::resumePlugins();
#ifndef DORIAX_NO_SPLASH
    if (!pauseSkipped && !SceneManager::waitingForFirstScene()) Engine::onResume.call();
    pauseSkipped = false;
#else
    Engine::onResume.call();
#endif
    paused = false;
}

// Scenes below a loading scene get no events, what they hold is let go without a click
static bool canSendUIEvents(Scene* scene){
    return scene->canReceiveUIEvents() && !SceneManager::isCoveredByLoading(scene);
}

bool Engine::transformCoordPos(float& x, float& y){

    x = (x - viewRect.getX()) / viewRect.getWidth();
    y = (y - viewRect.getY()) / viewRect.getHeight();
    
    x = (float)Engine::getCanvasWidth() * x;
    y = (float)Engine::getCanvasHeight() * y;
    
    if (allowEventsOutCanvas || mouseMode == MouseMode::CAPTURED)
        return true;
    
    return ((x >= 0) && (x <= Engine::getCanvasWidth()) && (y >= 0) && (y <= Engine::getCanvasHeight()));
}

void Engine::systemTouchStart(int pointer, float x, float y){
    if (transformCoordPos(x, y)){
        //-----------------
        Input::addTouch(pointer, x, y);
        if (SceneManager::hasSplashScreen()){
            // polled state only, the game gets no events under the splash
            if (callMouseInTouchEvent){
                mouseTouches.insert(pointer);
                Input::addMousePressed(D_MOUSE_BUTTON_1);
                Input::setMousePosition(x, y);
            }
            return;
        }

        uiEventReceived = false;
        for (Scene* scene : getScenesSnapshot()){
            if (canSendUIEvents(scene))
                if (scene->getSystem<UISystem>()->eventOnPointerDown(x, y, pointer))
                    uiEventReceived = true;
        }

        if (!ignoreEventsHandledByUI || !uiEventReceived){
            Engine::onTouchStart.call(pointer, x, y);
            //-----------------
            if (Engine::isCallMouseInTouchEvent()){
                //-----------------
                mouseTouches.insert(pointer);
                Input::addMousePressed(D_MOUSE_BUTTON_1);
                Input::setMousePosition(x, y);
                Input::setActionInput(Input::InputSource::MOUSE_BUTTON, 0, D_MOUSE_BUTTON_1, 1.0f);
                Engine::onMouseDown.call(D_MOUSE_BUTTON_1, x, y, 0);
                //-----------------
            }
        }
        uiEventReceived = false;
    }
}

void Engine::systemTouchEnd(int pointer, float x, float y){
    if (!transformCoordPos(x, y)){
        // lifted outside the canvas, as on the bars of a letterbox
        systemTouchCancel(pointer);
    }else{
        //-----------------
        Input::removeTouch(pointer);
        if (SceneManager::hasSplashScreen()){
            releaseMouseTouch(pointer);
            if (callMouseInTouchEvent) Input::setMousePosition(x, y);
            return;
        }

        uiEventReceived = false;
        for (Scene* scene : getScenesSnapshot()){
            // a scene that stopped taking UI events lets go without a click
            if (!canSendUIEvents(scene)){
                scene->getSystem<UISystem>()->eventOnPointerCancel(pointer);
                continue;
            }
            if (scene->getSystem<UISystem>()->eventOnPointerUp(x, y, pointer))
                uiEventReceived = true;
            // a finger does not hover
            scene->getSystem<UISystem>()->eventOnPointerLeave(pointer);
        }

        if (!ignoreEventsHandledByUI || !uiEventReceived){
            Engine::onTouchEnd.call(pointer, x, y);
            //-----------------
            if (Engine::isCallMouseInTouchEvent()){
                //-----------------
                Input::setMousePosition(x, y);
                releaseMouseTouch(pointer);
                Engine::onMouseUp.call(D_MOUSE_BUTTON_1, x, y, 0);
                //-----------------
            }
        }
        uiEventReceived = false;
        // one that the UI took is up too
        releaseMouseTouch(pointer);
    }
}

void Engine::systemTouchMove(int pointer, float x, float y){
    if (transformCoordPos(x, y)){
        //-----------------
        Input::setTouchPosition(pointer, x, y);
        if (SceneManager::hasSplashScreen()){
            if (callMouseInTouchEvent) Input::setMousePosition(x, y);
            return;
        }

        uiEventReceived = false;
        for (Scene* scene : getScenesSnapshot()){
            if (canSendUIEvents(scene))
                if (scene->getSystem<UISystem>()->eventOnPointerMove(x, y, pointer))
                    uiEventReceived = true;
        }

        if (!ignoreEventsHandledByUI || !uiEventReceived){
            Engine::onTouchMove.call(pointer, x, y);
            //-----------------
            if (Engine::isCallMouseInTouchEvent()){
                //-----------------
                Input::setMousePosition(x, y);
                Engine::onMouseMove.call(x, y, 0);
                //-----------------
            }
        }
        uiEventReceived = false;
    }
}

void Engine::cancelUIPointer(int pointer){
    for (Scene* scene : getScenesSnapshot()){
        scene->getSystem<UISystem>()->eventOnPointerCancel(pointer);
    }
}

void Engine::releaseMouseTouch(int pointer){
    if (mouseTouches.erase(pointer) > 0 && mouseTouches.empty())
        Input::releaseMousePressed(D_MOUSE_BUTTON_1);
}

void Engine::systemTouchCancel(){
    //-----------------
    if (SceneManager::hasSplashScreen()){
        while (!mouseTouches.empty()) releaseMouseTouch(*mouseTouches.begin());
        Input::clearTouches();
        return;
    }
    std::vector<Touch> cancelled = Input::getTouches();
    Input::clearTouches();
    while (!mouseTouches.empty()) releaseMouseTouch(*mouseTouches.begin());
    for (const Touch& touch : cancelled){
        cancelUIPointer(touch.pointer);
        Engine::onTouchCancel.call(touch.pointer, touch.position.x, touch.position.y);
    }
    //-----------------
}

void Engine::systemTouchCancel(int pointer){
    // Drop this finger only. Pointer-up would release the control and can click it.
    if (SceneManager::hasSplashScreen()){
        if (Input::rawTouchIndex(pointer) == size_t(-1)) return;
        Input::removeTouch(pointer);
        releaseMouseTouch(pointer);
        return;
    }
    size_t index = Input::findTouchIndex(pointer);
    if (index == -1){
        // one that began outside the canvas can be over a button
        cancelUIPointer(pointer);
        return;
    }
    Vector2 pos = Input::getTouchPosition(pointer);
    Input::removeTouch(pointer);
    releaseMouseTouch(pointer);
    cancelUIPointer(pointer);
    Engine::onTouchCancel.call(pointer, pos.x, pos.y);
}

void Engine::systemMouseDown(int button, float x, float y, int mods){
    if (transformCoordPos(x, y)){
        //-----------------
        Input::addMousePressed(button);
        Input::setMousePosition(x, y);
        if (mods != 0)
            Input::setModifiers(mods);
        if (SceneManager::hasSplashScreen()){
            if (callTouchInMouseEvent) Input::addTouch(0, x, y);
            return;
        }

        uiEventReceived = false;
        for (Scene* scene : getScenesSnapshot()){
            if (canSendUIEvents(scene))
                if (button == D_MOUSE_BUTTON_1)
                    if (scene->getSystem<UISystem>()->eventOnPointerDown(x, y))
                        uiEventReceived = true;
        }

        if (!ignoreEventsHandledByUI || !uiEventReceived){
            Input::setActionInput(Input::InputSource::MOUSE_BUTTON, 0, button, 1.0f);
            Engine::onMouseDown.call(button, x, y, mods);
            //-----------------
            if (Engine::isCallTouchInMouseEvent()){
                //-----------------
                Input::addTouch(0, x, y);
                Engine::onTouchStart.call(0, x, y);
                //-----------------
            }
        }
        uiEventReceived = false;
    }
}
void Engine::systemMouseUp(int button, float x, float y, int mods){
    // one held since inside the canvas is let go anywhere
    if (transformCoordPos(x, y) || Input::mousePressed[button]){
        //-----------------
        Input::setMousePosition(x, y);
        if (mods != 0)
            Input::setModifiers(mods);
        Input::releaseMousePressed(button);
        if (SceneManager::hasSplashScreen()){
            if (callTouchInMouseEvent) Input::removeTouch(0);
            return;
        }

        uiEventReceived = false;
        for (Scene* scene : getScenesSnapshot()){
            if (button != D_MOUSE_BUTTON_1)
                continue;
            if (!canSendUIEvents(scene))
                scene->getSystem<UISystem>()->eventOnPointerCancel(UISystem::MOUSE_POINTER);
            else if (scene->getSystem<UISystem>()->eventOnPointerUp(x, y))
                uiEventReceived = true;
        }

        if (!ignoreEventsHandledByUI || !uiEventReceived){
            Engine::onMouseUp.call(button, x, y, mods);
            //-----------------
            if (Engine::isCallTouchInMouseEvent()){
                //-----------------
                Input::removeTouch(0);
                Engine::onTouchEnd.call(0, x, y);
                //-----------------
            }
        }
        uiEventReceived = false;
    }
}

void Engine::systemMouseMove(float x, float y, int mods){
    if (transformCoordPos(x, y)){
        //-----------------
        Input::setMousePosition(x, y);
        if (mods != 0)
            Input::setModifiers(mods);
        if (SceneManager::hasSplashScreen()){
            if (callTouchInMouseEvent) Input::setTouchPosition(0, x, y);
            return;
        }

        uiEventReceived = false;
        for (Scene* scene : getScenesSnapshot()){
            if (canSendUIEvents(scene))
                if (scene->getSystem<UISystem>()->eventOnPointerMove(x, y))
                    uiEventReceived = true;
        }

        if (!ignoreEventsHandledByUI || !uiEventReceived){
            Engine::onMouseMove.call(x, y, mods);
            //-----------------
            if (Engine::isCallTouchInMouseEvent()){
                //-----------------
                if (Input::isMousePressed(D_MOUSE_BUTTON_LEFT) || Input::isMousePressed(D_MOUSE_BUTTON_RIGHT)){
                    Input::setTouchPosition(0, x, y);
                    Engine::onTouchMove.call(0, x, y);
                }
                //-----------------
            }
        }
        uiEventReceived = false;
    }
}

bool Engine::systemMouseScroll(float xoffset, float yoffset, int mods){
    if (SceneManager::hasSplashScreen()) return true;
    //-----------------
    Input::setMouseScroll(xoffset, yoffset);
    if (mods != 0)
        Input::setModifiers(mods);

    uiEventReceived = false;
    const Vector2 position = Input::getMousePosition();
    for (Scene* scene : getScenesSnapshot()){
        if (canSendUIEvents(scene))
            if (scene->getSystem<UISystem>()->eventOnPointerScroll(position.x, position.y, xoffset, yoffset))
                uiEventReceived = true;
    }

    const bool taken = uiEventReceived;
    if (!ignoreEventsHandledByUI || !taken){
        Engine::onMouseScroll.call(xoffset, yoffset, mods);
    }
    uiEventReceived = false;
    //-----------------
    return taken;
}

void Engine::systemMouseEnter(){
    //-----------------
    Input::addMouseEntered();
    if (SceneManager::hasSplashScreen()) return;
    Engine::onMouseEnter.call();
    //-----------------
}

void Engine::systemMouseLeave(){
    //-----------------
    Input::releaseMouseEntered();
    if (SceneManager::hasSplashScreen()) return;
    for (Scene* scene : getScenesSnapshot()){
        if (scene->canReceiveUIEvents())
            scene->getSystem<UISystem>()->eventOnPointerLeave();
    }
    Engine::onMouseLeave.call();
    //-----------------
}

static bool isSubmitKey(int key){
    return key == D_KEY_ENTER || key == D_KEY_KP_ENTER || key == D_KEY_SPACE;
}

// a text field gets these as characters
static bool isTypedKey(int key, int mods){
    if ((mods & (D_MODIFIER_CONTROL | D_MODIFIER_SUPER)) && !(mods & D_MODIFIER_ALT))
        return false;
    return (key >= D_KEY_SPACE && key <= D_KEY_WORLD_2) || (key >= D_KEY_KP_0 && key <= D_KEY_KP_ADD) ||
        key == D_KEY_KP_EQUAL || key == D_KEY_BACKSPACE;
}

static NavigationDirection getKeyNavigation(int key, int mods){
    switch (key){
        case D_KEY_UP: return NavigationDirection::UP;
        case D_KEY_DOWN: return NavigationDirection::DOWN;
        case D_KEY_LEFT: return NavigationDirection::LEFT;
        case D_KEY_RIGHT: return NavigationDirection::RIGHT;
        case D_KEY_TAB: return (mods & D_MODIFIER_SHIFT) ? NavigationDirection::PREVIOUS : NavigationDirection::NEXT;
        default: return NavigationDirection::NONE;
    }
}

// past 0.5 to start and 0.3 to keep the same way, so it doesn't flicker
static NavigationDirection getStickNavigation(int gamepad, NavigationDirection current){
    float x = Input::getGamepadAxis(gamepad, D_GAMEPAD_AXIS_LEFT_X);
    float y = Input::getGamepadAxis(gamepad, D_GAMEPAD_AXIS_LEFT_Y);

    NavigationDirection direction;
    if (std::abs(x) > std::abs(y))
        direction = (x > 0) ? NavigationDirection::RIGHT : NavigationDirection::LEFT;
    else
        direction = (y > 0) ? NavigationDirection::DOWN : NavigationDirection::UP;

    float threshold = (direction == current) ? 0.3f : 0.5f;
    return (std::max(std::abs(x), std::abs(y)) > threshold) ? direction : NavigationDirection::NONE;
}

static NavigationDirection getDpadNavigation(int button){
    switch (button){
        case D_GAMEPAD_BUTTON_DPAD_UP: return NavigationDirection::UP;
        case D_GAMEPAD_BUTTON_DPAD_DOWN: return NavigationDirection::DOWN;
        case D_GAMEPAD_BUTTON_DPAD_LEFT: return NavigationDirection::LEFT;
        case D_GAMEPAD_BUTTON_DPAD_RIGHT: return NavigationDirection::RIGHT;
        default: return NavigationDirection::NONE;
    }
}

// a text edit being typed in, in any scene, keeps the arrows and the submit keys
bool Engine::isTypingInUI(Scene* except){
    for (Scene* scene : getScenesSnapshot()){
        if (scene != except && canSendUIEvents(scene) && scene->getSystem<UISystem>()->isTextEditTyping())
            return true;
    }
    return false;
}

Entity Engine::getTypedText(std::wstring& text){
    const std::vector<Scene*> layers = getScenesSnapshot();
    for (auto it = layers.rbegin(); it != layers.rend(); ++it){
        const Entity field = canSendUIEvents(*it) ? (*it)->getSystem<UISystem>()->getTypedText(text) : NULL_ENTITY;
        if (field != NULL_ENTITY)
            return field;
    }
    return NULL_ENTITY;
}

// the topmost scene with a focusable button takes it
Scene* Engine::getNavigationScene(){
    std::vector<Scene*> snapshot = getScenesSnapshot();
    for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it){
        if (canSendUIEvents(*it) && (*it)->getSystem<UISystem>()->hasNavigationTargets())
            return *it;
    }
    return nullptr;
}

bool Engine::navigateUI(NavigationDirection direction){
    if (direction == NavigationDirection::NONE || isTypingInUI())
        return false;

    Scene* scene = getNavigationScene();
    return scene && scene->getSystem<UISystem>()->eventOnNavigate(direction);
}

bool Engine::holdNavigation(NavigationDirection direction){
    if (!navigateUI(direction))
        return false;

    heldNavigation = direction;
    navigationRepeatTime = UI_NAVIGATION_DELAY;
    return true;
}

// a d-pad or a captured left stick of any gamepad still points that way
bool Engine::isNavigationHeld(NavigationDirection direction){
    for (size_t i = 0; i < Input::numGamepads(); i++){
        int gamepad = Input::getGamepadId(i);
        const StickNavigation& stick = stickNavigation[gamepad];
        if (stick.captured && stick.direction == direction)
            return true;

        for (int button = D_GAMEPAD_BUTTON_DPAD_UP; button <= D_GAMEPAD_BUTTON_DPAD_LEFT; button++){
            if (getDpadNavigation(button) == direction && Input::isGamepadButtonPressed(gamepad, button))
                return true;
        }
    }
    return false;
}

// the left stick works as a d-pad, and its axes are the UI's while it moves the focus
bool Engine::updateStickNavigation(int gamepad){
    StickNavigation stick = stickNavigation[gamepad];
    NavigationDirection direction = getStickNavigation(gamepad, stick.direction);
    if (direction == stick.direction)
        return stick.captured;

    bool captured = (direction != NavigationDirection::NONE) && holdNavigation(direction);
    stickNavigation[gamepad] = {direction, captured};

    if (captured && !stick.captured && ignoreEventsHandledByUI){
        // gameplay sees it let go while the UI has it
        sendGamepadAxis(gamepad, D_GAMEPAD_AXIS_LEFT_X, 0.0f);
        sendGamepadAxis(gamepad, D_GAMEPAD_AXIS_LEFT_Y, 0.0f);
    }else if (!captured && stick.captured && direction != NavigationDirection::NONE){
        // no menu takes it anymore
        releaseStick(gamepad);
    }

    // the centering event is still the UI's, and a released stick was just sent
    return captured || stick.captured;
}

// gameplay gets the stick back as it is now
void Engine::releaseStick(int gamepad){
    stickNavigation[gamepad].captured = false;

    if (ignoreEventsHandledByUI){
        sendGamepadAxis(gamepad, D_GAMEPAD_AXIS_LEFT_X, Input::getGamepadAxis(gamepad, D_GAMEPAD_AXIS_LEFT_X));
        sendGamepadAxis(gamepad, D_GAMEPAD_AXIS_LEFT_Y, Input::getGamepadAxis(gamepad, D_GAMEPAD_AXIS_LEFT_Y));
    }
}

void Engine::sendGamepadAxis(int gamepad, int axis, float value){
    Input::setActionInput(Input::InputSource::GAMEPAD_AXIS, gamepad, axis, value);
    Engine::onGamepadAxisMove.call(gamepad, axis, value);
}

void Engine::repeatNavigation(double dt){
    if (heldNavigation == NavigationDirection::NONE)
        return;

    if (!isNavigationHeld(heldNavigation)){
        // a stick still held on the menu takes over from a released d-pad
        heldNavigation = NavigationDirection::NONE;
        navigationRepeatTime = UI_NAVIGATION_DELAY;
        for (const auto& entry : stickNavigation){
            if (entry.second.captured)
                heldNavigation = entry.second.direction;
        }
        if (heldNavigation == NavigationDirection::NONE)
            return;
    }

    navigationRepeatTime -= dt;
    if (navigationRepeatTime <= 0){
        navigationRepeatTime = UI_NAVIGATION_RATE;
        if (!navigateUI(heldNavigation)){
            heldNavigation = NavigationDirection::NONE;

            // the menu is gone, so a stick held on it goes back to gameplay
            std::vector<int> captured;
            for (const auto& entry : stickNavigation){
                if (entry.second.captured)
                    captured.push_back(entry.first);
            }
            for (int gamepad : captured)
                releaseStick(gamepad);
        }
    }
}

bool Engine::pressSubmit(int gamepad, int button, bool repeat){
    // a new press from the one holding it means its release got lost
    if (!repeat && submitSource.held && submitSource.gamepad == gamepad && submitSource.button == button)
        releaseSubmit(gamepad, button, false);

    // the UI keeps the submit keys while a button is held down
    if (submitSource.held)
        return true;
    if (repeat || isTypingInUI())
        return false;

    Scene* scene = getNavigationScene();
    if (scene && scene->getSystem<UISystem>()->eventOnSubmitDown()){
        submitSource = {true, gamepad, button};
        return true;
    }
    return false;
}

// a scene that stopped taking input lets go without a click
bool Engine::releaseSubmit(int gamepad, int button, bool click){
    if (!submitSource.held || submitSource.gamepad != gamepad || submitSource.button != button)
        return false;

    submitSource.held = false;
    for (Scene* scene : getScenesSnapshot()){
        std::shared_ptr<UISystem> uisystem = scene->getSystem<UISystem>();
        bool released = (click && canSendUIEvents(scene)) ? uisystem->eventOnSubmitUp() : uisystem->eventOnSubmitCancel();
        if (released)
            break;
    }
    return true;
}

bool Engine::systemKeyDown(int key, bool repeat, int mods){
    //-----------------
    // still held when the focus comes back, it is pressed again
    repeat = repeat && Input::keyPressed[key];
    Input::addKeyPressed(key);
    if (mods != 0)
        Input::setModifiers(mods);
    if (SceneManager::hasSplashScreen()) return true;

    if (isSubmitKey(key)){
        uiEventReceived = pressSubmit(UI_KEYBOARD, key, repeat);
        if (!repeat)
            navigationSources.erase({UI_KEYBOARD, key});
    }else{
        uiEventReceived = navigateUI(getKeyNavigation(key, mods));
        // a key held since before the menu still lets go in gameplay;
        // its repeats stay with who took the press
        if (uiEventReceived && !repeat)
            navigationSources.insert({UI_KEYBOARD, key});
        else if (!uiEventReceived && !repeat)
            navigationSources.erase({UI_KEYBOARD, key});
    }

    // a focused field takes its keys before gameplay sees them,
    // the one of the scene on top when more have one
    bool taken = false;
    const std::vector<Scene*> layers = getScenesSnapshot();
    for (auto it = layers.rbegin(); it != layers.rend() && !taken; ++it){
        taken = canSendUIEvents(*it) && (*it)->getSystem<UISystem>()->eventOnKeyDown(key, repeat, mods);
    }
    // and their release, as for the navigation
    if (!repeat && (taken || (isTypedKey(key, mods) && isTypingInUI())))
        navigationSources.insert({UI_KEYBOARD, key});
    if (taken || navigationSources.count({UI_KEYBOARD, key}) > 0)
        uiEventReceived = true;

    if (!ignoreEventsHandledByUI || !uiEventReceived){
        if (!repeat)
            Input::setActionInput(Input::InputSource::KEY, 0, key, 1.0f);
        Engine::onKeyDown.call(key, repeat, mods);
    }
    uiEventReceived = false;
    //-----------------
    return taken;
}

void Engine::systemKeyUp(int key, bool repeat, int mods){
    //-----------------
    Input::setModifiers(mods); // Now it can be 0
    Input::releaseKeyPressed(key);
    if (SceneManager::hasSplashScreen()) return;

    uiEventReceived = navigationSources.erase({UI_KEYBOARD, key}) > 0;
    if (isSubmitKey(key) && releaseSubmit(UI_KEYBOARD, key, true))
        uiEventReceived = true;

    if (!ignoreEventsHandledByUI || !uiEventReceived)
        Engine::onKeyUp.call(key, repeat, mods);
    uiEventReceived = false;
    //-----------------
}

void Engine::systemFocusLost(){
    // all are up before the first event tells it
    std::map<int, bool> keys;
    keys.swap(Input::keyPressed);
    Input::setModifiers(0);
    Input::releaseActionInputs({Input::InputSource::KEY}, 0);
    for (const auto& [key, pressed] : keys){
        if (!pressed)
            continue;
        // a button of the UI gets no click from it
        if (releaseSubmit(UI_KEYBOARD, key, false))
            navigationSources.insert({UI_KEYBOARD, key});
        systemKeyUp(key, false, 0);
    }
}

void Engine::systemCharInput(wchar_t codepoint){
    if (SceneManager::hasSplashScreen()) return;
    onCharInput.call(codepoint);

    // to the field that types, of the scene on top
    const std::vector<Scene*> layers = getScenesSnapshot();
    for (auto it = layers.rbegin(); it != layers.rend(); ++it){
        if (!canSendUIEvents(*it))
            continue;
        // its own event can take the focus away from it
        std::shared_ptr<UISystem> ui = (*it)->getSystem<UISystem>();
        if (ui->eventOnCharInput(codepoint) || ui->isTextEditTyping())
            break;
    }
}

size_t Engine::systemTextInput(const std::wstring& oldText, const std::wstring& newText){
    // a letter that the field refuses, for its limit or by a script, needs no Backspace later
    static std::wstring lastText;
    static Entity lastField = NULL_ENTITY;
    static std::vector<bool> taken;

    std::wstring before, after;
    if (oldText != lastText || getTypedText(before) != lastField || before == oldText)
        taken.assign(oldText.length(), true);

    size_t same = 0;
    while (same < oldText.length() && same < newText.length() && oldText[same] == newText[same])
        same++;

    for (size_t i = same; i < oldText.length(); i++){
        if (taken[i])
            systemCharInput('\b');
    }

    taken.resize(same);
    for (size_t i = same; i < newText.length(); i++){
        const Entity field = getTypedText(before);
        systemCharInput(newText[i]);
        taken.push_back(field == NULL_ENTITY || getTypedText(after) != field || after != before);
    }

    lastText = newText;
    lastField = getTypedText(after);

    return same;
}

void Engine::systemGamepadConnect(int gamepad, const std::string& name){
    //-----------------
#ifndef DORIAX_NO_SPLASH
    if (SceneManager::waitingForFirstScene())
        initialGamepads.try_emplace(gamepad, Input::isGamepadConnected(gamepad));
#endif
    Input::addGamepad(gamepad, name);
    if (SceneManager::waitingForFirstScene()) return;
    Engine::onGamepadConnect.call(gamepad);
    //-----------------
}

void Engine::systemGamepadDisconnect(int gamepad){
    //-----------------
#ifndef DORIAX_NO_SPLASH
    if (SceneManager::waitingForFirstScene())
        initialGamepads.try_emplace(gamepad, Input::isGamepadConnected(gamepad));
#endif
    Input::removeGamepad(gamepad);
    stickNavigation.erase(gamepad);
    for (int button = D_GAMEPAD_BUTTON_DPAD_UP; button <= D_GAMEPAD_BUTTON_DPAD_LEFT; button++)
        navigationSources.erase({gamepad, button});
    releaseSubmit(gamepad, D_GAMEPAD_BUTTON_A, false);
    if (SceneManager::waitingForFirstScene()) return;
    Engine::onGamepadDisconnect.call(gamepad);
    //-----------------
}

void Engine::systemGamepadButtonDown(int gamepad, int button){
    //-----------------
    Input::addGamepadButtonPressed(gamepad, button);
    if (SceneManager::hasSplashScreen()) return;

    if (button == D_GAMEPAD_BUTTON_A){
        uiEventReceived = pressSubmit(gamepad, button, false);
    }else{
        uiEventReceived = holdNavigation(getDpadNavigation(button));
        if (!uiEventReceived)
            navigationSources.erase({gamepad, button});
        else
            navigationSources.insert({gamepad, button});
    }

    if (!ignoreEventsHandledByUI || !uiEventReceived){
        Input::setActionInput(Input::InputSource::GAMEPAD_BUTTON, gamepad, button, 1.0f);
        Engine::onGamepadButtonDown.call(gamepad, button);
    }
    uiEventReceived = false;
    //-----------------
}

void Engine::systemGamepadButtonUp(int gamepad, int button){
    //-----------------
    Input::releaseGamepadButtonPressed(gamepad, button);
    if (SceneManager::hasSplashScreen()) return;

    if (button == D_GAMEPAD_BUTTON_A)
        uiEventReceived = releaseSubmit(gamepad, button, true);
    else
        uiEventReceived = navigationSources.erase({gamepad, button}) > 0;

    if (!ignoreEventsHandledByUI || !uiEventReceived)
        Engine::onGamepadButtonUp.call(gamepad, button);
    uiEventReceived = false;
    //-----------------
}

void Engine::systemGamepadAxisMove(int gamepad, int axis, float value){
    //-----------------
    Input::setGamepadAxisValue(gamepad, axis, value);
    if (SceneManager::hasSplashScreen()) return;

    uiEventReceived = (axis == D_GAMEPAD_AXIS_LEFT_X || axis == D_GAMEPAD_AXIS_LEFT_Y) && updateStickNavigation(gamepad);
    if (!ignoreEventsHandledByUI || !uiEventReceived)
        sendGamepadAxis(gamepad, axis, value);
    uiEventReceived = false;
    //-----------------
}

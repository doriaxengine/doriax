// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Scene.h"

#include "object/Camera.h"
#include "Engine.h"

#include "object/Camera.h"

#include "subsystem/RenderSystem.h"
#include "subsystem/MeshSystem.h"
#include "subsystem/UISystem.h"
#include "subsystem/ActionSystem.h"
#include "subsystem/AudioSystem.h"
#include "subsystem/NetworkSystem.h"
#include "subsystem/PhysicsSystem.h"
#include "manager/BundleManager.h"
#include "object/EntityHandle.h"
#ifdef DORIAX_LUA
#include "script/LuaBinding.h"
#endif
#include "util/Color.h"
#include <cmath>

using namespace doriax;

Scene::Scene() : EntityRegistry() {
    init();
}

Scene::Scene(EntityPool defaultPool) : EntityRegistry(defaultPool) {
    init();
}

#ifndef DORIAX_NO_SPLASH
Scene::Scene(Overlay) : EntityRegistry(), overlay(true) {
    // A presentation-only scene must never join the game's network session.
    registerSystem<UISystem>();
    postUpdateSystem = systems.size();
    registerSystem<RenderSystem>();
    initDefaults();
}
#endif

void Scene::init(){
    registerSystem<ActionSystem>();
    // moves entities too, before the render system resolves them
    registerSystem<NetworkSystem>();
    registerSystem<MeshSystem>();
    registerSystem<UISystem>();
    // what onPostUpdate moves is drawn in the same frame
    postUpdateSystem = systems.size();
    registerSystem<RenderSystem>();
    registerSystem<PhysicsSystem>();
    registerSystem<AudioSystem>();
    initDefaults();
}

void Scene::initDefaults(){
    camera = NULL_ENTITY;
    defaultCamera = NULL_ENTITY;
    viewCamera = NULL_ENTITY;

    needUpdateShaderParameterTable = true;

    // All persistent scene configuration (background, GTAO/SSR, gravity, default shaders, ...)
    // defaults through the SceneSettings member; see SceneSettings.h.
    uiEventState = UIEventState::NOT_SET;
}

Scene::~Scene(){
    // sounds of a deleted scene would play on; not in destroy(), which also runs on view recreation
    if (!overlay) getSystem<AudioSystem>()->stopSceneSounds();
    // a later scene at this address would find its bundle instances
    BundleManager::forgetInstances(this);
    // and a Lua wrapper collected after this would destroy its entity in it
    EntityHandle::forgetScene(this);
    destroy();
    // destroy() also runs on view recreation, which keeps the framebuffers
    auto cameras = getComponentArray<CameraComponent>();
    for (size_t i = 0; i < cameras->size(); i++) {
        delete cameras->getComponentFromIndex(i).framebuffer;
    }
}

// a script does not run without its entity
void Scene::endScriptEvents(Entity entity){
#ifdef DORIAX_LUA
    LuaBinding::cleanupLuaScripts(this, entity);
#endif

    auto endEvents = [this](void* instance){
        if (!instance) return;
        const std::string tag = "_" + std::to_string(reinterpret_cast<std::uintptr_t>(instance)) + "_";
        Engine::removeSubscriptionsByTag(tag);
        removeSubscriptionsByTag(tag);
    };
    // not deleted, it may be the one that destroys the entity
    for (const ScriptEntry& script : getComponent<ScriptComponent>(entity).scripts){
        endEvents(script.instance);
        for (const ScriptProperty& prop : script.properties){
            endEvents(prop.ownedInstance);
        }
    }
}

template<typename Component, typename Callback>
static void removeComponentSubscriptionsByTag(Scene* scene, const std::string& substring, Callback callback) {
    auto components = scene->getComponentArray<Component>();

    for (size_t i = 0; i < components->size(); i++) {
        callback(components->getComponentFromIndex(i), substring);
    }
}

void Scene::removeSubscriptionsByTag(const std::string& substring) {
    removeComponentSubscriptionsByTag<ActionComponent>(this, substring, [](ActionComponent& action, const std::string& tag) {
        action.onStart.removeByTagSubstring(tag);
        action.onPause.removeByTagSubstring(tag);
        action.onStop.removeByTagSubstring(tag);
        action.onStep.removeByTagSubstring(tag);
    });

    removeComponentSubscriptionsByTag<SoundComponent>(this, substring, [](SoundComponent& sound, const std::string& tag) {
        sound.onStart.removeByTagSubstring(tag);
        sound.onPause.removeByTagSubstring(tag);
        sound.onStop.removeByTagSubstring(tag);
    });

    removeComponentSubscriptionsByTag<UIComponent>(this, substring, [](UIComponent& ui, const std::string& tag) {
        ui.onGetFocus.removeByTagSubstring(tag);
        ui.onLostFocus.removeByTagSubstring(tag);
        ui.onPointerEnter.removeByTagSubstring(tag);
        ui.onPointerLeave.removeByTagSubstring(tag);
        ui.onPointerMove.removeByTagSubstring(tag);
        ui.onPointerDown.removeByTagSubstring(tag);
        ui.onPointerUp.removeByTagSubstring(tag);
        ui.onClick.removeByTagSubstring(tag);
        ui.onDoubleClick.removeByTagSubstring(tag);
        ui.onDragStart.removeByTagSubstring(tag);
        ui.onDrag.removeByTagSubstring(tag);
        ui.onDragEnd.removeByTagSubstring(tag);
    });

    removeComponentSubscriptionsByTag<ButtonComponent>(this, substring, [](ButtonComponent& button, const std::string& tag) {
        button.onPress.removeByTagSubstring(tag);
        button.onRelease.removeByTagSubstring(tag);
    });

    removeComponentSubscriptionsByTag<PanelComponent>(this, substring, [](PanelComponent& panel, const std::string& tag) {
        panel.onMove.removeByTagSubstring(tag);
        panel.onResize.removeByTagSubstring(tag);
    });

    removeComponentSubscriptionsByTag<ScrollbarComponent>(this, substring, [](ScrollbarComponent& scrollbar, const std::string& tag) {
        scrollbar.onChange.removeByTagSubstring(tag);
    });

    removeComponentSubscriptionsByTag<TextEditComponent>(this, substring, [](TextEditComponent& textEdit, const std::string& tag) {
        textEdit.onChange.removeByTagSubstring(tag);
        textEdit.onSubmit.removeByTagSubstring(tag);
    });

    removeComponentSubscriptionsByTag<TextComponent>(this, substring, [](TextComponent& text, const std::string& tag) {
        text.onLinkClick.removeByTagSubstring(tag);
        text.onLinkEnter.removeByTagSubstring(tag);
        text.onLinkLeave.removeByTagSubstring(tag);
        text.onHintEnter.removeByTagSubstring(tag);
        text.onHintLeave.removeByTagSubstring(tag);
    });

    removeComponentSubscriptionsByTag<ScrollViewComponent>(this, substring, [](ScrollViewComponent& view, const std::string& tag) {
        view.onScroll.removeByTagSubstring(tag);
    });

    getSystem<PhysicsSystem>()->removeSubscriptionsByTag(substring);
    getSystem<ActionSystem>()->onPostAnimation.removeByTagSubstring(substring);
}

void Scene::setCamera(Camera* camera){
    setCamera(camera->getEntity());
}

void Scene::setCamera(Entity camera){
    if (CameraComponent* cameracomp = findComponent<CameraComponent>(camera)){
        if (camera != this->camera){
            this->camera = camera;
            if (defaultCamera != NULL_ENTITY){
                destroyEntity(defaultCamera);
                defaultCamera = NULL_ENTITY;
                // the destroy moved the components after it
                cameracomp = findComponent<CameraComponent>(camera);
            }
            if (cameracomp){
                cameracomp->needUpdate = true;
            }
            updateCameraSize();
        }
    }else{
        Log::error("Invalid camera entity: need CameraComponent");
    }
}

Entity Scene::getCamera() const{
    return camera;
}

void Scene::setViewCamera(Entity camera){
    if (camera != NULL_ENTITY && !findComponent<CameraComponent>(camera)){
        Log::error("Invalid view camera entity: need CameraComponent");
        return;
    }
    if (camera != viewCamera){
        viewCamera = camera;
        if (CameraComponent* cameracomp = findComponent<CameraComponent>(getRenderCamera())){
            cameracomp->needUpdate = true;
        }
        updateCameraSize();
    }
}

Entity Scene::getRenderCamera() const{
    return (viewCamera != NULL_ENTITY) ? viewCamera : camera;
}

Entity Scene::createDefaultCamera(){
    defaultCamera = createSystemEntity();
    addComponent<CameraComponent>(defaultCamera);
    addComponent<Transform>(defaultCamera);

    CameraComponent& camera = getComponent<CameraComponent>(defaultCamera);
    camera.type = CameraType::CAMERA_UI;
    camera.transparentSort = false;
    camera.depthTest = false;

    Transform& cameratransform = getComponent<Transform>(defaultCamera);
    cameratransform.position = Vector3(0.0, 0.0, 1.0);

    return defaultCamera;
}

void Scene::setBackgroundColor(Vector4 color){
    settings.backgroundColor = color;
}

void Scene::setBackgroundColor(float red, float green, float blue){
    setBackgroundColor(Vector4(red, green, blue, 1.0));
}

void Scene::setBackgroundColor(float red, float green, float blue, float alpha){
    setBackgroundColor(Vector4(red, green, blue, alpha));
}

Vector4 Scene::getBackgroundColor() const{
    return settings.backgroundColor;
}

void Scene::setShadowQuality(ShadowQuality quality){
    // uniform-driven (no shader variant), so no mesh reload is needed
    settings.shadowQuality = quality;
}

ShadowQuality Scene::getShadowQuality() const{
    return settings.shadowQuality;
}

void Scene::setClusteredLighting(bool enabled){
    if (settings.clusteredLighting != enabled){
        settings.clusteredLighting = enabled;
        getSystem<RenderSystem>()->needReloadMeshes();
    }
}

bool Scene::isClusteredLighting() const{
    return settings.clusteredLighting;
}

bool Scene::isClusteredLightingActive(){
    return settings.clusteredLighting && getSystem<RenderSystem>()->isClusteredLightingActive();
}

void Scene::setComputeSkinning(bool enabled){
    settings.computeSkinning = enabled;
}

bool Scene::isComputeSkinning() const{
    return settings.computeSkinning;
}

void Scene::setMeshLodEnabled(bool enabled){
    settings.meshLodEnabled = enabled;
}

bool Scene::isMeshLodEnabled() const{
    return settings.meshLodEnabled;
}

void Scene::setMeshLodThreshold(float pixels){
    settings.meshLodThreshold = std::max(pixels, 0.0f);
}

float Scene::getMeshLodThreshold() const{
    return settings.meshLodThreshold;
}

void Scene::setDepthPrepassEnabled(bool enabled){
    if (settings.depthPrepassEnabled != enabled){
        settings.depthPrepassEnabled = enabled;
        // the prepass pipelines are built with the mesh
        getSystem<RenderSystem>()->needReloadMeshes();
    }
}

bool Scene::isDepthPrepassEnabled() const{
    return settings.depthPrepassEnabled;
}

void Scene::setGTAOEnabled(bool gtaoEnabled){
    if (settings.gtaoEnabled != gtaoEnabled){
        settings.gtaoEnabled = gtaoEnabled;
        // toggling GTAO changes the mesh shader variant (USE_GTAO), so recompile
        getSystem<RenderSystem>()->needReloadMeshes();
    }
}

bool Scene::isGTAOEnabled() const{
    return settings.gtaoEnabled;
}

void Scene::setGTAORadius(float radius){
    settings.gtaoRadius = radius;
}

float Scene::getGTAORadius() const{
    return settings.gtaoRadius;
}

void Scene::setGTAOIntensity(float intensity){
    settings.gtaoIntensity = intensity;
}

float Scene::getGTAOIntensity() const{
    return settings.gtaoIntensity;
}

void Scene::setGTAOThinOccluders(float thinOccluders){
    settings.gtaoThinOccluders = thinOccluders;
}

float Scene::getGTAOThinOccluders() const{
    return settings.gtaoThinOccluders;
}

void Scene::setGTAOHalfResolution(bool halfResolution){
    settings.gtaoHalfResolution = halfResolution;
}

bool Scene::isGTAOHalfResolution() const{
    return settings.gtaoHalfResolution;
}

void Scene::setGTAODebug(bool debug){
    settings.gtaoDebug = debug;
}

bool Scene::isGTAODebug() const{
    return settings.gtaoDebug;
}

void Scene::setShaderParameter(const std::string& collection, const std::string& name, const Vector4& value){
    if (!ShaderParameters::checkKey(collection, name))
        return;
    ShaderUniforms::set(runtimeShaderParameters, ShaderParameters::getKey(collection, name), value);
    needUpdateShaderParameterTable = true;
}

void Scene::setShaderParameter(const std::string& collection, const std::string& name, const Vector3& value){
    setShaderParameter(collection, name, Vector4(value.x, value.y, value.z, 0.0f));
}

void Scene::setShaderParameter(const std::string& collection, const std::string& name, const Vector2& value){
    setShaderParameter(collection, name, Vector4(value.x, value.y, 0.0f, 0.0f));
}

void Scene::setShaderParameter(const std::string& collection, const std::string& name, float value){
    setShaderParameter(collection, name, Vector4(value, 0.0f, 0.0f, 0.0f));
}

Vector4 Scene::getShaderParameter(const std::string& collection, const std::string& name) const{
    const std::string key = ShaderParameters::getKey(collection, name);
    if (ShaderUniforms::has(runtimeShaderParameters, key))
        return ShaderUniforms::get(runtimeShaderParameters, key);
    return ShaderUniforms::get(settings.shaderParameters, key);
}

bool Scene::clearShaderParameter(const std::string& collection, const std::string& name){
    if (!ShaderUniforms::remove(runtimeShaderParameters, ShaderParameters::getKey(collection, name)))
        return false;
    needUpdateShaderParameterTable = true;
    return true;
}

void Scene::setShaderParameterDefaults(const ShaderUniformValues& values){
    settings.shaderParameters = values;
    needUpdateShaderParameterTable = true;
}

const ShaderUniformValues& Scene::getShaderParameterDefaults() const{
    return settings.shaderParameters;
}

void Scene::resetRuntimeShaderParameters(){
    runtimeShaderParameters.clear();
    viewShaderParameters.clear();
    mainViewShaderParameters.clear();
    windProvider.reset();
    needUpdateShaderParameterTable = true;
}

void Scene::setViewShaderParameter(Entity camera, const std::string& collection, const std::string& name, const Vector4& value){
    if (!ShaderParameters::checkKey(collection, name))
        return;
    if (!findComponent<CameraComponent>(camera)){
        Log::error("View shader parameter '%s.%s' needs a camera entity", collection.c_str(), name.c_str());
        return;
    }
    ShaderUniforms::set(viewShaderParameters[camera], ShaderParameters::getKey(collection, name), value);
}

void Scene::setViewShaderParameter(Entity camera, const std::string& collection, const std::string& name, const Vector3& value){
    setViewShaderParameter(camera, collection, name, Vector4(value.x, value.y, value.z, 0.0f));
}

void Scene::setViewShaderParameter(Entity camera, const std::string& collection, const std::string& name, const Vector2& value){
    setViewShaderParameter(camera, collection, name, Vector4(value.x, value.y, 0.0f, 0.0f));
}

void Scene::setViewShaderParameter(Entity camera, const std::string& collection, const std::string& name, float value){
    setViewShaderParameter(camera, collection, name, Vector4(value, 0.0f, 0.0f, 0.0f));
}

// what the camera's shaders read, as resolveViewShaderParameters orders it
Vector4 Scene::getViewShaderParameter(Entity camera, const std::string& collection, const std::string& name) const{
    const std::string key = ShaderParameters::getKey(collection, name);
    auto runtime = viewShaderParameters.find(camera);
    if (runtime != viewShaderParameters.end() && ShaderUniforms::has(runtime->second, key))
        return ShaderUniforms::get(runtime->second, key);
    if (camera != NULL_ENTITY && camera == getRenderCamera() && ShaderUniforms::has(mainViewShaderParameters, key))
        return ShaderUniforms::get(mainViewShaderParameters, key);
    if (const CameraComponent* cameraComponent = const_cast<Scene*>(this)->findComponent<CameraComponent>(camera))
        return ShaderUniforms::get(cameraComponent->shaderParameters, key);
    return Vector4::ZERO;
}

bool Scene::clearViewShaderParameter(Entity camera, const std::string& collection, const std::string& name){
    auto runtime = viewShaderParameters.find(camera);
    return runtime != viewShaderParameters.end() && ShaderUniforms::remove(runtime->second, ShaderParameters::getKey(collection, name));
}

void Scene::setMainViewShaderParameter(const std::string& collection, const std::string& name, const Vector4& value){
    if (ShaderParameters::checkKey(collection, name))
        ShaderUniforms::set(mainViewShaderParameters, ShaderParameters::getKey(collection, name), value);
}

void Scene::setMainViewShaderParameter(const std::string& collection, const std::string& name, const Vector3& value){
    setMainViewShaderParameter(collection, name, Vector4(value.x, value.y, value.z, 0.0f));
}

void Scene::setMainViewShaderParameter(const std::string& collection, const std::string& name, const Vector2& value){
    setMainViewShaderParameter(collection, name, Vector4(value.x, value.y, 0.0f, 0.0f));
}

void Scene::setMainViewShaderParameter(const std::string& collection, const std::string& name, float value){
    setMainViewShaderParameter(collection, name, Vector4(value, 0.0f, 0.0f, 0.0f));
}

Vector4 Scene::getMainViewShaderParameter(const std::string& collection, const std::string& name) const{
    return ShaderUniforms::get(mainViewShaderParameters, ShaderParameters::getKey(collection, name));
}

bool Scene::clearMainViewShaderParameter(const std::string& collection, const std::string& name){
    return ShaderUniforms::remove(mainViewShaderParameters, ShaderParameters::getKey(collection, name));
}

void Scene::updateShaderParameters(double dt, bool paused){
    windProvider.update(this, dt, paused);
}

const ShaderParameterTable& Scene::getShaderParameterTable(){
    if (needUpdateShaderParameterTable){
        shaderParameterTable.clear();
        shaderParameterTable.apply(settings.shaderParameters);
        shaderParameterTable.apply(runtimeShaderParameters);
        needUpdateShaderParameterTable = false;
    }
    return shaderParameterTable;
}

// saved values, then the main view's for the render camera, then the camera's runtime ones
void Scene::resolveViewShaderParameters(Entity camera, ShaderParameterTable& table){
    table.clear();
    if (CameraComponent* cameraComponent = findComponent<CameraComponent>(camera))
        table.apply(cameraComponent->shaderParameters);
    if (camera != NULL_ENTITY && camera == getRenderCamera())
        table.apply(mainViewShaderParameters);
    auto runtime = viewShaderParameters.find(camera);
    if (runtime != viewShaderParameters.end())
        table.apply(runtime->second);
}

void Scene::setSSREnabled(bool ssrEnabled){
    if (settings.ssrEnabled != ssrEnabled){
        settings.ssrEnabled = ssrEnabled;
        // SSR requires the depth pre-pass, so meshes must (re)build their depth shader
        getSystem<RenderSystem>()->needReloadMeshes();
    }
}

bool Scene::isSSREnabled() const{
    return settings.ssrEnabled;
}

void Scene::setSSRMaxDistance(float maxDistance){
    settings.ssrMaxDistance = maxDistance;
}

float Scene::getSSRMaxDistance() const{
    return settings.ssrMaxDistance;
}

void Scene::setSSRThickness(float thickness){
    settings.ssrThickness = thickness;
}

float Scene::getSSRThickness() const{
    return settings.ssrThickness;
}

void Scene::setSSRMaxSteps(int maxSteps){
    settings.ssrMaxSteps = maxSteps;
}

int Scene::getSSRMaxSteps() const{
    return settings.ssrMaxSteps;
}

void Scene::setSSRIntensity(float intensity){
    settings.ssrIntensity = intensity;
}

float Scene::getSSRIntensity() const{
    return settings.ssrIntensity;
}

void Scene::setSSRBlur(float blur){
    settings.ssrBlur = blur;
}

float Scene::getSSRBlur() const{
    return settings.ssrBlur;
}

void Scene::setSSRDebugMode(int mode){
    settings.ssrDebugMode = mode;
}

int Scene::getSSRDebugMode() const{
    return settings.ssrDebugMode;
}

void Scene::setBloomEnabled(bool bloomEnabled){
    settings.bloomEnabled = bloomEnabled;
}

bool Scene::isBloomEnabled() const{
    return settings.bloomEnabled;
}

void Scene::setBloomThreshold(float threshold){
    settings.bloomThreshold = threshold;
}

float Scene::getBloomThreshold() const{
    return settings.bloomThreshold;
}

void Scene::setBloomKnee(float knee){
    settings.bloomKnee = knee;
}

float Scene::getBloomKnee() const{
    return settings.bloomKnee;
}

void Scene::setBloomIntensity(float intensity){
    settings.bloomIntensity = intensity;
}

float Scene::getBloomIntensity() const{
    return settings.bloomIntensity;
}

void Scene::setBloomRadius(float radius){
    settings.bloomRadius = radius;
}

float Scene::getBloomRadius() const{
    return settings.bloomRadius;
}

void Scene::setHDREnabled(bool hdrEnabled){
    settings.hdrEnabled = hdrEnabled;
}

bool Scene::isHDREnabled() const{
    return settings.hdrEnabled;
}

void Scene::setExposure(float exposure){
    settings.exposure = exposure;
}

float Scene::getExposure() const{
    return settings.exposure;
}

void Scene::setGTAOFilterPath(FilterPath path){
    settings.gtaoFilterPath = path;
}

FilterPath Scene::getGTAOFilterPath() const{
    return settings.gtaoFilterPath;
}

void Scene::setBloomFilterPath(FilterPath path){
    settings.bloomFilterPath = path;
}

FilterPath Scene::getBloomFilterPath() const{
    return settings.bloomFilterPath;
}

void Scene::setToneMapping(ToneMapping toneMapping){
    settings.toneMapping = toneMapping;
}

ToneMapping Scene::getToneMapping() const{
    return settings.toneMapping;
}

void Scene::setFixedResolutionEnabled(bool fixedResolutionEnabled){
    if (settings.fixedResolutionEnabled != fixedResolutionEnabled){
        settings.fixedResolutionEnabled = fixedResolutionEnabled;
        // the offscreen target renders with PIP_RTT; (re)bake it on all
        // renderables so a runtime toggle works in exported builds too
        getSystem<RenderSystem>()->needReloadMeshes();
        getSystem<RenderSystem>()->needReloadUIs();
        getSystem<RenderSystem>()->needReloadSky();
        getSystem<RenderSystem>()->needReloadPoints();
        getSystem<RenderSystem>()->needReloadLines();
    }
}

bool Scene::isFixedResolutionEnabled() const{
    return settings.fixedResolutionEnabled;
}

void Scene::setFixedResolutionWidth(unsigned int width){
    settings.fixedResolutionWidth = width;
}

unsigned int Scene::getFixedResolutionWidth() const{
    return settings.fixedResolutionWidth;
}

void Scene::setFixedResolutionHeight(unsigned int height){
    settings.fixedResolutionHeight = height;
}

unsigned int Scene::getFixedResolutionHeight() const{
    return settings.fixedResolutionHeight;
}

void Scene::setFixedResolutionSize(unsigned int width, unsigned int height){
    settings.fixedResolutionWidth = width;
    settings.fixedResolutionHeight = height;
}

void Scene::setFixedResolutionFilter(TextureFilter filter){
    settings.fixedResolutionFilter = filter;
}

TextureFilter Scene::getFixedResolutionFilter() const{
    return settings.fixedResolutionFilter;
}

void Scene::setFixedResolutionIntegerScale(bool integerScale){
    settings.fixedResolutionIntegerScale = integerScale;
}

bool Scene::isFixedResolutionIntegerScale() const{
    return settings.fixedResolutionIntegerScale;
}

void Scene::setFixedResolutionSmoothScroll(bool smoothScroll){
    settings.fixedResolutionSmoothScroll = smoothScroll;
}

bool Scene::isFixedResolutionSmoothScroll() const{
    return settings.fixedResolutionSmoothScroll;
}

void Scene::setFixedResolutionScale(float scale){
    settings.fixedResolutionScale = std::clamp(scale, 0.0f, 1.0f);
}

float Scene::getFixedResolutionScale() const{
    return settings.fixedResolutionScale;
}

void Scene::setLightState(LightState state){
    if (settings.lightState != state){
        settings.lightState = state;
        getSystem<RenderSystem>()->needReloadMeshes();
    }
}

LightState Scene::getLightState() const{
    return settings.lightState;
}

void Scene::setGlobalIllumination(float intensity, Vector3 color){
    settings.globalIllumIntensity = intensity;
    settings.globalIllumColor = Color::sRGBToLinear(color);
}

void Scene::setGlobalIllumination(float intensity){
    settings.globalIllumIntensity = intensity;
}

void Scene::setGlobalIllumination(Vector3 color){
    settings.globalIllumColor = Color::sRGBToLinear(color);
}

float Scene::getGlobalIlluminationIntensity() const{
    return settings.globalIllumIntensity;
}

Vector3 Scene::getGlobalIlluminationColor() const{
    return Color::linearTosRGB(settings.globalIllumColor);
}

Vector3 Scene::getGlobalIlluminationColorLinear() const{
    return settings.globalIllumColor;
}

void Scene::setSkyLighting(float intensity, Vector3 color){
    settings.skyLightingIntensity = intensity;
    settings.skyLightingColor = Color::sRGBToLinear(color);
}

void Scene::setSkyLighting(float intensity){
    settings.skyLightingIntensity = intensity;
}

void Scene::setSkyLighting(Vector3 color){
    settings.skyLightingColor = Color::sRGBToLinear(color);
}

float Scene::getSkyLightingIntensity() const{
    return settings.skyLightingIntensity;
}

Vector3 Scene::getSkyLightingColor() const{
    return Color::linearTosRGB(settings.skyLightingColor);
}

Vector3 Scene::getSkyLightingColorLinear() const{
    return settings.skyLightingColor;
}

void Scene::setAmbientLight2D(float intensity, Vector3 color){
    settings.ambientLight2DIntensity = intensity;
    settings.ambientLight2DColor = Color::sRGBToLinear(color);
}

void Scene::setAmbientLight2D(float intensity){
    settings.ambientLight2DIntensity = intensity;
}

void Scene::setAmbientLight2D(Vector3 color){
    settings.ambientLight2DColor = Color::sRGBToLinear(color);
}

float Scene::getAmbientLight2DIntensity() const{
    return settings.ambientLight2DIntensity;
}

Vector3 Scene::getAmbientLight2DColor() const{
    return Color::linearTosRGB(settings.ambientLight2DColor);
}

Vector3 Scene::getAmbientLight2DColorLinear() const{
    return settings.ambientLight2DColor;
}

void Scene::setShadow2DQuality(ShadowQuality quality){
    settings.shadow2DQuality = quality;
}

ShadowQuality Scene::getShadow2DQuality() const{
    return settings.shadow2DQuality;
}

Vector2 Scene::getGravity2D() const{
    // getSystem is non-const but this lookup does not mutate the scene
    return const_cast<Scene*>(this)->getSystem<PhysicsSystem>()->getGravity2D();
}

void Scene::setGravity2D(Vector2 gravity){
    getSystem<PhysicsSystem>()->setGravity2D(gravity);
}

void Scene::setGravity2D(float x, float y){
    getSystem<PhysicsSystem>()->setGravity2D(x, y);
}

Vector3 Scene::getGravity3D() const{
    return const_cast<Scene*>(this)->getSystem<PhysicsSystem>()->getGravity3D();
}

void Scene::setGravity3D(Vector3 gravity){
    getSystem<PhysicsSystem>()->setGravity3D(gravity);
}

void Scene::setGravity3D(float x, float y, float z){
    getSystem<PhysicsSystem>()->setGravity3D(x, y, z);
}

void Scene::setTimeScale(float timeScale){
    // a step too short throws the bodies that touch
    this->timeScale = std::isfinite(timeScale) && timeScale >= 1e-5f ? timeScale : 0.0f;
}

float Scene::getTimeScale() const{
    return timeScale;
}

void Scene::setWind2DEnabled(bool enabled){
    settings.wind2DEnabled = enabled;
}

bool Scene::isWind2DEnabled() const{
    return settings.wind2DEnabled;
}

void Scene::setWind2DVelocity(Vector2 velocity){
    if (!std::isfinite(velocity.x) || !std::isfinite(velocity.y)){
        Log::error("Wind 2D velocity must be finite");
        return;
    }
    settings.wind2DVelocity = velocity;
}

void Scene::setWind2DVelocity(float x, float y){
    setWind2DVelocity(Vector2(x, y));
}

Vector2 Scene::getWind2DVelocity() const{
    return settings.wind2DVelocity;
}

void Scene::setDefaultMeshShader(const std::string& path){
    if (settings.defaultMeshShader != path){
        settings.defaultMeshShader = path;
        getSystem<RenderSystem>()->needReloadMeshes();
    }
}

const std::string& Scene::getDefaultMeshShader() const{
    return settings.defaultMeshShader;
}

void Scene::setDefaultUIShader(const std::string& path){
    if (settings.defaultUIShader != path){
        settings.defaultUIShader = path;
        getSystem<RenderSystem>()->needReloadUIs();
    }
}

const std::string& Scene::getDefaultUIShader() const{
    return settings.defaultUIShader;
}

void Scene::setDefaultSkyShader(const std::string& path){
    if (settings.defaultSkyShader != path){
        settings.defaultSkyShader = path;
        getSystem<RenderSystem>()->needReloadSky();
    }
}

const std::string& Scene::getDefaultSkyShader() const{
    return settings.defaultSkyShader;
}

void Scene::setDefaultPointsShader(const std::string& path){
    if (settings.defaultPointsShader != path){
        settings.defaultPointsShader = path;
        getSystem<RenderSystem>()->needReloadPoints();
    }
}

const std::string& Scene::getDefaultPointsShader() const{
    return settings.defaultPointsShader;
}

void Scene::setDefaultLinesShader(const std::string& path){
    if (settings.defaultLinesShader != path){
        settings.defaultLinesShader = path;
        getSystem<RenderSystem>()->needReloadLines();
    }
}

const std::string& Scene::getDefaultLinesShader() const{
    return settings.defaultLinesShader;
}

void Scene::setDefaultWaterShader(const std::string& path){
    if (settings.defaultWaterShader != path){
        settings.defaultWaterShader = path;
        getSystem<RenderSystem>()->needReloadWater();
    }
}

const std::string& Scene::getDefaultWaterShader() const{
    return settings.defaultWaterShader;
}

void Scene::setDefaultCustomShader(ShaderType type, const std::string& path){
    switch (type){
        case ShaderType::MESH:   setDefaultMeshShader(path);   break;
        case ShaderType::UI:     setDefaultUIShader(path);     break;
        case ShaderType::SKYBOX: setDefaultSkyShader(path);    break;
        case ShaderType::POINTS: setDefaultPointsShader(path); break;
        case ShaderType::LINES:  setDefaultLinesShader(path);  break;
        case ShaderType::WATER:  setDefaultWaterShader(path);  break;
        default: break; // internal pass types cannot have scene defaults
    }
}

const std::string& Scene::getDefaultCustomShader(ShaderType type) const{
    static const std::string empty;
    switch (type){
        case ShaderType::MESH:   return settings.defaultMeshShader;
        case ShaderType::UI:     return settings.defaultUIShader;
        case ShaderType::SKYBOX: return settings.defaultSkyShader;
        case ShaderType::POINTS: return settings.defaultPointsShader;
        case ShaderType::LINES:  return settings.defaultLinesShader;
        case ShaderType::WATER:  return settings.defaultWaterShader;
        default: return empty;
    }
}

// null for the types without a scene default
static ShaderUniformValues* defaultShaderUniformsField(SceneSettings& settings, ShaderType type){
    switch (type){
        case ShaderType::MESH:   return &settings.defaultMeshShaderUniforms;
        case ShaderType::UI:     return &settings.defaultUIShaderUniforms;
        case ShaderType::SKYBOX: return &settings.defaultSkyShaderUniforms;
        case ShaderType::POINTS: return &settings.defaultPointsShaderUniforms;
        case ShaderType::LINES:  return &settings.defaultLinesShaderUniforms;
        case ShaderType::WATER:  return &settings.defaultWaterShaderUniforms;
        default: return nullptr;
    }
}

void Scene::setDefaultShaderUniforms(ShaderType type, const ShaderUniformValues& values){
    ShaderUniformValues* field = defaultShaderUniformsField(settings, type);
    if (!field)
        return;

    *field = values;
    getSystem<RenderSystem>()->needUpdateDefaultShaderUniforms(type);
}

const ShaderUniformValues& Scene::getDefaultShaderUniforms(ShaderType type) const{
    static const ShaderUniformValues empty;
    switch (type){
        case ShaderType::MESH:   return settings.defaultMeshShaderUniforms;
        case ShaderType::UI:     return settings.defaultUIShaderUniforms;
        case ShaderType::SKYBOX: return settings.defaultSkyShaderUniforms;
        case ShaderType::POINTS: return settings.defaultPointsShaderUniforms;
        case ShaderType::LINES:  return settings.defaultLinesShaderUniforms;
        case ShaderType::WATER:  return settings.defaultWaterShaderUniforms;
        default: return empty;
    }
}

void Scene::setDefaultShaderUniform(ShaderType type, const std::string& name, const Vector4& value){
    ShaderUniformValues* field = defaultShaderUniformsField(settings, type);
    if (!field)
        return;
    ShaderUniforms::set(*field, name, value);
    getSystem<RenderSystem>()->needUpdateDefaultShaderUniforms(type);
}

void Scene::setDefaultShaderUniform(ShaderType type, const std::string& name, const Vector3& value){
    setDefaultShaderUniform(type, name, Vector4(value.x, value.y, value.z, 0.0f));
}

void Scene::setDefaultShaderUniform(ShaderType type, const std::string& name, const Vector2& value){
    setDefaultShaderUniform(type, name, Vector4(value.x, value.y, 0.0f, 0.0f));
}

void Scene::setDefaultShaderUniform(ShaderType type, const std::string& name, float value){
    setDefaultShaderUniform(type, name, Vector4(value, 0.0f, 0.0f, 0.0f));
}

Vector4 Scene::getDefaultShaderUniform(ShaderType type, const std::string& name) const{
    return ShaderUniforms::get(getDefaultShaderUniforms(type), name);
}

bool Scene::removeDefaultShaderUniform(ShaderType type, const std::string& name){
    ShaderUniformValues* field = defaultShaderUniformsField(settings, type);
    if (!field || !ShaderUniforms::remove(*field, name))
        return false;

    getSystem<RenderSystem>()->needUpdateDefaultShaderUniforms(type);
    return true;
}

const ShaderUniformValues* Scene::getInheritedShaderUniforms(ShaderType type, const std::string& shader) const{
    if (!shader.empty() || getDefaultCustomShader(type).empty())
        return nullptr;

    return &getDefaultShaderUniforms(type);
}

const std::vector<PostProcessPass>& Scene::getPostProcessPasses() const{
    return settings.postProcess;
}

void Scene::setPostProcessPasses(const std::vector<PostProcessPass>& passes){
    // only uniform values changed: keep the compiled chain
    bool sameChain = passes.size() == settings.postProcess.size();
    for (size_t i = 0; sameChain && i < passes.size(); i++){
        sameChain = passes[i].shader == settings.postProcess[i].shader &&
                    passes[i].enabled == settings.postProcess[i].enabled &&
                    ShaderTextures::equals(passes[i].textures, settings.postProcess[i].textures);
    }

    settings.postProcess = passes;

    if (sameChain){
        getSystem<RenderSystem>()->needUpdatePostProcessUniforms();
    }else{
        getSystem<RenderSystem>()->needReloadPostProcess();
    }
}

void Scene::setPostProcessUniform(unsigned int index, const std::string& name, const Vector4& value){
    if (index >= settings.postProcess.size()){
        Log::error("Post-process pass %u does not exist, cannot set uniform '%s'", index, name.c_str());
        return;
    }

    ShaderUniforms::set(settings.postProcess[index].uniforms, name, value);
    getSystem<RenderSystem>()->needUpdatePostProcessUniforms();
}

void Scene::setPostProcessUniform(unsigned int index, const std::string& name, const Vector3& value){
    setPostProcessUniform(index, name, Vector4(value.x, value.y, value.z, 0.0f));
}

void Scene::setPostProcessUniform(unsigned int index, const std::string& name, const Vector2& value){
    setPostProcessUniform(index, name, Vector4(value.x, value.y, 0.0f, 0.0f));
}

void Scene::setPostProcessUniform(unsigned int index, const std::string& name, float value){
    setPostProcessUniform(index, name, Vector4(value, 0.0f, 0.0f, 0.0f));
}

Vector4 Scene::getPostProcessUniform(unsigned int index, const std::string& name) const{
    if (index >= settings.postProcess.size())
        return Vector4::ZERO;

    return ShaderUniforms::get(settings.postProcess[index].uniforms, name);
}

bool Scene::removePostProcessUniform(unsigned int index, const std::string& name){
    if (index >= settings.postProcess.size())
        return false;

    if (!ShaderUniforms::remove(settings.postProcess[index].uniforms, name))
        return false;

    getSystem<RenderSystem>()->needUpdatePostProcessUniforms();
    return true;
}

void Scene::setPostProcessTexture(unsigned int index, const std::string& name, const Texture& texture){
    if (index >= settings.postProcess.size()){
        Log::error("Post-process pass %u does not exist, cannot set texture '%s'", index, name.c_str());
        return;
    }

    ShaderTextures::set(settings.postProcess[index].textures, name, texture);
    getSystem<RenderSystem>()->needReloadPostProcess();
}

Texture Scene::getPostProcessTexture(unsigned int index, const std::string& name) const{
    if (index >= settings.postProcess.size())
        return Texture();

    return ShaderTextures::get(settings.postProcess[index].textures, name);
}

void Scene::setPostProcessPassEnabled(unsigned int index, bool enabled){
    if (index >= settings.postProcess.size()){
        Log::error("Post-process pass %u does not exist, cannot enable it", index);
        return;
    }
    if (settings.postProcess[index].enabled == enabled)
        return;

    settings.postProcess[index].enabled = enabled;
    getSystem<RenderSystem>()->needReloadPostProcess();
}

bool Scene::isPostProcessPassEnabled(unsigned int index) const{
    if (index >= settings.postProcess.size())
        return false;

    return settings.postProcess[index].enabled;
}

bool Scene::canReceiveUIEvents(){
    switch (this->uiEventState) {
        case UIEventState::ENABLED:
            return true;
        case UIEventState::DISABLED:
            return false;
        case UIEventState::NOT_SET:
        default:
            Signature cameraSignature = getSignature(getCamera());
            if (cameraSignature.test(getComponentId<CameraComponent>())){
                return getComponent<CameraComponent>(getCamera()).type == CameraType::CAMERA_UI;
            }

            return false;
    }
}

UIEventState Scene::getEnableUIEvents() const{
    return this->uiEventState;
}

void Scene::setEnableUIEvents(UIEventState enableUIEvents){
    this->uiEventState = enableUIEvents;
}

void Scene::enableUIEvents(){
    this->uiEventState = UIEventState::ENABLED;
}

bool Scene::isEnableUIEvents() const{
    return this->uiEventState != UIEventState::DISABLED;
}

void Scene::setEnableUIEvents(bool enableUIEvents){
    this->uiEventState = enableUIEvents ? UIEventState::ENABLED : UIEventState::DISABLED;
}

void Scene::load(){
    if (camera == NULL_ENTITY){
        camera = createDefaultCamera();
    }

    for (auto const &pair: systems) {
        if (Engine::isViewLoaded()){
            pair.second->load();
        }
    }
}

void Scene::prepareScripts(){
    getSystem<MeshSystem>()->prepareBounds();
    getSystem<RenderSystem>()->updateTransforms();
    getSystem<RenderSystem>()->updateWorldBounds();
}

void Scene::prepareScripts(const std::vector<Entity>& entities){
    getSystem<MeshSystem>()->prepareBounds(entities);
    getSystem<RenderSystem>()->updateTransforms(entities);
    getSystem<RenderSystem>()->updateWorldBounds(entities);
}

void Scene::destroy(){
    for (auto const& pair : systems){
        pair.second->destroy();
    }
}

void Scene::draw(){
    for (auto const& pair : systems){
        pair.second->draw();
    }
}


void Scene::update(double dt){
    updateBeforePostUpdate(dt);
    updateAfterPostUpdate(dt);
}

void Scene::updateBeforePostUpdate(double dt){
    for (size_t i = 0; i < postUpdateSystem; i++){
        systems[i].second->update(dt);
    }
}

void Scene::updateAfterPostUpdate(double dt){
    for (size_t i = postUpdateSystem; i < systems.size(); i++){
        systems[i].second->update(dt);
    }
}

void Scene::fixedUpdate(double dt){
    for (auto const& pair : systems){
        pair.second->fixedUpdate(dt);
    }
}

void Scene::updateCameraSize(){
    getSystem<RenderSystem>()->updateCameraSize(getCamera());
    if (viewCamera != NULL_ENTITY && viewCamera != camera){
        getSystem<RenderSystem>()->updateCameraSize(viewCamera);
    }
}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SCENE_H
#define SCENE_H

#include "Entity.h"
#include "SubSystem.h"
#include "EntityRegistry.h"
#include "Export.h"
#include "SceneSettings.h"
#include "render/Render.h"
#include "math/Vector2.h"
#include "shader/ShaderParameters.h"
#include <string>
#include <unordered_map>
#include <vector>


namespace doriax{

    class Camera;

    // LightState, ShadowQuality and ToneMapping live in SceneSettings.h (they are scene-setting types).

    enum class UIEventState {
        NOT_SET,
        ENABLED,
        DISABLED
    };

    class DORIAX_API Scene : public EntityRegistry {
    private:

        Entity camera;
        Entity defaultCamera;
        Entity viewCamera;

        // All persistent scene configuration lives here (defaults from SceneSettings). The
        // public getters/setters below delegate to it, keeping the side effects (shader
        // reloads) and color-space conversions that can't live in a plain-data struct.
        // Gravity's live value stays in PhysicsSystem; settings.gravity* is only the default.
        SceneSettings settings;

        // runtime, never saved
        float timeScale = 1.0f;

        // runtime shader parameters, never saved
        ShaderUniformValues runtimeShaderParameters;
        std::unordered_map<Entity, ShaderUniformValues> viewShaderParameters;
        ShaderUniformValues mainViewShaderParameters;
        WindParameterProvider windProvider;
        // saved and runtime scene values merged
        ShaderParameterTable shaderParameterTable;
        bool needUpdateShaderParameterTable;

        UIEventState uiEventState;

        std::vector<std::pair<std::string, std::shared_ptr<SubSystem>>> systems;
        // the first system updated after onPostUpdate
        size_t postUpdateSystem;

#ifndef DORIAX_NO_SPLASH
        friend class SceneManager;
        struct Overlay {};
        explicit Scene(Overlay);
        bool overlay = false;
#else
        static constexpr bool overlay = false;
#endif
        void initDefaults();

        void init();
        Entity createDefaultCamera();
        void endScriptEvents(Entity entity);

        // Engine::onPostUpdate runs between these two
        void updateBeforePostUpdate(double dt);
        void updateAfterPostUpdate(double dt);

        friend class Engine;

    protected:

        void onComponentAdded(Entity entity, ComponentId componentId) override {
            for (auto const& pair : systems) {
                pair.second->onComponentAdded(entity, componentId);
            }
        }

        void onComponentRemoved(Entity entity, ComponentId componentId) override {
            if (componentId == getComponentId<ScriptComponent>()) {
                endScriptEvents(entity);
            }
            for (auto const& pair : systems) {
                pair.second->onComponentRemoved(entity, componentId);
            }
        }

        void onEntityDestroyed(Entity entity, Signature signature) override {
            if (signature.test(getComponentId<ScriptComponent>())) {
                endScriptEvents(entity);
            }
            if (entity == viewCamera) {
                viewCamera = NULL_ENTITY;
            }
            viewShaderParameters.erase(entity);
            // its ids found once, not a test of every bit per system
            ComponentId ids[Signature().size()];
            size_t count = 0;
            for (size_t id = 0; id < signature.size(); id++) {
                if (signature[id]) {
                    ids[count++] = static_cast<ComponentId>(id);
                }
            }
            for (auto const& pair : systems) {
                for (size_t i = 0; i < count; i++) {
                    pair.second->onComponentRemoved(entity, ids[i]);
                }
            }
        }

    public:

        Scene();
        Scene(EntityPool defaultPool);
        virtual ~Scene();

        void load();
        // world poses and boxes a script reads in init()
        void prepareScripts();
        // the same for entities a running scene gets, as a bundle's
        void prepareScripts(const std::vector<Entity>& entities);
        void destroy();
        void draw();
        void update(double dt);
        void fixedUpdate(double dt);

        void removeSubscriptionsByTag(const std::string& substring);

        void updateCameraSize();

        void setCamera(Camera* camera);
        void setCamera(Entity camera);
        Entity getCamera() const;

        // draws from this camera while getCamera() keeps the game one
        void setViewCamera(Entity camera);
        Entity getRenderCamera() const;

        void setBackgroundColor(Vector4 color);
        void setBackgroundColor(float red, float green, float blue);
        void setBackgroundColor(float red, float green, float blue, float alpha);
        Vector4 getBackgroundColor() const;

        void setShadowQuality(ShadowQuality quality);
        ShadowQuality getShadowQuality() const;

        void setClusteredLighting(bool enabled);
        bool isClusteredLighting() const;
        bool isClusteredLightingActive();

        void setComputeSkinning(bool enabled);
        bool isComputeSkinning() const;

        void setMeshLodEnabled(bool enabled);
        bool isMeshLodEnabled() const;

        void setMeshLodThreshold(float pixels);
        float getMeshLodThreshold() const;

        void setDepthPrepassEnabled(bool enabled);
        bool isDepthPrepassEnabled() const;

        void setGTAOEnabled(bool gtaoEnabled);
        bool isGTAOEnabled() const;

        void setGTAORadius(float radius);
        float getGTAORadius() const;

        void setGTAOIntensity(float intensity);
        float getGTAOIntensity() const;

        void setGTAOThinOccluders(float thinOccluders);
        float getGTAOThinOccluders() const;

        void setGTAOHalfResolution(bool halfResolution);
        bool isGTAOHalfResolution() const;

        void setGTAODebug(bool debug);
        bool isGTAODebug() const;

        // the SSAO names of the GTAO settings, removed in a later version
        [[deprecated("use setGTAOEnabled")]] void setSSAOEnabled(bool enabled){ setGTAOEnabled(enabled); }
        [[deprecated("use isGTAOEnabled")]] bool isSSAOEnabled() const{ return isGTAOEnabled(); }
        [[deprecated("use setGTAORadius")]] void setSSAORadius(float radius){ setGTAORadius(radius); }
        [[deprecated("use getGTAORadius")]] float getSSAORadius() const{ return getGTAORadius(); }
        [[deprecated("use setGTAOIntensity")]] void setSSAOIntensity(float intensity){ setGTAOIntensity(intensity); }
        [[deprecated("use getGTAOIntensity")]] float getSSAOIntensity() const{ return getGTAOIntensity(); }
        [[deprecated("use setGTAOHalfResolution")]] void setSSAOHalfResolution(bool halfResolution){ setGTAOHalfResolution(halfResolution); }
        [[deprecated("use isGTAOHalfResolution")]] bool isSSAOHalfResolution() const{ return isGTAOHalfResolution(); }
        [[deprecated("use setGTAODebug")]] void setSSAODebug(bool debug){ setGTAODebug(debug); }
        [[deprecated("use isGTAODebug")]] bool isSSAODebug() const{ return isGTAODebug(); }
        [[deprecated("GTAO has no bias")]] void setSSAOBias(float){}
        [[deprecated("GTAO has no bias")]] float getSSAOBias() const{ return 0.0f; }

        // runtime values of "#pragma scene Collection.name" parameters, over the saved defaults
        void setShaderParameter(const std::string& collection, const std::string& name, const Vector4& value);
        void setShaderParameter(const std::string& collection, const std::string& name, const Vector3& value);
        void setShaderParameter(const std::string& collection, const std::string& name, const Vector2& value);
        void setShaderParameter(const std::string& collection, const std::string& name, float value);
        Vector4 getShaderParameter(const std::string& collection, const std::string& name) const;
        bool clearShaderParameter(const std::string& collection, const std::string& name);

        // saved with the scene, by "Collection.name"
        void setShaderParameterDefaults(const ShaderUniformValues& values);
        const ShaderUniformValues& getShaderParameterDefaults() const;
        // drops every runtime scene and view value, and the wind travel
        void resetRuntimeShaderParameters();

        // runtime values of "#pragma view Collection.name" parameters for one camera
        void setViewShaderParameter(Entity camera, const std::string& collection, const std::string& name, const Vector4& value);
        void setViewShaderParameter(Entity camera, const std::string& collection, const std::string& name, const Vector3& value);
        void setViewShaderParameter(Entity camera, const std::string& collection, const std::string& name, const Vector2& value);
        void setViewShaderParameter(Entity camera, const std::string& collection, const std::string& name, float value);
        Vector4 getViewShaderParameter(Entity camera, const std::string& collection, const std::string& name) const;
        bool clearViewShaderParameter(Entity camera, const std::string& collection, const std::string& name);

        // runtime view values of whichever camera renders the scene
        void setMainViewShaderParameter(const std::string& collection, const std::string& name, const Vector4& value);
        void setMainViewShaderParameter(const std::string& collection, const std::string& name, const Vector3& value);
        void setMainViewShaderParameter(const std::string& collection, const std::string& name, const Vector2& value);
        void setMainViewShaderParameter(const std::string& collection, const std::string& name, float value);
        Vector4 getMainViewShaderParameter(const std::string& collection, const std::string& name) const;
        bool clearMainViewShaderParameter(const std::string& collection, const std::string& name);

        void updateShaderParameters(double dt, bool paused);
        const ShaderParameterTable& getShaderParameterTable();
        void resolveViewShaderParameters(Entity camera, ShaderParameterTable& table);

        void setSSREnabled(bool ssrEnabled);
        bool isSSREnabled() const;

        void setSSRMaxDistance(float maxDistance);
        float getSSRMaxDistance() const;

        void setSSRThickness(float thickness);
        float getSSRThickness() const;

        void setSSRMaxSteps(int maxSteps);
        int getSSRMaxSteps() const;

        void setSSRIntensity(float intensity);
        float getSSRIntensity() const;

        void setSSRBlur(float blur);
        float getSSRBlur() const;

        void setSSRDebugMode(int mode);
        int getSSRDebugMode() const;

        void setBloomEnabled(bool bloomEnabled);
        bool isBloomEnabled() const;

        void setBloomThreshold(float threshold);
        float getBloomThreshold() const;

        void setBloomKnee(float knee);
        float getBloomKnee() const;

        void setBloomIntensity(float intensity);
        float getBloomIntensity() const;

        void setBloomRadius(float radius);
        float getBloomRadius() const;

        void setHDREnabled(bool hdrEnabled);
        bool isHDREnabled() const;

        void setExposure(float exposure);
        float getExposure() const;

        void setGTAOFilterPath(FilterPath path);
        FilterPath getGTAOFilterPath() const;

        void setBloomFilterPath(FilterPath path);
        FilterPath getBloomFilterPath() const;

        void setToneMapping(ToneMapping toneMapping);
        ToneMapping getToneMapping() const;

        void setFixedResolutionEnabled(bool fixedResolutionEnabled);
        bool isFixedResolutionEnabled() const;

        void setFixedResolutionWidth(unsigned int width);
        unsigned int getFixedResolutionWidth() const;

        void setFixedResolutionHeight(unsigned int height);
        unsigned int getFixedResolutionHeight() const;

        void setFixedResolutionSize(unsigned int width, unsigned int height);

        void setFixedResolutionFilter(TextureFilter filter);
        TextureFilter getFixedResolutionFilter() const;

        void setFixedResolutionIntegerScale(bool integerScale);
        bool isFixedResolutionIntegerScale() const;

        void setFixedResolutionSmoothScroll(bool smoothScroll);
        bool isFixedResolutionSmoothScroll() const;

        // share of the view, in place of the size in pixels; 0 goes back to the size
        void setFixedResolutionScale(float scale);
        float getFixedResolutionScale() const;

        void setLightState(LightState state);
        LightState getLightState() const;

        void setGlobalIllumination(float intensity, Vector3 color);
        void setGlobalIllumination(float intensity);
        void setGlobalIllumination(Vector3 color);

        float getGlobalIlluminationIntensity() const;
        Vector3 getGlobalIlluminationColor() const;
        Vector3 getGlobalIlluminationColorLinear() const;

        void setSkyLighting(float intensity, Vector3 color);
        void setSkyLighting(float intensity);
        void setSkyLighting(Vector3 color);

        float getSkyLightingIntensity() const;
        Vector3 getSkyLightingColor() const;
        Vector3 getSkyLightingColorLinear() const;

        void setAmbientLight2D(float intensity, Vector3 color);
        void setAmbientLight2D(float intensity);
        void setAmbientLight2D(Vector3 color);

        float getAmbientLight2DIntensity() const;
        Vector3 getAmbientLight2DColor() const;
        Vector3 getAmbientLight2DColorLinear() const;

        void setShadow2DQuality(ShadowQuality quality);
        ShadowQuality getShadow2DQuality() const;

        // convenience forwarders to PhysicsSystem gravity
        Vector2 getGravity2D() const;
        void setGravity2D(Vector2 gravity);
        void setGravity2D(float x, float y);

        Vector3 getGravity3D() const;
        void setGravity3D(Vector3 gravity);
        void setGravity3D(float x, float y, float z);

        // speed of the physics, actions, particles, water and shader time, 0 stops them
        void setTimeScale(float timeScale);
        float getTimeScale() const;

        // each fixed step blows on the Body2D affected by wind, points per second
        void setWind2DEnabled(bool enabled);
        bool isWind2DEnabled() const;
        void setWind2DVelocity(Vector2 velocity);
        void setWind2DVelocity(float x, float y);
        Vector2 getWind2DVelocity() const;

        void setDefaultMeshShader(const std::string& path);
        const std::string& getDefaultMeshShader() const;

        void setDefaultUIShader(const std::string& path);
        const std::string& getDefaultUIShader() const;

        void setDefaultSkyShader(const std::string& path);
        const std::string& getDefaultSkyShader() const;

        void setDefaultPointsShader(const std::string& path);
        const std::string& getDefaultPointsShader() const;

        void setDefaultLinesShader(const std::string& path);
        const std::string& getDefaultLinesShader() const;

        void setDefaultWaterShader(const std::string& path);
        const std::string& getDefaultWaterShader() const;

        void setDefaultCustomShader(ShaderType type, const std::string& path);
        const std::string& getDefaultCustomShader(ShaderType type) const;

        // parameter values of a default shader, under those of the components inheriting it
        void setDefaultShaderUniforms(ShaderType type, const ShaderUniformValues& values);
        const ShaderUniformValues& getDefaultShaderUniforms(ShaderType type) const;
        void setDefaultShaderUniform(ShaderType type, const std::string& name, const Vector4& value);
        void setDefaultShaderUniform(ShaderType type, const std::string& name, const Vector3& value);
        void setDefaultShaderUniform(ShaderType type, const std::string& name, const Vector2& value);
        void setDefaultShaderUniform(ShaderType type, const std::string& name, float value);
        Vector4 getDefaultShaderUniform(ShaderType type, const std::string& name) const;
        bool removeDefaultShaderUniform(ShaderType type, const std::string& name);
        // inherited values of this shader, null when it has its own
        const ShaderUniformValues* getInheritedShaderUniforms(ShaderType type, const std::string& shader) const;

        // ordered user post-process chain; setting it rebuilds the RenderSystem passes
        // unless only uniform values changed
        const std::vector<PostProcessPass>& getPostProcessPasses() const;
        void setPostProcessPasses(const std::vector<PostProcessPass>& passes);

        // one #pragma param value of a pass; rewrites the value without rebuilding the chain
        void setPostProcessUniform(unsigned int index, const std::string& name, const Vector4& value);
        void setPostProcessUniform(unsigned int index, const std::string& name, const Vector3& value);
        void setPostProcessUniform(unsigned int index, const std::string& name, const Vector2& value);
        void setPostProcessUniform(unsigned int index, const std::string& name, float value);
        Vector4 getPostProcessUniform(unsigned int index, const std::string& name) const;
        bool removePostProcessUniform(unsigned int index, const std::string& name);
        void setPostProcessTexture(unsigned int index, const std::string& name, const Texture& texture);
        Texture getPostProcessTexture(unsigned int index, const std::string& name) const;
        void setPostProcessPassEnabled(unsigned int index, bool enabled);
        bool isPostProcessPassEnabled(unsigned int index) const;

        bool canReceiveUIEvents();

        UIEventState getEnableUIEvents() const;
        void setEnableUIEvents(UIEventState enableUIEvents);
        void enableUIEvents();

        bool isEnableUIEvents() const;
        void setEnableUIEvents(bool enableUIEvents);

        // System methods

        template<typename T>
        std::shared_ptr<T> registerSystem(){
            const char* typeName = typeid(T).name();

            auto it = std::find_if(systems.begin(), systems.end(), [&](const auto& pair) { return pair.first == typeName; });

            assert(it == systems.end() && "Registering system more than once");

            auto system = std::make_shared<T>(this);
            systems.push_back(std::make_pair(typeName, system));
            return system;
        }

        template<typename T>
        std::shared_ptr<T> getSystem(){
            const char* typeName = typeid(T).name();

            auto it = std::find_if(systems.begin(), systems.end(), [&](const auto& pair) { return pair.first == typeName; });

            assert(it != systems.end() && "System not found.");

            return std::dynamic_pointer_cast<T>(it->second);
        }
    };

}

#endif //SCENE_H
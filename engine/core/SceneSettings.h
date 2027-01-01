// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SCENESETTINGS_H
#define SCENESETTINGS_H

#include "render/Render.h"
#include "shader/ShaderUniforms.h"
#include "shader/ShaderTextures.h"
#include "math/Vector2.h"
#include "math/Vector3.h"
#include "math/Vector4.h"
#include <string>
#include <vector>

namespace doriax{

    enum class LightState {
        OFF,
        ON,
        AUTO
    };

    enum class FilterPath {
        AUTO,
        FRAGMENT,
        COMPUTE
    };

    // curve from the scene brightness to the screen
    enum class ToneMapping {
        NONE,     // clips at white
        REINHARD,
        ACES,
        AGX
    };

    // PCF filter quality of shadow edges, uniform-driven (no shader rebuild).
    // 3D shadows (shadowQuality): NONE = 1 tap, LOW = 3x3, MEDIUM = 5x5, HIGH = 7x7.
    // 2D shadows (shadow2DQuality): NONE = 1 tap, LOW = 5, MEDIUM = 9, HIGH = 13 taps
    // along the 1D polar map, smoothing the penumbra set by Light2D shadowSoftness.
    enum class ShadowQuality {
        NONE,   // 1 tap, no filtering (hard edges)
        LOW,
        MEDIUM,
        HIGH
    };

    // One user post-process pass: a shader file whose getColor runs over the scene color.
    // Uniforms and textures hold the values of its #pragma param declarations, by name.
    struct PostProcessPass {
        std::string shader; // project-relative shader file or graph, empty = passthrough
        bool enabled = true;
        ShaderUniformValues uniforms;
        ShaderTextureValues textures;

        // applied by Scene::setPostProcessPasses (Scene::setPostProcessUniform edits a live pass)
        void setUniform(const std::string& name, const Vector4& value) { ShaderUniforms::set(uniforms, name, value); }
        void setUniform(const std::string& name, const Vector3& value) { setUniform(name, Vector4(value.x, value.y, value.z, 0.0f)); }
        void setUniform(const std::string& name, const Vector2& value) { setUniform(name, Vector4(value.x, value.y, 0.0f, 0.0f)); }
        void setUniform(const std::string& name, float value) { setUniform(name, Vector4(value, 0.0f, 0.0f, 0.0f)); }
        Vector4 getUniform(const std::string& name) const { return ShaderUniforms::get(uniforms, name); }
        bool removeUniform(const std::string& name) { return ShaderUniforms::remove(uniforms, name); }
        void setTexture(const std::string& name, const Texture& texture) { ShaderTextures::set(textures, name, texture); }
        Texture getTexture(const std::string& name) const { return ShaderTextures::get(textures, name); }
    };

    // Plain-data scene configuration whose member initializers are the engine's factory
    // defaults. This is the single source of truth for scene-setting defaults: Scene embeds
    // one and delegates its getters/setters to it (keeping side effects and color-space
    // conversions in Scene), and the editor reads a default-constructed SceneSettings to show
    // and reset "default" values without building a full Scene (which owns a physics runtime).
    struct SceneSettings {
        Vector4 backgroundColor = Vector4(0.0, 0.0, 0.0, 1.0); // sRGB
        ShadowQuality shadowQuality = ShadowQuality::LOW;

        bool clusteredLighting = false;
        bool computeSkinning = false;

        // off builds no levels at all; a detail level is drawn once its error projects below this many pixels
        bool meshLodEnabled = false;
        float meshLodThreshold = 1.0f;

        // depth-only pass before the opaque draws; pays off with heavy overdraw
        bool depthPrepassEnabled = false;

        LightState lightState = LightState::AUTO;
        Vector3 globalIllumColor = Vector3(1.0, 1.0, 1.0);    // stored linear
        float globalIllumIntensity = 0.1f;

        // the ambient and reflections a sky gives, not the sky drawn or the fog
        Vector3 skyLightingColor = Vector3(1.0, 1.0, 1.0);    // stored linear
        float skyLightingIntensity = 1.0f;

        // default 1.0 keeps 2D scenes visually unchanged until the user dims it
        Vector3 ambientLight2DColor = Vector3(1.0, 1.0, 1.0); // stored linear
        float ambientLight2DIntensity = 1.0f;
        ShadowQuality shadow2DQuality = ShadowQuality::LOW;

        bool gtaoEnabled = false;
        float gtaoRadius = 0.5f;
        float gtaoIntensity = 1.0f;
        float gtaoThinOccluders = 1.0f;
        bool gtaoHalfResolution = false;
        bool gtaoDebug = false;

        // saved scene shader parameters by "Collection.name"
        ShaderUniformValues shaderParameters;

        bool ssrEnabled = false;
        float ssrMaxDistance = 8.0f;   // max ray length in view-space units
        float ssrThickness = 0.5f;     // depth-compare tolerance (view-space units)
        int ssrMaxSteps = 48;          // linear march sample count
        float ssrIntensity = 1.0f;     // reflection strength multiplier
        float ssrBlur = 0.0f;          // glossy blur past the least a rough surface needs [0..1]
        int ssrDebugMode = 0;          // 0=off,1=reflection,2=normal,3=roughness,4=metallic,5=albedo,6=IBL specular

        // glow around the bright parts of the image, run ahead of the post-process chain
        bool bloomEnabled = false;
        float bloomThreshold = 0.8f;   // linear brightness where the glow starts, 1 is white
        float bloomKnee = 0.5f;        // soft start below the threshold, as a share of it
        float bloomIntensity = 1.0f;   // strength of the glow added over the image
        float bloomRadius = 0.7f;      // 0 keeps the glow tight, 1 spreads it wide

        // float scene color, then exposure and a tone curve before the post-process passes
        bool hdrEnabled = false;
        float exposure = 1.0f;
        FilterPath gtaoFilterPath = FilterPath::AUTO;
        FilterPath bloomFilterPath = FilterPath::AUTO;
        ToneMapping toneMapping = ToneMapping::NONE;

        // Initial physics gravity. The live value is owned by PhysicsSystem (it must be pushed
        // to the Box2D/Jolt worlds on change); this is the default it initializes from.
        Vector2 gravity2D = Vector2(0.0f, -9.81f);
        Vector3 gravity3D = Vector3(0.0f, -9.81f, 0.0f);

        // air pushing every Body2D affected by wind, in points per second
        bool wind2DEnabled = false;
        Vector2 wind2DVelocity = Vector2(0.0f, 0.0f);

        // fixed game resolution: when enabled and this scene is the Engine main scene, the main
        // camera renders into an offscreen framebuffer of this size, upscaled to the view rect
        // by RenderSystem
        bool fixedResolutionEnabled = false;
        unsigned int fixedResolutionWidth = 640;
        unsigned int fixedResolutionHeight = 360;
        TextureFilter fixedResolutionFilter = TextureFilter::NEAREST;
        bool fixedResolutionIntegerScale = false; // upscaled by whole multiples
        bool fixedResolutionSmoothScroll = false; // the camera moves below a pixel
        float fixedResolutionScale = 0; // share of the view, in place of the size in pixels

        // scene default shader files; empty for the built-in
        std::string defaultMeshShader;
        std::string defaultUIShader;
        std::string defaultSkyShader;
        std::string defaultPointsShader;
        std::string defaultLinesShader;
        std::string defaultWaterShader;

        // parameter values of the default shaders, under the inheriting components' own
        ShaderUniformValues defaultMeshShaderUniforms;
        ShaderUniformValues defaultUIShaderUniforms;
        ShaderUniformValues defaultSkyShaderUniforms;
        ShaderUniformValues defaultPointsShaderUniforms;
        ShaderUniformValues defaultLinesShaderUniforms;
        ShaderUniformValues defaultWaterShaderUniforms;

        // ordered user post-process chain (main camera only), applied after SSR
        std::vector<PostProcessPass> postProcess;
    };

}

#endif //SCENESETTINGS_H

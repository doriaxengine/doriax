// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef WATER_COMPONENT_H
#define WATER_COMPONENT_H

#include "buffer/InterleavedBuffer.h"
#include "buffer/IndexBuffer.h"
#include "math/AABB.h"
#include "math/Matrix4.h"
#include "math/Vector2.h"
#include "math/Vector3.h"
#include "render/ObjectRender.h"
#include "render/ShaderRender.h"
#include "render/TextureRender.h"
#include "shader/ShaderParameters.h"
#include "shader/ShaderTextures.h"
#include "texture/Texture.h"
#include "util/Color.h"
#include "component/Transform.h"
#include <memory>
#include <string>
#include <vector>

#define WATER_WAVE_COUNT 4
#define WATER_SHORTEST_WAVE 0.24f // of the wave length
#define WATER_WAVE_CELLS 3.5f // grid cells a wave needs to move the surface at its full height
#define MAX_WATER_SUBDIVISIONS 512
#define WATER_WAKE_MAP_SIZE 256

namespace doriax{

    class WaterShore;
    class WaterSpectrum;

    enum class WaterWaveType{
        SIMPLE,
        OCEAN
    };

    // a run of indices of the adaptive grid
    struct WaterGridBlock{
        unsigned int first = 0;
        unsigned int count = 0;
        unsigned int ring = 0;
        int16_t minX = 0; // in cells from the middle of the ring
        int16_t minZ = 0;
        int16_t maxX = 0;
        int16_t maxZ = 0;
    };

    // Water surface at the entity height, with its waves in world space so the
    // transform never stretches them
    struct DORIAX_API WaterComponent{
        bool loaded = false;
        bool loadCalled = false;

        InterleavedBuffer buffer;
        IndexBuffer indices;
        unsigned int indexCount = 0;
        // size and cells the grid was built with
        Vector2 gridSize = Vector2(0.0f, 0.0f);
        unsigned int gridCells = 0;
        unsigned int gridRings = 0; // 0 = plain grid
        std::vector<WaterGridBlock> gridBlocks;
        float cellSize = 0.0f; // of the longest side, in world units
        AABB aabb;
        AABB worldAABB;

        ObjectRender render;
        std::shared_ptr<ShaderRender> shaderRender;
        uint32_t shaderProperties = 0;
        // .glsl file with the shader hooks, the scene default when empty
        std::string shader;
        uint16_t customShaderId = 0;
        int slotVSParams = -1;
        int slotFSParams = -1;
        int slotFSLighting = -1;
        int slotFSFog = -1;
        ShaderType colorShaderType = ShaderType::WATER;
        int slotFSVolume = -1;
        int slotFSShadows = -1;
        // values of the shader's declared parameters, by name
        ShaderUniformValues shaderUniforms;
        ShaderTextureValues shaderTextures;
        bool needUpdateShaderUniforms = false;
        ShaderParameterBlock paramsVS;
        ShaderParameterBlock paramsFS;

        // the fullscreen fade seen from inside, loaded with the water while underwater is on
        bool underwaterLoaded = false;
        ObjectRender underwaterRender;
        std::shared_ptr<ShaderRender> underwaterShader;
        // the water's shader file, built for the fade
        uint16_t customUnderwaterShaderId = 0;
        int slotUnderwaterParams = -1;
        ShaderParameterBlock underwaterParamsVS;
        ShaderParameterBlock underwaterParamsFS;

        Vector2 size = Vector2(50.0f, 50.0f);
        unsigned int subdivisions = 128;
        bool adaptiveGrid = false; // rings of cells around each camera

        Vector3 shallowColor = Color::sRGBToLinear(Vector3(0.20f, 0.62f, 0.62f)); // linear color
        Vector3 deepColor = Color::sRGBToLinear(Vector3(0.02f, 0.13f, 0.22f)); // linear color
        float depthFade = 3.0f; // depth where the deep color takes over

        WaterWaveType waveType = WaterWaveType::SIMPLE;
        float waveHeight = 0.2f;
        float waveLength = 6.0f; // of the longest wave, or an ocean's main ones
        float maxWaveLength = 0.0f; // an ocean's length can grow to it without a jump
        float waveSpeed = 1.0f;
        float waveDirection = 0.0f; // around Y, 0 = +X
        float waveSteepness = 0.6f; // 0 = round, 1 = sharp crests
        float waveSpread = 0.5f; // of an ocean, 0 = one direction, 1 = all
        unsigned int waveResolution = 128; // of an ocean's maps
        float surfHeight = 0.0f; // waves that break on the beaches, 0 = none
        float surfPeriod = 6.0f; // seconds between them
        uint32_t groundMask = 0; // layers of beach meshes, terrains always count

        Texture normalTexture; // built-in ripples when empty
        float normalScale = 4.0f; // world size of one tile
        float normalStrength = 0.4f;
        float rippleSpeed = 0.3f;

        float reflectivity = 1.0f;
        float specularIntensity = 1.0f;
        float roughness = 0.06f;

        Vector3 foamColor = Vector3(1.0f, 1.0f, 1.0f); // linear color
        Texture foamTexture; // white stays the longest, built-in cells when empty
        float foamScale = 1.0f; // world size of one tile
        float shoreFoam = 0.4f; // depth covered by shore foam
        float crestFoam = 0.15f; // whitecaps, 0 = none

        bool receiveShadows = true;
        bool depthEffects = true; // shore foam and depth tint from the scene depth
        bool planarReflection = false;
        float reflectionDistortion = 0.04f;
        uint32_t reflectionCullMask = DEFAULT_CULL_MASK; // layers the reflection draws
        bool refraction = true; // the scene behind is seen through, bent and absorbed
        float refractionDistortion = 0.03f;
        float caustics = 0.5f; // sunlight patterns on the floor seen through, 0 = off
        float causticsScale = 2.0f; // world size of one pattern cell
        bool underwater = true; // a camera inside sees the scene fade into the water
        bool buoyancy = true; // floats the dynamic bodies that have Body3D buoyancy
        float buoyancyDepth = 0.0f; // how far below the surface they still float, 0 = no bottom
        float wakeArea = 64.0f; // world size of the wake map around the camera
        float wakeFade = 8.0f; // seconds a wake takes to fade

        // wake map built by RenderSystem, each world texel at its position modulo the size
        TextureRender wakeTexture; // r = foam, g = wave height
        std::vector<float> wakeFoam;
        std::vector<float> wakeWaves;
        std::vector<unsigned char> wakeTexels;
        int wakeOrigin[2] = {0, 0}; // world texel at the map corner
        float wakeTexelSize = 0.0f;
        bool wakeActive = false;
        bool wakeEmpty = false; // the last map built was all zero
        bool wakeNeedUpload = false;

        // an ocean's waves and their maps
        std::shared_ptr<WaterSpectrum> spectrum;
        TextureRender spectrumTexture;
        int spectrumTextureSize = 0;
        float spectrumTime = 0.0f;

        // the beaches around the camera and their maps
        std::shared_ptr<WaterShore> shore;
        TextureRender shoreTexture;
        uint64_t groundSignature = 0;
        float groundTime = 0.0f; // to the next check
        float surfTime = 0.0f; // into the last wave
        unsigned int surfWave = 0;

        // advanced by RenderSystem::advanceWaters() at the end of each frame
        float wavePhase[WATER_WAVE_COUNT] = {0.0f, 0.0f, 0.0f, 0.0f};
        Vector2 rippleOffset[2] = {Vector2(0.0f, 0.0f), Vector2(0.0f, 0.0f)};
        float crestTravel = 0.0f; // whitecap travel in wavelengths
        float time = 0.0f;
        float pendingTime = 0.0f; // update time not applied yet

        Matrix4 reflectionViewProjection;
        std::shared_ptr<TextureRender> defaultNormalMap;

        bool needUpdateTexture = false;
        bool needReload = false;
    };

}

#endif //WATER_COMPONENT_H

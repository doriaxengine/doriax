// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef RENDERSYSTEM_H
#define RENDERSYSTEM_H

#include "SubSystem.h"
#include "component/MeshComponent.h"
#include "component/InstancedMeshComponent.h"
#include "component/ModelComponent.h"
#include "component/SkyComponent.h"
#include "component/WaterComponent.h"
#include "component/WaterExclusionComponent.h"
#include "component/ReflectionProbeComponent.h"
#include "component/UILayoutComponent.h"
#include "component/UIComponent.h"
#include "component/ImageComponent.h"
#include "component/ScrollViewComponent.h"
#include "component/CameraComponent.h"
#include "component/LightComponent.h"
#include "component/PointsComponent.h"
#include "component/LinesComponent.h"
#include "component/TerrainComponent.h"
#include "component/FogComponent.h"
#include "component/TextComponent.h"
#include "component/TilemapComponent.h"
#include "component/SpriteComponent.h"
#include "component/Transform.h"
#include "render/ObjectRender.h"
#include "render/CameraRender.h"
#include "render/BufferRender.h"
#include "render/ComputeRender.h"
#include "render/FramebufferRender.h"
#include "shader/ShaderBuildTypes.h"
#include "buffer/ExternalBuffer.h"
#include "ecs/SparseArray.h"
#include "Engine.h"
#include <map>
#include <set>
#include <array>
#include <memory>
#include <queue>
#include <climits>
#include <string>
#include <unordered_map>

// local reflection probes the SSR composite rebuilds per view (composite.frag)
#define SSR_PROBE_SLOTS 4
// half-size levels of the bloom chain at most; the smallest stays about 8 pixels high
#define BLOOM_MAX_LEVELS 8

namespace doriax{
	// mirrored by the u_fs_lighting block of mesh.frag and water.frag
	typedef struct fs_lighting_t {
	    Vector4 direction_range[MAX_LIGHTS];
	    Vector4 color_intensity[MAX_LIGHTS];
	    Vector4 position_type[MAX_LIGHTS];
	    Vector4 inCon_ouCon_shadows_cascades[MAX_LIGHTS];
	    Vector4 spotUp_maskAspect[MAX_LIGHTS]; // world up.xyz; w > 0 means a ready mask and stores its width/height
		Vector4 eyePos;
		Vector4 cameraDir; // xyz = camera backward axis, w = 3D shadow PCF tap radius
		Vector4 globalIllum; //global illumination
		Vector4 envColor; //environment color.rgb (linear) and environment rotation.w (radians)
		Vector4 viewportInfo; //1.0/viewportSize.xy in .xy (used by USE_GTAO)
		Vector4 viewportOrigin; //where the color pass starts in gl_FragCoord.xy (used by USE_GTAO), number of lights in .z
	} fs_lighting_t;

	typedef struct fs_lighting2d_t {
	    Vector4 position_range[MAX_LIGHTS_2D];   // xy = world pos, z = height, w = range
	    Vector4 color_intensity[MAX_LIGHTS_2D];  // rgb = color (linear), w = intensity
	    Vector4 falloff_shadow[MAX_LIGHTS_2D];   // x = falloff exp, y = shadow atlas row (-1 = none), z = softness (texels), w = bias
		Vector4 ambient;                         // rgb = ambient2D (linear) * intensity, w = numLights2D
		Vector4 atlasInfo;                       // x = 1/atlasWidth, y = 1/MAX_LIGHTS_2D, z = atlasWidth, w = PCF tap radius
	} fs_lighting2d_t;

	typedef struct fs_terrain_layers_t {
		Vector4 colorFactor[MAX_TERRAIN_LAYERS]; // rgb = linear tint, w = 1 on a PBR layer
		Vector4 uvTransform[MAX_TERRAIN_LAYERS]; // xy = detail tiling scale, zw = offset
		Vector4 surface[MAX_TERRAIN_LAYERS];     // roughness, metallic, normal strength, occlusion strength
		Vector4 slices[MAX_TERRAIN_LAYERS];      // color, normal and packed surface slice (-1 = none), w = height scale
	} fs_terrain_layers_t;

	typedef struct fs_reflection_probe_t {
		Vector4 position_weight; // xyz = capture position, w = local probe blend weight
		Vector4 boxMin_intensity; // xyz = influence AABB min, w = intensity
		Vector4 boxMax_lod;       // xyz = influence AABB max, w = max available mip LOD
	} fs_reflection_probe_t;

	typedef struct fs_probe_filter_t {
		Vector4 params; // x = roughness, y = cube face, z = samples (taps per side when downsampling), w = 1 to downsample, 2 for irradiance
		Vector4 source; // x = destination level size, y = source base size, z = source mip count
	} fs_probe_filter_t;

	typedef struct fs_sky_t {
		Vector4 color;        // sRGB
		Vector4 sunDirection; // toward the strongest directional light, in the sky's space; w = 1 with one
		Vector4 sunColor;     // its color times intensity, linear; w = intensity
	} fs_sky_t;

	typedef struct vs_shadow2d_t {
		Vector4 lightPos_range; // xy = light world pos, w = range
		Vector4 offset;         // x = NDC x offset for the polar seam duplication (-2, 0, +2)
	} vs_shadow2d_t;

	typedef struct fs_fog_t {
		Vector4 color_type;
		Vector4 density_start_end;
		Vector4 eye;              // of the pass; w = 1 for a perspective one
		Vector4 forward_skyBlend; // where the pass looks, and how much the fog takes the sky's color
		Vector4 skyEnvironment;   // the sky's tint and rotation, as its lighting maps are read
		Vector4 height;           // base Y, effective falloff, use world distance, orthographic near distance
		Vector4 reflectionPlane;  // world-space oblique near plane, zero for ordinary views
	} fs_fog_t;

	// all shadows of the frame, point lights last
	typedef struct fs_shadows_t {
	    Matrix4 lightViewProjectionMatrix[MAX_SHADOW_ATLAS_SLOTS];
	    Vector4 shadowParams[MAX_SHADOW_ATLAS_SLOTS]; // normalBias in .x, splitBlend in .y, endFade in .z
        Vector4 bias_texSize_nearFar[MAX_SHADOW_ATLAS_SLOTS];
        // xy = atlas origin, zw = atlas scale (directional/spot)
        Vector4 atlasRect[MAX_SHADOW_ATLAS_SLOTS];
        Vector4 pointBias_texSize_nearFar[MAX_POINT_SHADOW_ATLAS_SLOTS];
        // xy = atlas origin, zw = atlas scale (point cube faces)
        Vector4 pointAtlasRect[MAX_POINT_SHADOW_ATLAS_SLOTS];
	} fs_shadows_t;

	typedef struct vs_pbr_t {
		Matrix4 modelMatrix;
		Matrix4 normalMatrix;
		Matrix4 mvpMatrix;
		Vector4 pixelSnap; // as RenderSystem::pixelSnap
	} vs_pbr_t;

	// UI and lines
	typedef struct vs_mvp_t {
		Matrix4 mvpMatrix;
		Vector4 pixelSnap;
	} vs_mvp_t;

	typedef struct vs_rich_text_t {
		Vector4 color;
		Vector4 time;
		Vector4 effects[RichText::MAX_EFFECTS * 2];
	} vs_rich_text_t;

	typedef struct vs_depth_t {
		Matrix4 modelMatrix;
		Matrix4 lightVPMatrix;
		Matrix4 mvpMatrix; // lightVPMatrix * modelMatrix
		Vector4 pixelSnap; // as RenderSystem::pixelSnap
		Vector4 nearClamp; // x = 1 under a directional light
		Matrix4 normalMatrix; // only when hooks read the normal
	} vs_depth_t;

	typedef struct vs_gbuffer_t {
		Matrix4 modelMatrix;
		Matrix4 viewProjectionMatrix;
		Matrix4 normalMatrix;       // view-space normal matrix: transpose(inverse(view*model))
		Vector4 pixelSnap;          // as RenderSystem::pixelSnap
		Matrix4 worldNormalMatrix;  // only when hooks read the normal
	} vs_gbuffer_t;

	typedef struct fs_gbuffer_material_t {
		Vector4 params;             // x = roughness, y = metallic, z = IBL source code / 255, w = alpha cutout
		Vector4 baseColorFactor;
		Vector4 emissiveFactor;     // for a surface hook, w = 1 when unlit
	} fs_gbuffer_material_t;

	typedef struct fs_gtao_t {
		Vector4 params;      // radius, thin occluders, texels per unit at 1, texel y/x in view
		Vector4 screen;      // xy = 1 / depth size, zw = depth texels per AO texel
		Vector4 ndcToView;   // view xy = (ndc * xy + zw) * distance
		Vector4 depthParams; // view z from ndc depth
		Vector4 flags;       // x = G-buffer normal, y = orthographic
	} fs_gtao_t;

	typedef struct fs_gtao_blur_t {
		Vector4 texelSize; // 1.0/textureSize in .xy, intensity in .z
		Vector4 depthParams; // view z from ndc depth
		Vector4 screen;      // as fs_gtao_t
	} fs_gtao_blur_t;

	typedef struct fs_ssr_t {
		Matrix4 projection;
		Matrix4 invProjection;
		Vector4 params; // x=maxDistance, y=thickness, z=intensity, w=maxSteps
		Vector4 misc;   // xy=1/depthTextureSize, z=flip depth<->scene-color Y, w=glossy-blur amount
	} fs_ssr_t;

	typedef struct fs_ssr_blur_t {
		Vector4 params; // xy=one pixel along the pass, z=glossy-blur amount, w=flip G-buffer Y
	} fs_ssr_blur_t;

	typedef struct fs_composite_t {
		Matrix4 invProjection;
		Matrix4 invView;
		Vector4 params;   // x=intensity, y=flip G-buffer Y, z=debug, w=flip destination Y
		Vector4 envColor; // rgb = env color (linear), w = env rotation (radians)
		Vector4 probePosition[SSR_PROBE_SLOTS]; // xyz = capture position
		Vector4 probeBoxMin[SSR_PROBE_SLOTS];   // xyz = influence AABB min, w = intensity
		Vector4 probeBoxMax[SSR_PROBE_SLOTS];   // xyz = influence AABB max, w = max mip LOD
	} fs_composite_t;

	typedef struct fs_blit_t {
		Vector4 params; // x = flip source Y on sample (GL swapchain destination), yzw unused
		Vector4 rect;   // the source part drawn: xy = uv scale, zw = uv offset
	} fs_blit_t;

	typedef struct fs_bloom_down_t {
		Vector4 params;    // xy = source texel size, z = 1 on the first level
		Vector4 threshold; // x = threshold, y = knee width
	} fs_bloom_down_t;

	typedef struct fs_bloom_up_t {
		Vector4 params; // xy = texel size of the smaller level, z = spread or intensity, w = 1 to add the glow over the scene
	} fs_bloom_up_t;

	typedef struct fs_tone_mapping_t {
		Vector4 params; // x = exposure, y = ToneMapping curve
	} fs_tone_mapping_t;

	typedef struct vs_water_t {
		Matrix4 modelMatrix;
		Matrix4 viewProjectionMatrix; // render matrix, Y-flipped for offscreen GL passes
		Vector4 waves[WATER_WAVE_COUNT]; // as in water_waves.glsl or water_spectrum.glsl
		Vector4 params; // x = crest steepness, y = cell size of the plain grid
		Vector4 pixelSnap; // as RenderSystem::pixelSnap
		Vector4 rings;     // xy = eye (cells), z = cell size, w = change to the next size
		Vector4 ringSize;  // xy = half size of the water, z = cells across, 0 = plain grid
		Vector4 surf;      // from here on as in water_surf.glsl, only for the surf
		Vector4 surfTimes;
		Vector4 surfWay;   // xy = wave direction, z = wave height
		Vector4 shoreAreas[3];
	} vs_water_t;

	typedef struct fs_water_t {
		Matrix4 viewProjection;           // logical, finds the scene depth under the fragment
		Matrix4 invViewProjection;        // logical, unprojects the scene depth
		Matrix4 reflectionViewProjection; // logical, of the planar reflection camera
		Vector4 shallowColor;  // rgb = linear color, w = depth fade
		Vector4 deepColor;     // rgb = linear color, w = 1 when the scene depth is valid
		Vector4 foamColor;     // rgb = linear color, w = shore foam depth
		Vector4 ripples;       // x = 1 / tile size, y = strength, z = wave height, w = crest foam
		Vector4 rippleOffsets; // xy = first layer, zw = second layer (tiles)
		Vector4 surface;       // x = reflectivity, y = specular, z = roughness, w = reflection distortion
		Vector4 envColor;      // rgb = sky tint (linear), w = sky rotation (radians)
		Vector4 eyePos;        // xyz = eye of this pass, w = time
		Vector4 flags;         // x = scene lights on, y = IBL ambient available, z = planar reflection, w = eye inside the water
		Vector4 refraction;    // x = distortion, y = 1 when this pass has the scene copy
		Vector4 refractionRect; // xy = view origin, zw = view size, in scene copy uv
		Vector4 caustics;      // x = strength, y = 1 / cell size, z = 1 / foam tile size
		Vector4 waves[WATER_WAVE_COUNT]; // as in vs_water_t
		Vector4 waveScale;     // x = longest wavelength
		Vector4 waveParams;    // x = crest steepness, y = water level
		Vector4 exclusionCount; // x = volumes keeping the water out
		Vector4 exclusionRows[MAX_WATER_EXCLUSIONS * 3]; // world to 0-1 across the volume, three rows each
		Vector4 exclusionShapes[MAX_WATER_EXCLUSIONS];   // x = shape, y = hull map layer
		Vector4 wakeArea;      // xy = world corner of the wake map, z = 1 / its world size, w = 1 when active
		Vector4 wakeParams;    // x = wave slope scale, y = 1 / texels across
		Vector4 surf;          // from here on only for the surf, as in vs_water_t
		Vector4 surfTimes;
		Vector4 shoreAreas[3];
	} fs_water_t;

	typedef struct fs_underwater_t {
		Matrix4 invViewProjection; // logical, unprojects the scene depth
		Vector4 shallowColor;  // rgb = linear color, w = depth fade
		Vector4 deepColor;     // rgb = linear color, w = 1 when the scene depth is valid
		Vector4 light;         // rgb = light reaching the water besides the sky (linear)
		Vector4 envColor;      // rgb = sky tint (linear)
		Vector4 eyePos;        // xyz = eye
		Vector4 sceneRect;     // xy = view origin, zw = view size, in scene copy uv
	} fs_underwater_t;

	typedef struct vs_points_params_t {
		Matrix4 mvpMatrix;
		Vector4 pixelSnap;
		float pointScale;
		float padding[3];
	} vs_points_params_t;

	typedef struct check_load_t {
		Scene* scene;
		Entity entity;
	} check_load_t;

	class DORIAX_API RenderSystem : public SubSystem {
	private:
		enum class TransparentRenderType{
			MESH,
			POINTS,
			UI
		};

		struct TransparentRenderData{
			TransparentRenderType type;
			// the terrain layer uniforms are looked up by entity, so the sorted draw keeps it
			Entity entity;
			MeshComponent* mesh;
			PointsComponent* points;
			InstancedMeshComponent* instmesh;
			TerrainComponent* terrain;
			TilemapComponent* tilemap;
			Transform* transform;
			float depth;
			int order;
			Rect scissor; // of a UI
		};

		// opaque mesh of a 3D pass, drawn front to back so early depth rejects covered fragments
		struct OpaqueRenderData{
			Entity entity;
			MeshComponent* mesh;
			InstancedMeshComponent* instmesh;
			TerrainComponent* terrain;
			TilemapComponent* tilemap;
			Transform* transform;
			float distanceToCamera;
			uint64_t sortKey;
		};

		// water a camera pass draws
		struct WaterRenderData{
			Entity entity;
			WaterComponent* water;
			Transform* transform;
			bool eyeAbove;
		};

		// One merged run of tilemap indices to draw, in elements relative to the
		// submesh index range (see selectTilemapChunks).
		struct TilemapDrawRange{
			unsigned int offset;
			unsigned int count;
		};

		struct TransparentRenderComparison{
			bool operator()(const TransparentRenderData& lhs, const TransparentRenderData& rhs) const{
				// the same depth keeps the scene order
				if (lhs.depth != rhs.depth)
					return lhs.depth < rhs.depth;
				return lhs.order > rhs.order;
			}
		};

		struct SpotMaskAtlasEntry{
			std::string sourceId;
			const std::array<TextureData, 6>* sourceOwner = nullptr;
			const void* sourcePixels = nullptr;
			int width = 0;
			int height = 0;
			float aspect = 1.0f;

			bool empty() const{
				return sourceId.empty();
			}

			bool operator==(const SpotMaskAtlasEntry& other) const{
				return sourceId == other.sourceId &&
					sourceOwner == other.sourceOwner &&
					sourcePixels == other.sourcePixels &&
					width == other.width &&
					height == other.height;
			}
		};

		Scene* scene;

		// visible ranges of the tilemap submesh being drawn, refilled by
		// selectTilemapChunks and consumed by the draw right after it
		std::vector<TilemapDrawRange> tilemapDrawRanges;

		// Editor-only viewport debug override that forces all meshes to render
		// without face culling. Defaults to false and is never set at runtime, so
		// exported games are unaffected.
		bool disableFaceCulling = false;

		std::set<ShaderKey> requestedShaders;

		// editor-only, draws as if the scene had no fog
		bool disableFog = false;

		// editor-only, draws as if the camera were never inside a water
		bool disableUnderwater = false;

		// Editor-only override that suppresses the scene's fixed game resolution
		// (edit-mode viewports render native; play mode re-enables it). Defaults
		// to false and is never set at runtime, so exported games are unaffected.
		bool disableFixedResolution = false;

		// editor-only, holds water and wind while the scene is stopped or paused
		bool animationPaused = false;

		static uint32_t pixelsWhite[64];
		static uint32_t pixelsBlack[64];
		static uint32_t pixelsNormal[64];

		static TextureRender emptyWhite;
		static TextureRender emptyArrayWhite;
		static TextureRender emptyBlack;
		static TextureRender emptyCubeBlack;
		static TextureRender emptyCubeWhite;
		static TextureRender emptyNormal;
		static TextureRender emptyShadowDepth;
		// 1x1 textures kept for their samplers
		static TextureRender shaderSamplers[9];
		// mipmapped copies of textures sampled with another filter
		std::unordered_map<std::string, Texture> levelTextures;
		bool waitingTextures = false;

		static bool emptyTexturesCreated;
		
		bool hasLights;
		bool hasShadows;
		// every light is directional: meshes load the 'Dlo' shader variant
		bool onlyDirectionalLights;
		bool hasFog;
		bool hasFogSky;
		float fogSkyBlend;
		bool hasIBL;
		bool hasReflectionProbes;
		// a water, a mesh or a post-process pass samples the scene depth
		bool hasWaterDepth;
		// meshes whose shader files sample the opaque scene
		std::set<Entity> sceneColorReaders;
		std::set<Entity> sceneDepthReaders;
		bool hasMultipleCameras;
		// extra cameras the last frame drew, to catch the switch back to main only
		bool lastMultiCameraDraw;
		bool capturingReflectionProbe;
		// batch order currently baked into the shared points/instance arrays
		bool lastBatchSort;
		// scene mesh LOD switch the levels were built (or freed) for
		bool lastMeshLodEnabled = false;
		// pipelines the objects were loaded with, to catch a destination change
		uint16_t loadedPipelines;

		// Projected spotlight masks share one horizontal R8 atlas. Each punctual-light
		// array index maps directly to one fixed-size atlas tile.
		TextureRender spotMaskAtlas;
		std::array<SpotMaskAtlasEntry, MAX_LIGHTS> spotMaskAtlasEntries;
		std::vector<unsigned char> spotMaskAtlasPixels;
		bool spotMaskAtlasCreated;

		// one layer per water exclusion hull
		TextureRender waterExclusionMaps;
		int waterExclusionMapLayers;
		bool needUpdateWaterExclusionMaps;

		struct ReflectionProbeRuntime{
			FramebufferRender captureFramebuffer;
			CameraRender capturePass;
			std::shared_ptr<TextureRender> irradianceMap;
			std::shared_ptr<TextureRender> prefilteredMap;
			unsigned int resolution = 0;
			int nextFace = 0;
			float elapsed = 0.0f;
			float retryDelay = 0.0f;
			bool ready = false;
			bool captureInProgress = false;
			bool modeInitialized = false;
			ReflectionProbeMode lastMode = ReflectionProbeMode::STATIC;
			unsigned int observedCaptureRevision = 0;
			Vector3 capturePosition;
			Vector3 capturedPosition;
			bool partial = false; // something was still loading in the capture
			// the capture prefiltered into one roughness per mip level
			TextureRender filteredMap;
			bool needFilter = false;
		};

		std::unordered_map<Entity, std::unique_ptr<ReflectionProbeRuntime>> reflectionProbeRuntimes;

		// box-filtered mip chain of a capture, which its filtered maps sample
		struct EnvironmentChain{
			TextureRender map;
			TextureRender reduced; // scratch target while building the map
			int size = 0;
		};

		// prefilter of the finished captures (probe_filter.frag)
		bool probeFilterLoaded;
		EnvironmentChain probeChain;
		CameraRender probeFilterPassRender;
		ObjectRender probeFilterRender;
		std::shared_ptr<ShaderRender> probeFilterShader;
		fs_probe_filter_t fs_probe_filter;
		int probeFilterSlotParams;

		// a sky drawn by a shader file lights the scene from a capture of itself, filtered as the probes are
		FramebufferRender skyCaptureFramebuffer;
		CameraRender skyCapturePass;
		std::shared_ptr<TextureRender> skyCaptureIrradiance;
		std::shared_ptr<TextureRender> skyCapturePrefiltered;
		std::vector<uint8_t> skyCaptureInputs; // what the sky shader read for the last capture
		std::vector<uint8_t> skyFilterInputs; // and for the one in the lighting maps
		float skyCaptureElapsed;
		int skyFilterPass; // next one of a filter spread over frames, 0 without one
		EnvironmentChain skyChain;
		fs_sky_t fs_sky;

		// Each mirror's reflection camera. Kept here so the authored component stays copiable.
		std::unordered_map<Entity, Entity> mirrorCameras;
		// Main camera position for the instance distance fade: the colour and depth passes must
		// fade against the same point or a shadow outlives its instance.
		Vector3 fadeEyePosition;
		// light component indices in the shader slots, sorted
		std::vector<size_t> activeLights;

		// culled instances of every instanced mesh for one view, uploaded once per frame
		struct InstanceView{
			std::vector<InstanceRenderData> data;
			ExternalBuffer buffer;
			size_t capacity = 0; // bytes of the GPU buffer
			bool needUpload = false;
		};
		InstanceView instanceViews[1 + MAX_SHADOW_ATLAS_SLOTS];
		bool instanceViewsDirty;

		// Consecutive sprites of a color pass that share pipeline and textures are drawn
		// as one: their vertices go to world space and the first sprite's render draws them.
		struct SpriteBatchItem{
			Entity entity;
			MeshComponent* mesh;
			Transform* transform;
		};
		// where a sprite's interleaved vertices keep each attribute
		struct SpriteLayout{
			unsigned int stride = 0;
			size_t positionOffset = 0;
			size_t colorOffset = 0;
			int texcoordOffset = -1;
		};
		// a frustum plane along one axis
		struct AxisPlane{
			int axis;
			float normal;
			float d;
		};
		struct SpriteBatch{
			bool active = false;
			bool depthPrepass = false;
			PipelineType pipType = PIP_DEFAULT;
			CameraComponent* camera = nullptr;
			Transform* cameraTransform = nullptr;
			std::vector<SpriteBatchItem> items;
			MeshComponent* previous = nullptr; // the sprite seen before, to tell when a run starts
			SpriteLayout layout; // of the first sprite, shared by the others
			std::vector<unsigned char> vertices;
			std::vector<uint16_t> indices;
			// planes of this pass, numbered so settled sprites know when their culling still holds
			Plane frustumPlanes[6];
			float farClip = 0;
			uint64_t frustum = 0;
			bool hasAxisPlanes = false; // 2D cameras
			AxisPlane axisPlanes[6] = {};
		};
		SpriteBatch spriteBatch;

		// batch data of a sprite whose mesh did not change, so frames draw it without reading the mesh
		struct SettledSprite{
			Entity entity = NULL_ENTITY;
			uint32_t state = 0;
			unsigned int vertexCount = 0;
			unsigned int indexCount = 0;
			uint32_t settledAt = 0; // in spriteUpdates
			size_t meshIndex = 0; // where its MeshComponent was last found
			float positions[4][3] = {}; // local
			uint16_t indices[6] = {};
			unsigned char vertices[4 * 64]; // world positions, texture rect and color applied
		};
		// equal pipelines, bindings and vertex layout, so its sprites draw as one
		struct SpriteState{
			std::vector<uint32_t> key;
			SpriteLayout layout;
			unsigned int sprites = 0;
		};
		struct SpriteRun{
			Entity entity; // its render object draws the run
			uint32_t state;
			size_t vertexStart;
			size_t indexStart;
			unsigned int indexCount;
		};
		// settled sprites drawn since the last other draw, uploaded together
		struct SpriteSegment{
			std::vector<unsigned char> vertices;
			std::vector<uint16_t> indices;
			std::vector<SpriteRun> runs;
			// drawn from their meshes when the buffers are still too small
			std::vector<std::pair<size_t, Entity>> sprites;
		};
		std::vector<SettledSprite> settledSprites;
		// culling data of settledSprites (same index), apart so a moving camera reads only these
		struct SettledBounds{
			float lo[3] = {};
			float hi[3] = {};
			uint64_t cullFrustum = 0; // the frustum inside was found for, 0 for none
			bool culls = false;
			bool inside = false;
			bool snapped = false; // its settledSnaps entry is for this place
		};
		std::vector<SettledBounds> settledBounds;
		// pixel snap of settledSprites (same index), kept while the camera keeps its pixels and axes
		struct SettledSnap{
			Vector3 offset;
			Vector2 pixel;
			Vector3 right;
			Vector3 up;
		};
		std::vector<SettledSnap> settledSnaps;
		// the settled sprite of each entity, paged as ids only grow
		SparseArray settledIndices;
		std::vector<SpriteState> spriteStates;
		std::vector<uint32_t> freeSpriteStates;
		std::map<std::vector<uint32_t>, uint32_t> spriteStateOf;
		SpriteSegment spriteSegment;
		Signature spriteLoopComponents; // ones the frame loops act on, which keep a sprite unsettled
		uint32_t spriteUpdates = 0;
		bool settledSkippedMVP = false; // the last update left the MVP of settled sprites as it was
		// by entity: how long a sprite written again soon after it settled waits to settle again
		struct SettleWait{
			uint32_t until = 0; // in spriteUpdates
			uint32_t length = 0;
		};
		std::unordered_map<Entity, SettleWait> settleWaits;

		// error a view hides at a distance: threshold * (perUnit * distance + constant)
		struct LodView{
			Vector3 origin;
			float perUnit = 0;   // perspective: units per pixel at distance 1
			float constant = 0;  // orthographic: units per pixel
			float threshold = 1;
			bool enabled = false;
		};
		LodView mainLodView;

		struct ShadowSlot{
			int slot;
			LightComponent* light;
			int cameraIndex;
		};

		// what one pass draws of a mesh
		struct MeshDraw{
			unsigned int instanceCount = 1;
			unsigned int instanceFirst = 0;
			unsigned int lod = 0;
		};
		Entity activeReflectionProbe = NULL_ENTITY;
		fs_reflection_probe_t fs_reflection_probe;

		// 2D light path (Light2DComponent). Deliberately independent of
		// scene->getLightState(): the editor forces LightState::OFF in 2D scenes
		// to keep 3D lights out, but 2D lights must still work there.
		bool hasLights2D;
		bool hasShadows2D;
		int numLights2D;

		// Directional + spot atlas keeps up to 3x3 logical slots, but its physical
		// grid is compacted to the slots used by the current light set.
		FramebufferRender shadowAtlasFramebuffer;
		CameraRender shadowAtlasPassRender;
		unsigned int shadowAtlasSlotResolution;
		int shadowAtlasCols;
		int shadowAtlasRows;
		int shadowAtlasUsedSlots;
		// the casters that can shadow the main view, no planes to skip the test
		struct ShadowReceivers{ Plane planes[18]; int count = 0; };
		ShadowReceivers shadowReceivers[MAX_SHADOW_ATLAS_SLOTS];
		bool needUpdateShadowAtlas;
		bool hasShadowAtlas;

		// separate atlas for point-light cube faces
		FramebufferRender shadowPointAtlasFramebuffer;
		CameraRender shadowPointAtlasPassRender;
		unsigned int shadowPointAtlasSlotResolution;
		bool needUpdateShadowPointAtlas;
		bool hasShadowPointAtlas;

		// 1D polar shadow atlas for 2D lights: width x MAX_LIGHTS_2D, one row per
		// shadow-casting Light2D. Occluder2D segments of the whole scene are merged
		// into one world-space line-list buffer and drawn once per light row.
		FramebufferRender shadow2DAtlasFramebuffer;
		CameraRender shadow2DAtlasPassRender;
		unsigned int shadow2DAtlasWidth;
		bool hasShadow2DAtlas;

		bool occluder2DLoaded;
		ExternalBuffer occluder2DBuffer;
		std::vector<float> occluder2DSegments; // 4 floats per vertex: endpoint xy + other-endpoint xy
		ObjectRender occluder2DRender;
		std::shared_ptr<ShaderRender> shadow2DShader;
		int shadow2DSlotParams;
		unsigned int occluder2DBufferCapacity; // in vertices
		unsigned int occluder2DVertexCount;    // vertices built this frame
		// The same scene
		// can be drawn twice in a frame (e.g. open as a tab AND layered as a child
		// scene), so the upload is flagged in update() and consumed by the first draw
		bool occluder2DNeedUpdateBuffer;

		bool needUpdateShadowBindings;

		fs_lighting_t fs_lighting;
		fs_lighting2d_t fs_lighting2d;
		fs_shadows_t fs_shadows;
		fs_fog_t fs_fog;
		bool heightFogEnabled = false;
		struct {
			Matrix4 viewProjection;
			Vector4 range; // reciprocal axial range, zero outside the main pass
		} fs_volume;
		ComputeRender froxelProgram;
		TextureRender froxelTexture;
		bool froxelReady = false;
		bool froxelFailed = false;
		bool froxelTemporal = false;
		float froxelDistance = 0.0f;
		float froxelAnisotropy = 0.0f;
		FogQuality froxelQuality = FogQuality::LOW;
		void updateFroxels(bool enabled, FogQuality quality);
		// The integrated texture stays bound to materials. Only local light visibility alternates.
		struct FroxelHistory {
			ComputeRender program;
			TextureRender visibility[2];
			bool ready = false;
			bool failed = false;
			unsigned int frame = 0;
			unsigned int lastDraw = 0;
			Entity camera = NULL_ENTITY;
			Entity sun = NULL_ENTITY;
			Matrix4 viewProjection, projection;
			Vector3 eye, forward, direction;
			float extent = 0.0f;
			float cascades = 0.0f;
		} froxelHistory;
		unsigned int froxelDraw = 0;
		void ensureFroxelHistory();
		void destroyFroxelHistory();
		void drawFroxels(Entity cameraEntity, const CameraComponent& camera);
		void destroyFroxels();
		// the camera effect functions see in the pass being drawn
		ShaderEffectView effectView;
		ShaderParameterTable viewParameters;

		// GTAO: per-frame fullscreen passes for the main camera. The depth pre-pass
		// renders camera-space packed depth, then the GTAO + blur fullscreen passes
		// produce an AO texture sampled by lit meshes (USE_GTAO).
		bool gtaoLoaded;
		unsigned int gtaoWidth;
		unsigned int gtaoHeight;
		Framebuffer depthPrePassFramebuffer; // color = packed depth, depth = z-test
		Framebuffer gtaoFramebuffer;      // raw AO, half size when the scene asks
		Framebuffer gtaoBlurFramebuffer;  // fragment fallback
		ComputeRender gtaoBlurCompute;
		TextureRender gtaoBlurImage;
		bool gtaoComputeReady = false;
		bool gtaoComputeFailed = false;
		CameraRender prePassRender;      // drives the depth pre-pass and GTAO passes
		ObjectRender gtaoRender;          // fullscreen gtao.frag draw
		ObjectRender gtaoBlurRender;      // fullscreen gtao_blur.frag draw
		std::shared_ptr<ShaderRender> gtaoShader;
		std::shared_ptr<ShaderRender> gtaoBlurShader;
		fs_gtao_t fs_gtao;
		fs_gtao_blur_t fs_gtao_blur;
		int gtaoSlotParams;
		int gtaoBlurSlotParams;
		TextureRender* currentGTAOTexture; // AO bound to meshes this camera (or empty white)
		// packed opaque depth of this camera pass, or null
		TextureRender* currentSceneDepthTexture;
		bool depthPrePassRendered;
		// copy of the scene color drawn before the water, for the main camera
		Framebuffer sceneCopyFramebuffer;
		CameraRender resumePassRender; // continues the camera pass after the copy
		TextureRender* currentSceneCopy;
		Vector4 currentSceneCopyRect;
		// the water holding the main camera, which fades the scene copy
		WaterComponent* currentUnderwater;
		// the framebuffer a texture can show that the color pass draws into, or null
		Framebuffer* currentTarget;

		// size of the target being drawn, read as Engine.resolution
		Vector2 passResolution;
		// vertex snap: xy = pass size, z = 1 when on, w = Y-flipped
		Vector4 pixelSnap;
		// clock of the effect functions, advanced by update() unless the editor holds the scene
		double animationTime;

		// SSR: per-frame fullscreen passes for the main camera. The opaque color pass
		// renders into sceneColorFramebuffer, the ssr pass marches the depth pre-pass
		// and samples that color, then the composite pass blends reflections into the
		// real render target.
		bool ssrLoaded;
		unsigned int ssrWidth;
		unsigned int ssrHeight;
		Framebuffer gbufferFramebuffer;    // MRT: color[0] packed depth, color[1] view-space normal/roughness/metallic, color[2] albedo/IBL source, color[3] occlusion
		Framebuffer sceneColorFramebuffer; // offscreen opaque scene color (top-left)
		Framebuffer ssrFramebuffer;        // reflection color + mask (logical orientation)
		Framebuffer ssrBlurFramebuffer;    // glossy blur fragment fallback
		ComputeRender ssrBlurCompute;
		TextureRender ssrBlurImages[2];
		bool ssrComputeReady = false;
		bool ssrComputeFailed = false;
		CameraRender gbufferPassRender;    // drives the MRT G-buffer geometry pass
		CameraRender ssrPassRender;        // drives the offscreen ssr + composite passes
		ObjectRender ssrRender;            // fullscreen ssr.frag draw
		ObjectRender ssrBlurRender;        // fullscreen ssr_blur.frag draw
		ObjectRender compositeRender;      // fullscreen composite.frag draw
		std::shared_ptr<ShaderRender> ssrShader;
		std::shared_ptr<ShaderRender> ssrBlurShader;
		std::shared_ptr<ShaderRender> compositeShader;
		fs_ssr_t fs_ssr;
		fs_ssr_blur_t fs_ssr_blur[2];      // across, then down
		fs_composite_t fs_composite;
		int ssrSlotParams;
		int ssrBlurSlotParams;
		int compositeSlotParams;
		std::pair<int, int> compositeProbeSlots[SSR_PROBE_SLOTS]; // u_probeTexture0..3 bindings
		std::pair<int, int> compositeOcclusionSlot;               // u_occlusionGBufferTexture binding
		TextureRender* ssrProbeTextures[SSR_PROBE_SLOTS]; // probes the G-buffer pass gave a slot
		int ssrProbeCount;
		Framebuffer* swapchainRedirect;    // exported builds: where update sent the frame, presented to the swapchain at the end

		// Fixed game resolution: when enabled on the Engine main scene (Scene
		// fixedResolution settings), the main camera renders into
		// fixedResFramebuffer and a fullscreen blit pass upscales it to the
		// real destination (view rect).
		bool blitLoaded;
		bool fixedResolutionActive;        // decided by update for its frame, with its target ready
		unsigned int fixedResWidth;
		unsigned int fixedResHeight;
		unsigned int fixedResBorder;       // a pixel around the view for smooth scroll
		Vector2 smoothScrollView;          // view size the smooth scroll was rounded to
		Framebuffer fixedResFramebuffer;   // offscreen scene color at the fixed size
		CameraRender blitPassRender;       // drives the fullscreen blit passes
		ObjectRender blitRender;           // fullscreen blit.frag draw
		std::shared_ptr<ShaderRender> blitShader;
		fs_blit_t fs_blit;
		int blitSlotParams;

		// User post-process chain: forked fullscreen shaders run after the color (and
		// SSR) pass, ping-ponging between two buffers into the real destination.
		struct PostProcessRuntime{
			std::shared_ptr<ShaderRender> shader;
			ObjectRender render;
			int passIndex;                         // index in the scene chain (disabled passes skipped)
			uint16_t customId;                     // 0 = built-in passthrough
			ShaderTextureValues textures;
			ShaderParameterBlock paramsVS;         // slot -1 when the pass declares none
			ShaderParameterBlock paramsFS;
			std::pair<int, int> slotSceneColor;
			std::pair<int, int> slotDepth;
			std::pair<int, int> slotGBuffer;
			std::pair<int, int> slotGTAO;
		};
		bool postProcessLoaded;
		bool postProcessNeedReload;
		bool postProcessNeedUpdateUniforms;    // rewrite pass values, no chain rebuild
		bool postProcessNeedsDepth;            // a pass samples the depth texture
		bool postProcessNeedsGBuffer;          // a pass samples the G-buffer (needs SSR)
		unsigned int postProcessWidth;
		unsigned int postProcessHeight;
		Framebuffer postProcessFramebuffer[2]; // ping-pong targets
		CameraRender postProcessPassRender;    // drives the offscreen post passes
		std::vector<PostProcessRuntime> postProcessPasses;

		// Bloom: bright parts blurred down half-size levels and back up, at the head of the post chain
		bool bloomLoaded;
		int bloomLevels;
		unsigned int bloomWidth;               // size of the scene color it reads
		unsigned int bloomHeight;
		Framebuffer bloomDownFramebuffer[BLOOM_MAX_LEVELS];
		TextureRender bloomDownImages[BLOOM_MAX_LEVELS];
		ComputeRender bloomDownCompute;
		bool bloomComputeReady = false;
		bool bloomComputeFailed = false;
		Framebuffer bloomUpFramebuffer[BLOOM_MAX_LEVELS]; // the last level has none
		CameraRender bloomPassRender;
		ObjectRender bloomDownRender;
		ObjectRender bloomUpRender;
		std::shared_ptr<ShaderRender> bloomDownShader;
		std::shared_ptr<ShaderRender> bloomUpShader;
		fs_bloom_down_t fs_bloom_down;
		fs_bloom_up_t fs_bloom_up;
		int bloomDownSlotParams;
		int bloomUpSlotParams;

		// exposure and the tone curve, between bloom and the user passes
		bool toneMappingLoaded;
		ObjectRender toneMappingRender;
		std::shared_ptr<ShaderRender> toneMappingShader;
		fs_tone_mapping_t fs_tone_mapping;
		int toneMappingSlotParams;

		static void changeLoaded(void* data);
		static void changeDestroy(void* data);
		// water can share its entity with a mesh, so it has its own callbacks
		static void changeWaterLoaded(void* data);
		static void changeWaterDestroy(void* data);

		// with its color shader, or the depth one
		static bool samplesTarget(const Framebuffer* target, const Submesh& submesh, bool depth = false);
		static bool samplesTarget(const Framebuffer* target, const Texture& texture);
		static bool samplesTarget(const Framebuffer* target, const ShaderTextureValues& textures, ShaderRender* shader);
		bool isRenderingFlipped(const CameraComponent& camera) const;
		bool isFixedResolutionActive() const;
		// decides fixed resolution for the frame and prepares its target
		void updateFixedResolution();
		void updateSwapchainRedirect();
		void updateMVP(size_t index, Transform& transform, CameraComponent& camera, Transform& cameraTransform);
		// pixels of the target a camera draws into
		Vector2 getCameraTarget(const CameraComponent& camera, bool isMain) const;
		// moves a drawn entity onto whole pixels of the camera
		Vector3 getSnapOffset(Entity entity, const Transform& transform, const CameraComponent& camera);
		Matrix4 getSnappedModel(Entity entity, const Transform& transform, const CameraComponent& camera);

		void createEmptyTextures();
		bool isLightInView(size_t index, const CameraComponent& camera);
		std::vector<size_t> chooseLights(const CameraComponent* camera, const Vector3& eye, const std::vector<size_t>& inUse);
		void selectLights(const CameraComponent& camera, const Vector3& eye, float dt);
		void applyViewLights(const CameraComponent* camera, const Vector3& eye);
		void setLightSlot(int slot, size_t index);
		void checkLightsAndShadow();
		unsigned int getShadowCascades(const LightComponent& light) const;
		bool loadLights(int numLights);
		void processLights(int numLights, CameraComponent& camera, Transform& cameraTransform);
		void updateSpotMaskAtlas(int numLights);
		void loadSpotMaskTexture(ShaderData& shaderData, ObjectRender& render);
		bool loadLights2D();
		void processLights2D();
		bool ensureShadow2DAtlas(unsigned int width);
		void loadShadow2DTexture(ShaderData& shaderData, ObjectRender& render, bool receiveShadows2D);
		unsigned int buildOccluder2DSegments();
		bool loadOccluder2DPass(unsigned int vertexCapacity);
		void destroyOccluder2DPass();
		bool loadAndProcessFog();
		void updateFogSky();
		void releaseSkyEnvironment(SkyComponent& sky);
		void updateSkyEnvironment(SkyComponent& sky);
		// drawn by a shader file, so its lighting comes from a capture
		bool isSkyCaptured(const SkyComponent& sky) const;
		// the tint and rotation, in radians, the sky's lighting maps take
		Vector4 getSkyEnvironment(const SkyComponent& sky) const;
		Vector4 getSkyLighting(const SkyComponent& sky) const;
		void updateSkyParams(const SkyComponent& sky);
		void captureSky(SkyComponent& sky);
		// the sky's lighting maps, black until it has them
		void addSkyEnvironment(ObjectRender& render, ShaderData& shaderData);
		void addFogSky(ObjectRender& render, Submesh& submesh);
		void destroySkyCapture();
		void updateReflectionProbes(double dt);
		// once all is loaded, captures again
		void refreshPartialProbes();
		void renderReflectionProbeCapture();
		void loadProbeFilter();
		void destroyProbeFilter();
		void filterReflectionProbes();
		// prefilters a captured cube into the GGX levels, and the irradiance map when given
		void destroyEnvironmentChain(EnvironmentChain& chain);
		int filterEnvironment(TextureRender& capture, int captureSize, ColorFormat format, EnvironmentChain& chain, TextureRender& prefiltered, TextureRender* irradiance, int firstPass = 0, int lastPass = INT_MAX);
		// the cube face camera of a capture at position
		void setCaptureCamera(CameraComponent& camera, Transform& transform, const Vector3& position, int face, float nearClip, float farClip);
		void releaseReflectionProbeMaps(ReflectionProbeRuntime& runtime);
		void destroyReflectionProbe(Entity entity, ReflectionProbeComponent& probe);
		bool selectReflectionProbe(const Vector3& worldPosition, fs_reflection_probe_t& params, TextureRender*& texture);
		void initShadowAtlasRects();
		void initShadowPointAtlasRects();
		unsigned int clampShadowAtlasSlotResolution(unsigned int requestedResolution, int atlasCols, int atlasRows) const;
		bool ensureShadowAtlas(unsigned int slotResolution, int usedSlots);
		bool ensureShadowPointAtlas(unsigned int slotResolution);
		Rect getShadowAtlasSlotRect(int slotIndex) const;
		Rect getShadowPointAtlasSlotRect(int slotIndex) const;
		void configureLightShadowNearFar(LightComponent& light, const CameraComponent& camera);
		Matrix4 getDirLightProjection(const Matrix4& viewMatrix, const Matrix4& sceneCameraInv, float shadowMaxDistance, const Vector3& lightDirection, const Vector3& cameraPosition);
		Matrix4 getStableDirLightProjection(const Matrix4& lightView, const Matrix4& cameraView, float fov, float ratio, float sliceNear, float sliceFar, float extension);
		int getShadowReceiverPlanes(const CameraComponent& camera, const LightComponent& light, int cascade, Plane* planes);
		void updateShadowReceivers(const CameraComponent* camera);
		bool checkPBRFrabebufferUpdate(Material& material);
		TextureRender* getLevelsRender(Texture& texture, TextureFilter minFilter);
		TextureRender* getMaterialTextureRender(Texture& texture, TextureRender* fallback, bool tiled);
		bool isTextureReady(Texture& texture, TextureFilter minFilter);
		bool areTexturesReady(Material& material, ShaderData& shaderData, bool terrain);
		bool areShaderTexturesReady(ShaderTextureValues& textures, ShaderData& shaderData);
		bool updateTextures(Texture& texture, TextureShaderType type, TextureRender* fallback, ShaderTextureValues& textures, ShaderData& shaderData, ObjectRender& render, bool tiled = false);
		bool loadMaterialTextures(Material& material, ShaderData& shaderData, ObjectRender& render, bool receiveLights, bool terrain);
		void updateMaterialTextures(MeshComponent& mesh, Submesh& submesh, bool terrain);
		bool changesVariant(const MeshComponent& mesh, int submeshIndex, const TerrainComponent* terrain);
		bool loadPBRTextures(Material& material, ShaderData& shaderData, ObjectRender& render, bool receiveLights, bool terrain);
		void loadShadowTextures(ShaderData& shaderData, ObjectRender& render, bool receiveLights, bool receiveShadow);
		void updateShadowBindings();
		// the textures a shader declares
		bool loadShaderTextures(ShaderTextureValues& textures, ShaderData& shaderData, ObjectRender& render);
		static TextureRender* getShaderSampler(TextureFilter filter, TextureWrap wrap);
		bool loadDepthTexture(Material& material, ShaderData& shaderData, ObjectRender& render, bool terrain);
		bool loadGBufferTextures(Material& material, ShaderData& shaderData, ObjectRender& render, bool terrain);
		// Every map of every layer is a slice of one array texture, so the whole terrain
		// costs a single bind slot. Kept here, not on the component, which stays copiable.
		// Each row of this RGBA32F texture holds one property for all material IDs.
		struct TerrainMaterialTable{
			Vector4 colorFactor[MAX_TERRAIN_MATERIALS];
			Vector4 uvTransform[MAX_TERRAIN_MATERIALS];
			Vector4 surface[MAX_TERRAIN_MATERIALS];
			Vector4 slices[MAX_TERRAIN_MATERIALS];
		};
		struct TerrainDetailArray{
			// Factors are per entity even when terrains share the source array.
			TextureRender materialTexture;
			std::unique_ptr<TerrainMaterialTable> uploadedMaterials;
			// shared by the terrains built from the same sources
			std::shared_ptr<TextureRender> render;
			// what each slice was built from, in array order
			std::vector<std::string> sliceKeys;
			// how many leading slices hold layer colors (rounded up to whole blend maps)
			int colorSlices = 0;
			// where a layer's normal and packed surface slices landed, -1 when it has none
			std::array<int, MAX_TERRAIN_MATERIALS> normalSlice;
			std::array<int, MAX_TERRAIN_MATERIALS> surfaceSlice;
			// whether a layer's color has an alpha, which is its height without PBR
			std::array<bool, MAX_TERRAIN_MATERIALS> colorAlpha;
			// one sampler serves every slice, so its settings are part of what the cache holds
			TextureFilter minFilter = TextureFilter::LINEAR;
			TextureFilter magFilter = TextureFilter::LINEAR;
			TextureWrap wrapU = TextureWrap::REPEAT;
			TextureWrap wrapV = TextureWrap::REPEAT;
			bool failed = false;
			// a source file changed
			bool outdated = false;
		};
		std::unordered_map<Entity, TerrainDetailArray> terrainDetailArrays;

		TerrainDetailArray* getTerrainDetailArray(Entity entity, TerrainComponent& terrain);
		void destroyTerrainDetailArray(Entity entity);
		void applyTerrainLayersUniform(ObjectRender& render, int slot, Entity entity, TerrainComponent& terrain);
		void fillTerrainMaterialUniforms(Vector4* colorFactor, Vector4* uvTransform, Vector4* surface, Vector4* slices,
		                                 int count, const TerrainComponent& terrain, const TerrainDetailArray* detail) const;
		bool loadTerrainTextures(Entity entity, TerrainComponent& terrain, ObjectRender& render, ShaderData& shaderData);
		bool loadTerrainHeightTexture(TerrainComponent& terrain, ObjectRender& render, ShaderData& shaderData);
		bool updateTerrainRenderTextures(Entity entity, TerrainComponent& terrain, MeshComponent& mesh);
		void updateAllTerrainRenderTextures();
		void updateInstanceBuffers();
		void updateSkinBuffers();
		void updateSkins2D();
		// a 2D bone moved this frame, so the skinned polygons follow
		bool bones2DMoved = true;
		// a bone's rotation under an IK and what the IK wrote over it
		struct IKPose{
			Entity bone;
			Quaternion base;
			Quaternion solved;
		};
		// in solve order, unwound in reverse, removed IKs included
		std::vector<IKPose> ikPoses;
		bool canBatchSprite(const MeshComponent& mesh) const;
		bool batchSprite(Entity entity, MeshComponent& mesh, Transform& transform, CameraComponent& camera, InstancedMeshComponent* instmesh, TerrainComponent* terrain, TilemapComponent* tilemap);
		bool getSpriteLayout(MeshComponent& mesh, SpriteLayout& layout) const;
		void bakeSpriteVertices(unsigned char* vertices, unsigned int count, const SpriteLayout& layout, const Submesh& submesh) const;
		void appendSpriteGeometry(const SpriteBatchItem& item);
		void applySpriteBatchUniforms(ObjectRender& render, MeshComponent& mesh);
		bool drawSpriteBatch();
		void flushSpriteItems();
		void flushSpriteBatch();
		void updateGeometryBuffers(int terrainView = 0, CameraComponent* camera = nullptr, Transform* eye = nullptr);
		void settleSprite(Entity entity, Signature signature, MeshComponent& mesh, const Transform& transform);
		// drawn from the vertices its soft body writes, not by its skin
		bool isSoftBodyMesh(Entity entity);
		void updateMeshBounds(Entity entity, Signature signature, MeshComponent& mesh, const Transform& transform, bool instanced);
		void updateWorldBox(Entity entity, MeshComponent& mesh);
		// visibility and layers from the parent
		void updateHierarchyState(Transform& transform);
		// the same down an entity's parents, from the root
		void updateHierarchyChain(Entity entity);
		void unsettleSprite(Entity entity);
		void unsettleSprites();
		DORIAX_FORCE_INLINE int settledIndex(Entity entity) const{
			const size_t index = settledIndices.find(entity);
			return (index != SparseArray::NONE) ? (int)index : -1;
		}
		void setSettledIndex(Entity entity, int index);
		void placeSettledSprite(SettledSprite& sprite, SettledBounds& bounds, const Transform& transform);
		void updateAxisPlanes(const CameraComponent& camera);
		void drawSettledSprite(int settled, size_t index, const Transform& transform);
		void flushSpriteSegment();
		Rect getScissorRect(UILayoutComponent& layout, const PatchBorder& border, Transform& transform, const Rect& passViewport);

		// mesh LOD
		struct LodAttribute{
			Buffer* buffer = nullptr;
			Attribute* attribute = nullptr;
		};
		struct LodAttributes{
			LodAttribute position;
			LodAttribute index;
			LodAttribute normal;
			LodAttribute uv;
		};
		void updateMeshLods(Entity entity, MeshComponent& mesh, bool rehash);
		static LodAttribute findSubmeshAttribute(Submesh& submesh, std::map<std::string, Buffer*>& buffers, AttributeType type);
		static bool findLodAttributes(Submesh& submesh, std::map<std::string, Buffer*>& buffers, LodAttributes& attributes);
		static uint64_t attributeHash(uint64_t seed, const LodAttribute& attribute);
		static bool readLodSource(const LodAttributes& attributes, MeshLodSource& source);
		void pollMeshLod(MeshComponent& mesh, Submesh& submesh);
		static bool releaseSubmeshLod(Submesh& submesh);
		void releaseMeshLods(MeshComponent& mesh);
		static bool isMeshLodPending(Submesh& submesh);
		void updateMeshLodErrors(MeshComponent& mesh);
		void updateMainLodView(CameraComponent& camera, Transform& cameraTransform);
		unsigned int selectMeshLod(const MeshComponent& mesh, const LodView* view, float distance, float worldScale) const;
		LodView shadowLodView(const LightComponent& light, int cameraIndex, int slot) const;
		std::vector<ShadowSlot> collectShadowSlots();

		// instance views
		void buildInstanceViews(CameraComponent& mainCamera, Transform& mainCameraTransform);
		void buildInstanceView(int viewIndex, InstancedMeshComponent& instmesh, MeshComponent& mesh, Transform& transform, const float cameraFar, const Plane frustumPlanes[6], const LodView& lodView, const ShadowReceivers* receivers, const Vector3& eye, const Vector3& origin, const Vector3& direction, bool keepOrder, std::vector<unsigned int>* drawIndices);
		bool selectMeshDraw(MeshComponent& mesh, Transform& transform, InstancedMeshComponent* instmesh, bool ownLod, int instanceView, const LodView* lodView, MeshDraw& draw);
		void bindInstances(ObjectRender& render, InstancedMeshComponent& instmesh, int instanceView, unsigned int first);
		void drawSubmeshGeometry(ObjectRender& render, MeshComponent& mesh, unsigned int submeshIndex, InstancedMeshComponent* instmesh, int instanceView, unsigned int lod, unsigned int instanceCount);

		// terrain
		bool terrainNodeLODSelect(TerrainComponent& terrain, Transform& transform, CameraComponent& camera, Transform& cameraTransform, TerrainNode& terrainNode, int lodLevel, int viewIndex, float offsetReach);
		AABB getTerrainNodeAABB(Transform& transform, TerrainNode& terrainNode);
		bool isTerrainNodeInSphere(Vector3 position, float radius, const AABB& box);

		// tilemap
		bool selectTilemapChunks(TilemapComponent& tilemap, unsigned int submeshIndex, const float cameraFar, const Plane frustumPlanes[6]);

		float lerp(float a, float b, float fraction);

	protected:

		void updateMeshBuffers(MeshComponent& mesh);
		void updateTerrainNodesBuffer(TerrainComponent& terrain, int viewIndex);
		// instanceView -1 draws every instance from the component buffer; lodView null is full detail
		bool drawMesh(Entity entity, MeshComponent& mesh, Transform& transform, CameraComponent& camera, Transform& camTransform, PipelineType pipType, InstancedMeshComponent* instmesh, TerrainComponent* terrain, TilemapComponent* tilemap, int terrainView = 0, int instanceView = -1, const LodView* lodView = nullptr);
		bool drawMeshDepth(MeshComponent& mesh, Transform& transform, const float cameraFar, const Plane frustumPlanes[6], vs_depth_t vsDepthParams, InstancedMeshComponent* instmesh, TerrainComponent* terrain, TilemapComponent* tilemap, bool forDepthPrePass = false, PipelineType pipelineType = PIP_DEPTH, int instanceView = -1, const LodView* lodView = nullptr);
		void destroyMesh(Entity entity, MeshComponent& mesh, bool clearAssets = false);

		std::shared_ptr<ShaderRender> requestShader(ShaderType type, uint64_t properties, uint16_t customId = 0, Entity entity = NULL_ENTITY);
		ShaderBuildResult requestCompute(ShaderType type, uint32_t properties = 0);

		// GTAO
		void loadGTAO();
		void destroyGTAO();
		bool computeGTAOBlur(TextureRender* depthTexture);
		bool ensureDepthPrePassFramebuffer(unsigned int width, unsigned int height);
		bool ensureGTAOFramebuffers(unsigned int width, unsigned int height);
		// sharedDepth != null reuses an existing packed-depth texture (the SSR G-buffer),
		// skipping the depth pre-pass; null runs the pre-pass
		void renderGTAO(CameraComponent& camera, TextureRender* sharedDepth = nullptr);

		// SSR
		void loadSSR();
		void destroySSR();
		bool ensureSceneColorFramebuffer(unsigned int width, unsigned int height);
		bool ensureSSRFramebuffers(unsigned int width, unsigned int height);
		bool computeSSRBlur();
		void renderDepthPrePass(CameraComponent& camera); // shared depth for GTAO/SSR
		// G-buffer geometry pass for SSR: MRT packed depth + view-space normal/roughness/metallic
		bool ensureGBufferFramebuffer(unsigned int width, unsigned int height);
		void renderGBufferPass(CameraComponent& camera);
		bool drawMeshGBuffer(Entity entity, MeshComponent& mesh, Transform& transform, const float cameraFar, const Plane frustumPlanes[6], vs_gbuffer_t vsGBufferParams, int iblCode, InstancedMeshComponent* instmesh, TerrainComponent* terrain, TilemapComponent* tilemap, int instanceView = -1, const LodView* lodView = nullptr);
		// destination == nullptr renders the composite to the swapchain (backbuffer)
		void renderSSR(CameraComponent& camera, FramebufferRender* destination);

		// fixed game resolution
		void loadBlit();
		void destroyBlit();
		bool ensureFixedResFramebuffer(unsigned int width, unsigned int height, TextureFilter filter);
		// cleared to the background; the engine framebuffer keeps the scene in its view rect
		void startFullscreenPass(CameraRender& passRender, FramebufferRender* target);
		// copies source into destination (the swapchain when null), in viewport or the whole target
		void renderBlit(TextureRender* source, FramebufferRender* destination, const Rect* viewport, const Vector4& rect = Vector4(1, 1, 0, 0));
		// the fullscreen blit draw alone, in the pass already started
		void drawBlit(TextureRender* source, PipelineType pipeline, bool flipY, const Vector4& rect = Vector4(1, 1, 0, 0));
		bool ensureSceneCopyFramebuffer(unsigned int width, unsigned int height);
		void renderSceneCopy(Framebuffer* source);
		// upscales fixedResFramebuffer to the view rect
		void renderFixedResolutionBlit();

		// user post-process chain
		void loadPostProcess();
		void updatePostProcessUniforms();
		void destroyPostProcess();
		bool ensurePostProcessFramebuffers(unsigned int width, unsigned int height);
		// loads the engine stages and the buffers for this size; false when nothing would run
		bool preparePostProcess(unsigned int width, unsigned int height, bool& bloom, bool& toneMapping);
		// runs bloom, tone mapping and the chain from ping-pong buffer 0 into destination (swapchain when null)
		void renderPostProcess(FramebufferRender* destination, bool bloom, bool toneMapping);

		// bloom
		void loadBloom();
		void destroyBloom();
		bool ensureBloomFramebuffers(unsigned int width, unsigned int height);
		bool prepareBloomCompute(ColorFormat format);
		void destroyBloomFramebuffers();
		// source with its glow added, into destination
		void renderBloom(TextureRender* source, FramebufferRender* destination);

		// the camera runs bloom, tone mapping or the user passes over its image
		bool wantsPostProcess(const CameraComponent& camera) const;

		// HDR and tone mapping
		bool isHDRActive() const;
		bool needsToneMapping() const;
		// of the main camera targets the chain reads: float with HDR
		ColorFormat getSceneColorFormat() const;
		void loadToneMapping();
		void destroyToneMapping();
		void renderToneMapping(TextureRender* source, FramebufferRender* destination);

		void drawText(TextComponent& text, UIComponent& ui);
		bool drawUI(UIComponent& ui, Transform& transform, PipelineType pipType, TextComponent* text);
		void destroyUI(Entity entity, UIComponent& ui);

		bool drawPoints(PointsComponent& points, Transform& transform, CameraComponent& camera, Transform& camTransform, PipelineType pipType);
		float getPointsViewportHeight(const CameraComponent& camera) const;
		float computePointsScale(const CameraComponent& camera, float viewportHeight) const;
		void destroyPoints(Entity entity, PointsComponent& points);

		bool drawLines(LinesComponent& lines, Transform& transform, Transform& camTransform, PipelineType pipType);
		void destroyLines(Entity entity, LinesComponent& lines);

		bool drawSky(SkyComponent& sky, PipelineType pipType);
		void destroySky(Entity entity, SkyComponent& sky);

		std::shared_ptr<TextureRender> getDefaultWaterNormalMap();
		void updateWater(Entity entity, WaterComponent& water, Transform& transform, uint16_t pipelines, double dt);
		void advanceWater(WaterComponent& water, float seconds);
		void updateSpectrumTexture(WaterComponent& water);
		void updateWaterShores(double dt, const Transform& cameraTransform);
		void updateShoreTexture(WaterComponent& water);
		bool drawWater(Entity entity, WaterComponent& water, Transform& transform, CameraComponent& camera, Transform& camTransform, PipelineType pipType, bool mainCamera);
		void destroyWater(Entity entity, WaterComponent& water);
		static bool isBehindWater(const std::vector<WaterRenderData>& waters, const AABB& box);
		WaterComponent* findUnderwater(const Vector3& eye, uint32_t cullMask);
		bool loadUnderwater(WaterComponent& water);
		void updateWaterExclusions();
		void setWaterExclusionParams(const WaterComponent& water, const Vector3& eye, fs_water_t& params);
		struct PointCompute;
		std::unordered_map<Entity, std::shared_ptr<PointCompute>> pointComputes;
		ComputeRender pointProgram;
		bool pointReady = false;
		bool pointFailed = false;
		ComputeRender pointSortProgram;
		bool pointSortReady = false;
		bool pointSortFailed = false;
		void preparePointMotion();
		struct InstanceComputeBuffers;
		std::unordered_map<Entity, std::shared_ptr<InstanceComputeBuffers>> instanceComputes;
		std::vector<unsigned int> meshParticleDraws;
		struct SkinCache;
		std::unordered_map<Entity, std::shared_ptr<SkinCache>> skinCaches;
		struct ClusterLights {
			Vector4 clipX, clipY, clipW, depth, params;
			struct {
				Vector4 positionRange[32], radianceOuter[32], directionInner[32];
			} table;
		} clusterLights;
		ComputeRender clusterProgram;
		TextureRender clusterMask, clusterData;
		std::vector<Entity> previousClusterLights;
		bool clusterReady = false, clusterFailed = false, clustersActive = false;
		void prepareClusters(CameraComponent& camera, const Vector3& eye);
		ComputeRender skinningProgram;
		bool skinningReady = false;
		bool skinningFailed = false;
		ComputeRender hiZProgram, occlusionProgram;
		TextureRender hiZTexture;
		unsigned int hiZWidth = 0, hiZHeight = 0;
		bool hiZReady = false, occlusionReady = false, hiZFailed = false;
		void cullOccludedInstances(CameraComponent& camera, TextureRender* depth, unsigned int width, unsigned int height);
		ComputeRender meshCullProgram;
		bool meshCullReady = false;
		bool meshCullFailed = false;
		bool cullInstancesGPU(Entity entity, InstancedMeshComponent& instances, MeshComponent& mesh,
			Transform& transform, CameraComponent& camera, const Vector3& eye, const std::vector<ShadowSlot>& shadows);
		ComputeRender meshParticleProgram;
		bool meshParticleReady = false;
		bool meshParticleFailed = false;
		bool submitMeshParticles(Entity entity, InstancedMeshComponent& instances);
		struct WakeCompute;
		std::unordered_map<Entity, std::shared_ptr<WakeCompute>> wakeMaps;
		ComputeRender wakeProgram;
		bool wakeReady = false;
		bool wakeFailed = false;
		bool prepareWakeCompute();
		void releaseWakeMap(Entity entity);
		void updateWaterWakes(double dt, const CameraComponent& camera, const Transform& cameraTransform);
		// the fullscreen fade of the scene copy, in the pass already started
		void drawUnderwater(WaterComponent& water, CameraComponent& camera, Transform& cameraTransform);

		void destroyLight(LightComponent& light);
		void destroyCamera(CameraComponent& camera, bool entityDestroyed);
		
		void updateSkyViewProjection(SkyComponent& sky, CameraComponent& camera);
		Matrix4 getSkyViewProjection(const CameraComponent& camera, float rotation) const;
		void updateLightFromScene(LightComponent& light, Transform& transform, CameraComponent& camera, Transform& cameraTransform);
		void updatePoints(PointsComponent& points, Transform& transform, CameraComponent& camera, Transform& camTransform);
		void updateTerrain(TerrainComponent& terrain, const MeshComponent& mesh, Transform& transform, CameraComponent& camera, Transform& cameraTransform, int viewIndex);
		void updateCameraFrustumPlanes(const Matrix4 viewProjectionMatrix, Plane* frustumPlanes);
		// NULL_ENTITY: no view parameters, the declared defaults apply
		void setEffectView(Entity cameraEntity, const CameraComponent& camera, const Transform& cameraTransform);
		void updateInstancedMesh(InstancedMeshComponent& instmesh, MeshComponent& mesh, Transform& transform, CameraComponent& camera);

		void sortPoints(PointsComponent& points, Transform& transform, CameraComponent& camera, Transform& camTransform);
		void sortInstancedMesh(InstancedMeshComponent& instmesh, MeshComponent& mesh, Transform& transform, CameraComponent& camera, Transform& camTransform);

	public:
		bool isGPUCullingActive(Entity entity) const;
		bool isOcclusionCullingActive(Entity entity) const;
		bool isClusteredLightingActive() const;

		// What the shaders of the meshes depend on in the scene
		struct SceneShading{
			bool lights = false;
			bool shadows = false;
			bool onlyDirectionalLights = false;
			bool fog = false;
			bool fogSky = false;
			bool ibl = false;
			bool reflectionProbes = false;
			bool waterDepth = false;
			bool lights2D = false;
			bool shadows2D = false;
		};

		// What a submesh has of its mesh buffers, for its shaders
		struct SubmeshAttributes{
			bool texCoord1 = false;
			bool texCoord2 = false;
			bool normal = false;
			bool normalMap = false;
			bool tangent = false;
			bool vertexColor3 = false;
			bool vertexColor4 = false;
			bool skinning = false;
			bool morphTarget = false;
			bool morphNormal = false;
			bool morphTangent = false;
		};

		// The shader variants of a submesh, and what they were chosen from
		struct SubmeshShading{
			bool unlit = false;
			bool punctual = false;
			bool ibl = false;
			bool useIBL = false;
			bool mirror = false;
			bool hasTexture1 = false;
			bool hasTexture2 = false;
			bool hasNormalMap = false;
			bool hasNormal = false;
			bool hasTangent = false;
			bool receiveShadows = false;
			bool light2d = false;
			bool shadows2d = false;
			bool gtao = false;
			bool alphaMask = false;
			bool alphaOpaque = false;
			bool depthAlphaMask = false;
			bool depthTexture = false;
			bool instanceFade = false;
			bool terrainSurface = false;
			bool terrainIndex = false;
			bool hookUV1 = false;
			bool hookNormals = false;
			bool hookColor3 = false;
			bool hookColor4 = false;
			bool hookUV2 = false;
			bool hookTangents = false;
			std::string materialShader;
			uint16_t shaderFileId = 0;
			uint64_t properties = 0;
			// used when depthPass and gbuffer are set
			bool depthPass = false;
			uint32_t depthProperties = 0;
			bool gbuffer = false;
			uint32_t gbufferProperties = 0;
		};

		RenderSystem(Scene* scene);
		virtual ~RenderSystem();

		// as the scene draws now
		SceneShading getSceneShading() const;
		// from the components alone, for an editor that never drew the scene
		SceneShading getAuthoredSceneShading() const;
		static SubmeshAttributes getSubmeshAttributes(const MeshComponent& mesh, int submeshIndex, bool skinned);
		// the variants loadMesh takes, the editor collects them for exports
		SubmeshShading getSubmeshShading(Entity entity, const MeshComponent& mesh, int submeshIndex, const SubmeshAttributes& attributes, const SceneShading& shading, const InstancedMeshComponent* instmesh, const TerrainComponent* terrain) const;
		static bool checkPBRTextures(const Material& material, const MeshComponent& mesh, const SceneShading& shading);
		static uint32_t getUIShaderProperties(bool hasTexture, bool isText, bool isRichText);
		static uint32_t getPointsShaderProperties(const PointsComponent& points);
		// every variant asked for since the last clear, filled in the editor only
		const std::set<ShaderKey>& getRequestedShaders() const;
		void clearRequestedShaders();

		// Editor-only viewport debug override (see member declaration). Toggling it
		// reloads every mesh, since cull mode is baked into the pipeline at load time.
		void setDisableFaceCulling(bool disableFaceCulling);

		void setDisableFog(bool disableFog);

		void setDisableUnderwater(bool disableUnderwater);

		// Editor-only override (see member declaration). No reload needed: the
		// editor always renders through Engine::getFramebuffer(), so PIP_RTT is
		// already baked either way.
		void setDisableFixedResolution(bool disableFixedResolution);
		bool isDisableFixedResolution() const;

		void setAnimationPaused(bool animationPaused);
		double getAnimationTime() const;
		// restarts the clocks of the effects and waters, the editor calls it on Stop
		void resetAnimationTime();
		// moves the waves by the update time since the last call; draw() does it after drawing
		void advanceWaters();
		// drops all wakes, the editor calls it on Stop
		void clearWaterWakes();

		// the depth pass alpha-tests the submesh (MASK, or the legacy AUTO + textureShadow);
		// the editor derives export keys from it, so the rule lives in one place
		static bool usesAlphaMask(const Material& material, bool textureShadow);

		// water surface offset over the world point (x, z) as drawn, for Water::getHeight and buoyancy
		static Vector3 getWaterSurfaceOffset(const WaterComponent& water, float x, float z, Vector3* normal = nullptr);

		static bool isInsideWaterExclusion(const WaterExclusionComponent& exclusion, const Transform& transform, const Vector3& point);

		// near/far as rendered, perspective keeps 0 < near < far
		static Vector2 getCameraNearFar(const CameraComponent& camera);

		// world rotation of billboard instances
		static Quaternion getInstancedBillboardRotation(const InstancedMeshComponent& instmesh, const CameraComponent& camera);

		// copies the stacked scene composite to the swapchain (Engine::endCompositeFramebuffer)
		void presentFramebufferToSwapchain(Framebuffer* source);

		// pipelines this scene's cameras need or needed; objects reload when it grows
		uint16_t getScenePipelines() const;

		bool loadMesh(Entity entity, MeshComponent& mesh, uint16_t pipelines, InstancedMeshComponent* instmesh, TerrainComponent* terrain);
		bool loadPoints(Entity entity, PointsComponent& points, uint16_t pipelines);
		bool loadLines(Entity entity, LinesComponent& lines, uint16_t pipelines);
		bool loadUI(Entity entity, UIComponent& ui, uint16_t pipelines, bool isText);
		bool loadSky(Entity entity, SkyComponent& sky, uint16_t pipelines);
		bool loadWater(Entity entity, WaterComponent& water, uint16_t pipelines);

		void updateFramebuffer(CameraComponent& camera);
		void updateTransform(Transform& transform, Entity entity);
		// world matrices only, needUpdate stays set for the next update
		void updateTransforms();
		void updateTransforms(const std::vector<Entity>& entities);
		// world pose of an entity whose parents may have moved
		void updateTransformChain(Entity entity);
		// its parents only, what is pending in its own transform stays so
		void updateParentTransforms(Entity entity);
		// gives every IK chain its pose back, before the animation
		void restoreIK();
		// forgets what the IKs wrote, the editor calls it on Stop
		void clearIK();
		// turns the 2D bone chains to their targets, after the animation
		void updateIK2D();
		// the 3D chains, after the 2D ones
		void updateIK3D();
		// rest poses for 2D bones with none, before the animation
		void updateBones2D();
		// mesh world boxes from the current transforms, flags stay set for the next update
		void updateWorldBounds();
		void updateWorldBounds(const std::vector<Entity>& entities);
		// camera views from the current transforms, flags stay set for the next update
		void updateCameras();
		void updateCamera(CameraComponent& camera, Transform& transform);
		void updateMirrors(Entity mainCameraEntity);
		Entity createMirrorCamera(Entity mirrorEntity);
		Entity getMirrorCamera(Entity mirrorEntity) const;
		void destroyMirrorCamera(Entity entity);

		// camera
		void updateCameraSize(Entity entity);
		bool isInsideCamera(const float cameraFar, const Plane frustumPlanes[6], const AABB& box);
		bool isInsideShadowMaps(const AABB* box);
		bool isInsideCamera(CameraComponent& camera, const AABB& box);
		bool isInsideCamera(CameraComponent& camera, const Vector3& point);
		bool isInsideCamera(CameraComponent& camera, const Vector3& center, const float& radius);
		bool isInsideCamera(const float cameraFar, const Plane frustumPlanes[6], const Vector3& center, const float& radius);

		void needReloadPoints();
		void needReloadLines();
		void needReloadMeshes();
		// true while the sprite draws from data the render system kept, see settleSprite
		DORIAX_FORCE_INLINE bool isSpriteSettled(Entity entity) const{
			return settledIndex(entity) >= 0;
		}
		void updateSpriteBatch(Entity entity);
		void needReloadPostProcess();
		void needUpdatePostProcessUniforms();
		// packs again the terrain layers that use this image file
		void needReloadTerrainLayers(const std::string& path);
		// components inheriting the default shader of this type rewrite their parameters
		void needUpdateDefaultShaderUniforms(ShaderType type);
		void needReloadUIs();
		void needReloadSky();
		void needReloadWater();
		void prepareMeshForDataReload(Entity entity, MeshComponent& mesh);

		bool isAllLoaded() const;
		// what the last frame drew waits for a texture
		bool hasPendingTextures() const;
		void getLoadCount(size_t& loaded, size_t& total) const;
		bool hasPendingMeshLods() const;

		static void destroyEmptyTextures();
	
		void load() override;
		void draw() override;
		void destroy() override;
		void update(double dt) override;

		void onComponentAdded(Entity entity, ComponentId componentId) override;
		void onComponentRemoved(Entity entity, ComponentId componentId) override;
	};

}

#endif //RENDERSYSTEM_H

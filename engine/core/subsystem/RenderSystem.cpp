// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "RenderSystem.h"
#include "object/Camera.h"
#include "math/Quaternion.h"
#include "Scene.h"
#include "Engine.h"
#include "System.h"
#include "render/Render.h"
#include "render/ObjectRender.h"
#include "render/SystemRender.h"
#include "pool/ShaderPool.h"
#include "pool/TexturePool.h"
#include "math/Vector3.h"
#include "texture/IBLEnvironment.h"
#include "util/Angle.h"
#include "util/Color.h"
#include "util/WaterGrid.h"
#include "util/WaterShore.h"
#include "util/WaterSpectrum.h"
#include "subsystem/ActionSystem.h"
#include "subsystem/UISystem.h"
#include "util/TextLayout.h"
#include "buffer/ExternalBuffer.h"
#include "math/AABB.h"
#include "pool/TextureDataPool.h"
#include "subsystem/PhysicsSystem.h"
#include "subsystem/MeshSystem.h"
#include <memory>
#include <algorithm>
#include <utility>
#include <array>
#include <cfloat>
#include <cstddef>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <cstdint>
#include <cstring>
#include <tuple>

using namespace doriax;

namespace {
    constexpr int SPOT_MASK_TILE_SIZE = 256;
    constexpr int SPOT_MASK_CHANNELS = 4;
    // Settling a sprite costs about what a few frames drawn from its copy save, so one written
    // again within SPRITE_SETTLE_HOLD updates waits before settling again, twice as long each time
    constexpr uint32_t SPRITE_SETTLE_HOLD = 4;
    constexpr uint32_t SPRITE_SETTLE_WAIT = 30;
    constexpr uint32_t SPRITE_SETTLE_WAIT_MAX = 960;
    // a shader sky's capture size, and how often a sky that keeps changing is captured again
    constexpr int SKY_CAPTURE_SIZE = 256;
    constexpr float SKY_CAPTURE_INTERVAL = 0.1f;
    // the least change worth a capture, and worth filtering it into the lighting maps,
    // 144 passes spread over frames
    constexpr float SKY_CAPTURE_STEP = 0.001f;
    constexpr float SKY_FILTER_STEP = 0.01f;
    constexpr int SKY_FILTER_PASSES = 24;
    // seconds a light in view takes to give up its slot, and the next one to light up
    constexpr float LIGHT_SWAP_TIME = 0.25f;

    // the sprite batches move vertices on the CPU with w = 1; a projective model matrix keeps its w on the GPU
    bool hasAffineModel(const Transform& transform){
        const float* model = transform.modelMatrix;
        return model[3] == 0 && model[7] == 0 && model[11] == 0 && model[15] == 1;
    }

    // whether what a sky reads changed by a step of a color, of the sun's height, which the
    // light follows, or of its direction, or by any of the shader's parameters
    bool changesSky(const std::vector<uint8_t>& from, const std::vector<uint8_t>& to, float step){
        float a[16], b[16]; // color, sunDirection, sunColor and the background
        static_assert(sizeof(a) == sizeof(fs_sky_t) + sizeof(Vector4));
        if (from.size() != to.size() || !std::equal(to.begin() + sizeof(b), to.end(), from.begin() + sizeof(a)))
            return true;
        std::memcpy(a, from.data(), sizeof(a));
        std::memcpy(b, to.data(), sizeof(b));
        for (int i = 0; i < 16; i++){
            const float size = (i == 4 || i == 6) ? 1.0f : std::max(std::abs(a[i]), std::abs(b[i]));
            if (std::abs(a[i] - b[i]) > step * size)
                return true;
        }
        return false;
    }

    // the signature already tells which components exist, so absent ones cost no lookup
    template<typename T>
    T* findComponent(Scene* scene, Entity entity, const Signature& signature){
        return signature.test(scene->getComponentId<T>()) ? &scene->getComponent<T>(entity) : nullptr;
    }

    // a box from lo to hi against the camera planes, on plain floats with the operations of
    // isInsideCamera, which the sprite loop calls too often to build an AABB for
    bool isInsideFrustum(const CameraComponent& camera, const float lo[3], const float hi[3]){
        const float center[3] = {(hi[0] + lo[0]) * 0.5f, (hi[1] + lo[1]) * 0.5f, (hi[2] + lo[2]) * 0.5f};
        const float half[3] = {(hi[0] - lo[0]) * 0.5f, (hi[1] - lo[1]) * 0.5f, (hi[2] - lo[2]) * 0.5f};
        // no early return, it mispredicts when the camera moves
        bool outside = false;
        for (int p = 0; p < 6; p++){
            if (p == FRUSTUM_PLANE_FAR && camera.farClip == 0)
                continue;
            const Vector3& n = camera.frustumPlanes[p].normal;
            const float distance = n.x * center[0] + n.y * center[1] + n.z * center[2] + camera.frustumPlanes[p].d;
            outside |= distance < -(fabsf(n.x * half[0]) + fabsf(n.y * half[1]) + fabsf(n.z * half[2]));
        }
        return !outside;
    }

    // every light, not just the selected ones, so the variant does not change with the camera
    bool allLightsDirectional(Scene* scene){
        auto lights = scene->getComponentArray<LightComponent>();
        size_t count = lights->size();
        for (size_t i = 0; i < count; i++){
            if (lights->getComponentFromIndex(i).type != LightType::DIRECTIONAL){
                return false;
            }
        }
        return count > 0;
    }

    static_assert(sizeof(Matrix4) == sizeof(float) * 16);

    bool bindSkinningResource(ObjectRender& render, ShaderData& shader, SkinComponent& skin){
        const size_t boneCount = skin.bonesMatrix.size();
        const unsigned int size = static_cast<unsigned int>(boneCount * sizeof(Matrix4));
        const int storageSlot = shader.getStorageBufferIndex(StorageBufferType::VS_SKINNING);
        if (storageSlot != -1){
            if (!skin.bonesBuffer.isCreated() &&
                    !skin.bonesBuffer.createBuffer(size, nullptr, BufferType::STORAGE_BUFFER, BufferUsage::STREAM))
                return false;
            render.addStorageBuffer(storageSlot, ShaderStageType::VERTEX, &skin.bonesBuffer);
        }else{
            const auto textureSlot = shader.getTextureIndex(TextureShaderType::BONES);
            if (textureSlot.first == -1 || (!skin.bonesTexture.isCreated() &&
                    !skin.bonesTexture.createDynamicTexture("mesh-bones", 4,
                        static_cast<int>(boneCount))))
                return false;
            render.addTexture(textureSlot, ShaderStageType::VERTEX, &skin.bonesTexture);
        }
        skin.needUpdateBones = true;
        return true;
    }

    void applySkinningUniform(ObjectRender& render, int slot, const MeshComponent& mesh,
                              const Submesh& submesh){
        Vector4 normAdjust(
            submesh.hasSkinningNormalization ? submesh.normAdjustJoint : mesh.normAdjustJoint,
            submesh.hasSkinningNormalization ? submesh.normAdjustWeight : mesh.normAdjustWeight,
            float(submesh.cachedSkinVertices), 0.0f);
        render.applyUniformBlock(slot, sizeof(normAdjust), &normAdjust);
    }

    // fade distance past which instances can be dropped: only the built-in triangle
    // shaders shrink them to nothing, and the SSR G-buffer has no fade yet
    float instanceFadeCullEnd(const InstancedMeshComponent& instmesh, const MeshComponent& mesh, const Scene& scene){
        if (scene.isSSREnabled() || !instmesh.distanceFade ||
            !(instmesh.fadeEnd > instmesh.fadeStart) || !std::isfinite(instmesh.fadeStart) ||
            !std::isfinite(instmesh.fadeEnd) || instmesh.fadeEnd < 0.0f){
            return -1.0f;
        }
        for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
            const auto primitive = mesh.submeshes[s].primitiveType;
            if (primitive != PrimitiveType::TRIANGLES && primitive != PrimitiveType::TRIANGLE_STRIP){
                return -1.0f;
            }
        }
        return instmesh.fadeEnd;
    }

    // distance inside which instances are dropped, a CPU cut that works with any shader
    float instanceCullNear(const InstancedMeshComponent& instmesh){
        if (!(instmesh.cullNearDistance > 0.0f) || !std::isfinite(instmesh.cullNearDistance)){
            return 0.0f;
        }
        return instmesh.cullNearDistance;
    }

    // shadow-map texels of error a caster may lose for each pixel of the scene's threshold,
    // well inside the PCF blur at the default
    const float SHADOW_LOD_TEXELS = 2.0f;

    // an instanced mesh with culling off keeps its whole batch, bounds or not
    bool cullsBatch(const MeshComponent& mesh, const InstancedMeshComponent* instmesh){
        return mesh.worldAABB != AABB::ZERO && (!instmesh || instmesh->cullInstances);
    }

    // whether a shader file's sprites can batch
    bool batchesShader(const Submesh& submesh){
        if (submesh.customShaderId == 0)
            return true;
        const uint32_t flags = submesh.shader->shaderData.flags;
        if (flags & (ShaderFlag_ObjectSpace | ShaderFlag_SceneColor | ShaderFlag_SceneDepth))
            return false;
        const Rect& rect = submesh.textureRect;
        const bool wholeTexture = rect.getX() == 0.0f && rect.getY() == 0.0f && rect.getWidth() == 1.0f && rect.getHeight() == 1.0f;
        if ((flags & ShaderFlag_VertexUV) && submesh.hasTextureRect && !wholeTexture)
            return false;
        return !(flags & ShaderFlag_VertexColor) || submesh.material.baseColorFactor == Vector4(1.0f, 1.0f, 1.0f, 1.0f);
    }

    // as the color pass draws it
    bool drawsUnlit(const Submesh& submesh){
        return (submesh.shaderProperties & 1u) || (submesh.shader && (submesh.shader->shaderData.flags & ShaderFlag_Unlit));
    }

    // a batch draws with the first sprite's values of a shader file
    bool sharesShaderValues(const MeshComponent& a, const MeshComponent& b){
        return a.submeshes[0].customShaderId == 0 ||
            (a.submeshes[0].customShaderId == b.submeshes[0].customShaderId && a.shaderValuesKey == b.shaderValuesKey &&
             a.vertexOffsetMax == b.vertexOffsetMax);
    }

    // FNV-1a over the names and values
    void updateShaderValuesKey(MeshComponent& mesh){
        uint64_t key = 14695981039346656037ull;
        auto add = [&key](const void* data, size_t size){
            const unsigned char* bytes = static_cast<const unsigned char*>(data);
            for (size_t i = 0; i < size; i++)
                key = (key ^ bytes[i]) * 1099511628211ull;
        };

        if (mesh.numSubmeshes > 0){
            // an inherited shader reads the scene's values too
            const unsigned char inherits = mesh.submeshes[0].material.shader.empty() ? 1 : 0;
            add(&inherits, 1);
            for (const auto& entry : mesh.submeshes[0].material.shaderUniforms){
                add(entry.first.data(), entry.first.size() + 1);
                const float value[4] = {entry.second.x, entry.second.y, entry.second.z, entry.second.w};
                add(value, sizeof(value));
            }
        }
        mesh.shaderValuesKey = key;
    }

    // nearest band first (one per doubling of the distance), then grouped by render state
    uint64_t opaqueSortKey(const MeshComponent& mesh, float squaredDistance, PipelineType pipType){
        // ilogb is a domain error for zero, NaN and infinity
        const uint64_t band = (squaredDistance > 1.0f) ? std::min(std::ilogb(std::min(squaredDistance, FLT_MAX)) / 2, 63) : 0;
        return (band << 58) | (mesh.submeshes[0].render.getSortKey(pipType) & ((1ull << 58) - 1));
    }

    // a box without finite bounds counts as inside
    bool isInsidePlanes(const Plane* planes, int count, const AABB& box){
        if (!box.isFinite())
            return true;

        Vector3 center = box.getCenter();
        Vector3 halfSize = box.getHalfSize();
        for (int i = 0; i < count; i++){
            if (planes[i].getSide(center, halfSize) == Plane::Side::NEGATIVE_SIDE)
                return false;
        }
        return true;
    }

    bool isInsidePlanes(const Plane* planes, int count, const Vector3& center, float radius){
        for (int i = 0; i < count; i++){
            if (planes[i].getDistance(center) < -radius)
                return false;
        }
        return true;
    }

    // getCenter() asserts on null/infinite boxes. New foliage (and any empty
    // instanced mesh) leaves worldAABB null; AABB::ZERO is the unloaded default
    // and is not a useful sample point.
    Vector3 meshBoundsCenter(const MeshComponent& mesh, const Transform& transform){
        if (mesh.worldAABB.isFinite() && mesh.worldAABB != AABB::ZERO){
            return mesh.worldAABB.getCenter();
        }
        return transform.worldPosition;
    }

    void applyInstanceFadeUniform(ObjectRender& render, int slot, const InstancedMeshComponent& instmesh){
        float fade[8] = {instmesh.fadeStart, instmesh.fadeEnd, 0.0f, 0.0f,
            instmesh.fadeEyeLocal.x, instmesh.fadeEyeLocal.y, instmesh.fadeEyeLocal.z, 0.0f};
        render.applyUniformBlock(slot, sizeof(fade), &fade);
    }

    // a parameter block with this draw's engine and shared values
    void applyParameters(ObjectRender& render, ShaderParameterBlock& block, const ShaderEffectView& view, const Vector2& resolution){
        if (block.slot == -1)
            return;

        block.writeFrame(view, resolution);
        render.applyUniformBlock(block.slot, block.size, block.data.data());
    }

    // the offset comes in world units, the shader turns it to model space
    void applyVertexParameters(ObjectRender& render, ShaderParameterBlock& block, const MeshComponent& mesh, const Transform& transform,
                               const ShaderEffectView& view, const Vector2& resolution){
        if (block.slot == -1)
            return;

        block.writeVertexContext(view, transform.modelMatrix, mesh.vertexOffsetMax);
        applyParameters(render, block, view, resolution);
    }

    // the fragment stage of the depth and G-buffer passes
    void applyFragmentParameters(ObjectRender& render, ShaderParameterBlock& block, const ShaderEffectView& view, const Vector2& resolution, bool coverage){
        if (block.slot == -1)
            return;

        block.writeFragmentContext(view, coverage, false);
        applyParameters(render, block, view, resolution);
    }

    // the material's values, then the shader file's after them
    void applyMaterialParameters(ObjectRender& render, Submesh& submesh, void* material, unsigned int size,
                                 const ShaderEffectView& view, const Vector2& resolution){
        ShaderParameterBlock& block = submesh.paramsFS;
        if (block.slot == -1){
            render.applyUniformBlock(submesh.slotFSParams, size, material);
            return;
        }

        std::memcpy(block.data.data(), material, std::min(size, block.firstOffset));
        block.writeFragmentContext(view, true, submesh.alphaBlend);
        applyParameters(render, block, view, resolution);
    }

    // of the lighting maps, float where it renders so a sky brighter than white lights as bright
    ColorFormat environmentFormat(){
        return FramebufferRender::isColorFormatSupported(ColorFormat::RGBA16F) ? ColorFormat::RGBA16F : ColorFormat::RGBA;
    }

    // a framebuffer the shader samples, which changes with no value changing
    bool samplesFramebuffer(const ShaderTextureValues& textures, ShaderData& shaderData){
        for (const auto& texture : textures){
            if (texture.second.isFramebuffer() && shaderData.samplesTexture(texture.first))
                return true;
        }
        return false;
    }

    // both stages of a single-shader component, when its values changed
    template<typename T>
    void writeComponentParameters(T& component, const Scene* scene, ShaderType type){
        if (!component.needUpdateShaderUniforms)
            return;

        const ShaderUniformValues* inherited = scene->getInheritedShaderUniforms(type, component.shader);
        component.paramsVS.writeObject(component.shaderUniforms, inherited);
        component.paramsFS.writeObject(component.shaderUniforms, inherited);
        component.needUpdateShaderUniforms = false;
    }

    // both stages of a single-shader component, rewritten first when its values changed
    template<typename T>
    void applyParameters(ObjectRender& render, T& component, const Scene* scene, ShaderType type, const Matrix4& modelMatrix,
                         const ShaderEffectView& view, const Vector2& resolution){
        writeComponentParameters(component, scene, type);
        component.paramsVS.writeVertexContext(view, modelMatrix, 0.0f);
        applyParameters(render, component.paramsVS, view, resolution);
        applyParameters(render, component.paramsFS, view, resolution);
    }

    // the mesh blocks of every pass, from whichever draws first (depth does)
    void writeParameters(MeshComponent& mesh, const Scene* scene){
        if (!mesh.needUpdateShaderUniforms)
            return;

        for (int i = 0; i < mesh.numSubmeshes; i++){
            Submesh& submesh = mesh.submeshes[i];
            const ShaderUniformValues* inherited = scene->getInheritedShaderUniforms(ShaderType::MESH, submesh.material.shader);
            submesh.paramsVS.writeObject(submesh.material.shaderUniforms, inherited);
            submesh.paramsFS.writeObject(submesh.material.shaderUniforms, inherited);
            submesh.depthParamsVS.writeObject(submesh.material.shaderUniforms, inherited);
            submesh.depthParamsFS.writeObject(submesh.material.shaderUniforms, inherited);
            submesh.gbufferParamsVS.writeObject(submesh.material.shaderUniforms, inherited);
            submesh.gbufferParamsFS.writeObject(submesh.material.shaderUniforms, inherited);
        }
        updateShaderValuesKey(mesh);
        mesh.needUpdateShaderUniforms = false;
    }

    // the water blocks of both shaders, from whichever draws first (underwater does)
    void writeParameters(WaterComponent& water, const Scene* scene){
        if (!water.needUpdateShaderUniforms)
            return;

        const ShaderUniformValues* inherited = scene->getInheritedShaderUniforms(ShaderType::WATER, water.shader);
        water.paramsVS.writeObject(water.shaderUniforms, inherited);
        water.paramsFS.writeObject(water.shaderUniforms, inherited);
        water.underwaterParamsVS.writeObject(water.shaderUniforms, inherited);
        water.underwaterParamsFS.writeObject(water.shaderUniforms, inherited);
        water.needUpdateShaderUniforms = false;
    }

    // flags the components that inherit their default shader
    template<typename ComponentArrayPtr, typename Field>
    void flagInheritedUniforms(const ComponentArrayPtr& components, Field shader){
        for (size_t i = 0; i < components->size(); i++){
            auto& component = components->getComponentFromIndex(i);
            if ((component.*shader).empty())
                component.needUpdateShaderUniforms = true;
        }
    }

    // flags the meshes with a material that inherits the default shader
    template<typename ComponentArrayPtr>
    void flagInheritedMaterials(const ComponentArrayPtr& meshes){
        for (size_t i = 0; i < meshes->size(); i++){
            MeshComponent& mesh = meshes->getComponentFromIndex(i);
            for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
                if (mesh.submeshes[s].material.shader.empty())
                    mesh.needUpdateShaderUniforms = true;
            }
        }
    }

    bool usesAlphaBlend(const Material& material){
        return material.alphaMode == MaterialAlphaMode::BLEND ||
            (material.alphaMode == MaterialAlphaMode::AUTO &&
             (material.baseColorTexture.isTransparent() || material.baseColorFactor.w != 1.0f));
    }

    // also a file that fails to load, drawn white: an export lacks the variant without it
    bool hasTexture(const Texture& texture){
        return !texture.empty() || !texture.getId().empty();
    }

    // a new texture that no draw can use yet
    bool isLoading(const Texture& texture){
        return Engine::isDeferredLoading() && !texture.empty() && !texture.isFramebuffer() && !TexturePool::get(texture.getRenderId());
    }

    // update() changes the color pass once all are ready, and the other passes follow
    bool waitsTextures(const Submesh& submesh){
        return Engine::isDeferredLoading() && submesh.needUpdateTexture;
    }

    // of the copy with mipmaps, when the shader samples them and the texture has none
    TextureFilter getParameterMinFilter(const ShaderTextureInfo& parameter, const Texture& texture){
        const TextureFilter own = texture.getMinFilter();
        const bool mipmapped = parameter.filter != TextureFilter::NEAREST && parameter.filter != TextureFilter::LINEAR;
        return mipmapped && (own == TextureFilter::NEAREST || own == TextureFilter::LINEAR) ? TextureFilter::LINEAR_MIPMAP_LINEAR : own;
    }

    bool wasVisible(const Transform& transform){
        return transform.visibleInHierarchy && !transform.appeared;
    }

    // an object on screen goes on with the old texture while its new one loads
    bool keepsTexture(const ObjectRender& render, Framebuffer* target){
        return render.canDraw(target ? &target->getRender().getColorTexture() : NULL);
    }

    // the old texture keeps its rect too
    Rect* drawnRect(Submesh& submesh, bool needUpdateTexture){
        return needUpdateTexture ? &submesh.shownRect : &submesh.textureRect;
    }

    // the destination selects swapchain or RTT, a reflection pass reverses winding
    // and a canvas camera drops the depth buffer entirely
    PipelineType colorPipeline(const CameraComponent& camera, bool offscreenTarget){
        if (!offscreenTarget)
            return camera.depthTest ? PIP_DEFAULT : PIP_DEFAULT_NODEPTH;
        if (camera.invertCulling)
            return PIP_RTT_INVERT;
        return camera.depthTest ? PIP_RTT : PIP_RTT_NODEPTH;
    }

    // a canvas camera has no depth buffer to fix blending order, so it composites
    // strictly in submission order instead
    bool sortsByDistance(const CameraComponent& camera){
        return camera.depthTest && camera.transparentSort;
    }

    // visible and on one of the camera's layers
    bool isVisibleTo(const Transform& transform, const CameraComponent& camera){
        return transform.visibleInHierarchy && (transform.layersInHierarchy & camera.cullMask);
    }

    // a 2D camera that knows its pixels
    bool snapsTransforms(const CameraComponent& camera){
        return camera.snapTransformsToPixel && camera.type != CameraType::CAMERA_PERSPECTIVE && camera.snapTarget.x > 0 && camera.snapTarget.y > 0 &&
            camera.rightClip != camera.leftClip && camera.topClip != camera.bottomClip;
    }

    // world units of a target pixel along the camera axes
    Vector2 snapPixel(const CameraComponent& camera){
        return Vector2(std::fabs(camera.rightClip - camera.leftClip) / camera.snapTarget.x, std::fabs(camera.topClip - camera.bottomClip) / camera.snapTarget.y);
    }

    // along the view axis, farther draws first
    float viewDepth(const CameraComponent& camera, const Vector3& point, float offset){
        const Matrix4& view = camera.viewMatrix;
        const float depth = -(view[0][2] * point.x + view[1][2] * point.y + view[2][2] * point.z + view[3][2]) - offset;

        // a NaN would break the heap order
        return std::isnan(depth) ? 0.0f : depth;
    }

    Vector3 readSpotMaskTexel(TextureData& source, int x, int y, bool useAlpha){
        x = std::clamp(x, 0, source.getWidth() - 1);
        y = std::clamp(y, 0, source.getHeight() - 1);

        const int channels = source.getChannels();
        const int bytesPerChannel = TextureData::getBytesPerChannel(source.getColorFormat());
        const size_t pixelOffset =
            (static_cast<size_t>(y) * static_cast<size_t>(source.getWidth()) + static_cast<size_t>(x)) *
            static_cast<size_t>(channels) * static_cast<size_t>(bytesPerChannel);
        const unsigned char* pixels = static_cast<const unsigned char*>(source.getData());

        if (source.getColorFormat() == ColorFormat::RED16){
            uint16_t value = 0;
            std::memcpy(&value, pixels + pixelOffset, sizeof(value));
            const float gray = static_cast<float>(value) / 65535.0f;
            return Vector3(gray, gray, gray);
        }
        if (source.getColorFormat() == ColorFormat::RGB9E5){
            return Color::sRGBToLinear(
                static_cast<float>(source.getColorComponent(x, y, 0)) / 255.0f,
                static_cast<float>(source.getColorComponent(x, y, 1)) / 255.0f,
                static_cast<float>(source.getColorComponent(x, y, 2)) / 255.0f);
        }

        if (channels >= 3 && !(useAlpha && channels >= 4)){
            return Color::sRGBToLinear(
                static_cast<float>(pixels[pixelOffset]) / 255.0f,
                static_cast<float>(pixels[pixelOffset + 1]) / 255.0f,
                static_cast<float>(pixels[pixelOffset + 2]) / 255.0f);
        }

        const float gray = static_cast<float>(pixels[pixelOffset + ((useAlpha && channels >= 4) ? 3 : 0)]) / 255.0f;
        return Vector3(gray, gray, gray);
    }

    void rasterizeSpotMaskTile(TextureData& source, int tileIndex, int atlasWidth, std::vector<unsigned char>& atlas){
        const bool useAlpha = source.getColorFormat() == ColorFormat::RGBA && source.hasAlpha();
        const float sourceWidth = static_cast<float>(source.getWidth());
        const float sourceHeight = static_cast<float>(source.getHeight());

        for (int y = 0; y < SPOT_MASK_TILE_SIZE; y++){
            const float sourceY = ((static_cast<float>(y) + 0.5f) / static_cast<float>(SPOT_MASK_TILE_SIZE)) * sourceHeight - 0.5f;
            const int y0 = static_cast<int>(std::floor(sourceY));
            const int y1 = y0 + 1;
            const float fy = sourceY - static_cast<float>(y0);

            for (int x = 0; x < SPOT_MASK_TILE_SIZE; x++){
                const float sourceX = ((static_cast<float>(x) + 0.5f) / static_cast<float>(SPOT_MASK_TILE_SIZE)) * sourceWidth - 0.5f;
                const int x0 = static_cast<int>(std::floor(sourceX));
                const int x1 = x0 + 1;
                const float fx = sourceX - static_cast<float>(x0);

                const Vector3 top = readSpotMaskTexel(source, x0, y0, useAlpha) * (1.0f - fx) +
                                    readSpotMaskTexel(source, x1, y0, useAlpha) * fx;
                const Vector3 bottom = readSpotMaskTexel(source, x0, y1, useAlpha) * (1.0f - fx) +
                                       readSpotMaskTexel(source, x1, y1, useAlpha) * fx;
                const Vector3 value = top * (1.0f - fy) + bottom * fy;

                const size_t texel = static_cast<size_t>(y) * static_cast<size_t>(atlasWidth) +
                                     static_cast<size_t>(tileIndex * SPOT_MASK_TILE_SIZE + x);
                for (int c = 0; c < 3; c++){
                    atlas[texel * SPOT_MASK_CHANNELS + c] =
                        static_cast<unsigned char>(std::round(std::clamp(value[c], 0.0f, 1.0f) * 255.0f));
                }
            }
        }
    }
}

uint32_t RenderSystem::pixelsWhite[64];
uint32_t RenderSystem::pixelsBlack[64];
uint32_t RenderSystem::pixelsNormal[64];

TextureRender RenderSystem::emptyWhite;
TextureRender RenderSystem::emptyArrayWhite;
TextureRender RenderSystem::emptyBlack;
TextureRender RenderSystem::emptyCubeBlack;
TextureRender RenderSystem::emptyCubeWhite;
TextureRender RenderSystem::emptyNormal;
TextureRender RenderSystem::emptyShadowDepth;
TextureRender RenderSystem::shaderSamplers[9];

bool RenderSystem::emptyTexturesCreated = false;

RenderSystem::RenderSystem(Scene* scene): SubSystem(scene){
    instanceViewsDirty = true;
    signature.set(scene->getComponentId<Transform>());

    this->scene = scene;

    gtaoLoaded = false;
    gtaoWidth = 0;
    gtaoHeight = 0;
    gtaoSlotParams = -1;
    gtaoBlurSlotParams = -1;
    currentGTAOTexture = NULL;
    currentSceneDepthTexture = NULL;
    depthPrePassRendered = false;
    currentSceneCopy = NULL;
    currentSceneCopyRect = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
    resumePassRender.setLoadActionLoad();
    resumePassRender.setDepthLoadActionLoad();
    currentUnderwater = NULL;
    currentTarget = NULL;
    hasWaterDepth = false;
    // read by transform updates before the first load
    hasLights = false;
    hasShadows = false;
    onlyDirectionalLights = false;
    hasFog = false;
    hasFogSky = false;
    fogSkyBlend = 0.0f;
    hasIBL = false;
    hasMultipleCameras = false;
    lastMultiCameraDraw = false;
    hasLights2D = false;
    hasShadows2D = false;
    numLights2D = 0;
    animationTime = 0.0;
    passResolution = Vector2(0.0f, 0.0f);
    pixelSnap = Vector4(0.0f, 0.0f, 0.0f, 0.0f);

    ssrLoaded = false;
    ssrWidth = 0;
    ssrHeight = 0;
    ssrSlotParams = -1;
    ssrBlurSlotParams = -1;
    compositeSlotParams = -1;
    for (int s = 0; s < SSR_PROBE_SLOTS; s++){
        compositeProbeSlots[s] = std::pair<int, int>(-1, -1);
        ssrProbeTextures[s] = nullptr;
    }
    compositeOcclusionSlot = std::pair<int, int>(-1, -1);
    ssrProbeCount = 0;
    swapchainRedirect = nullptr;

    blitLoaded = false;
    fixedResolutionActive = false;
    fixedResWidth = 0;
    fixedResHeight = 0;
    fixedResBorder = 0;
    smoothScrollView = Vector2(0.0f, 0.0f);
    blitSlotParams = -1;

    probeFilterLoaded = false;
    skyCaptureElapsed = 0.0f;
    skyFilterPass = 0;
    probeFilterSlotParams = -1;

    postProcessLoaded = false;
    postProcessNeedReload = false;
    postProcessNeedUpdateUniforms = false;
    postProcessWidth = 0;
    postProcessHeight = 0;
    postProcessNeedsDepth = false;
    postProcessNeedsGBuffer = false;

    bloomLoaded = false;
    bloomLevels = 0;
    bloomWidth = 0;
    bloomHeight = 0;
    bloomDownSlotParams = -1;
    bloomUpSlotParams = -1;

    toneMappingLoaded = false;
    toneMappingSlotParams = -1;

    shadowAtlasSlotResolution = 0;
    shadowAtlasCols = 0;
    shadowAtlasRows = 0;
    shadowAtlasUsedSlots = 0;
    needUpdateShadowAtlas = true;
    shadowPointAtlasSlotResolution = 0;
    needUpdateShadowPointAtlas = true;
    needUpdateShadowBindings = false;
    hasShadowAtlas = false;
    hasShadowPointAtlas = false;
    spotMaskAtlasCreated = false;
    waterExclusionMapLayers = 0;
    needUpdateWaterExclusionMaps = true;
    initShadowAtlasRects();
    initShadowPointAtlasRects();

    shadow2DAtlasWidth = 0;
    hasShadow2DAtlas = false;
    occluder2DLoaded = false;
    shadow2DSlotParams = -1;
    occluder2DBufferCapacity = 0;
    occluder2DVertexCount = 0;
    occluder2DNeedUpdateBuffer = false;
    hasReflectionProbes = false;
    capturingReflectionProbe = false;

    for (ComponentId id : {scene->getComponentId<CameraComponent>(), scene->getComponentId<UILayoutComponent>(),
            scene->getComponentId<UIComponent>(), scene->getComponentId<PointsComponent>(), scene->getComponentId<LinesComponent>(),
            scene->getComponentId<LightComponent>(), scene->getComponentId<InstancedMeshComponent>(), scene->getComponentId<TerrainComponent>(),
            scene->getComponentId<TilemapComponent>(), scene->getComponentId<SoundComponent>(), scene->getComponentId<ModelComponent>(),
            scene->getComponentId<BoneComponent>()}){
        spriteLoopComponents.set(id);
    }
}

RenderSystem::~RenderSystem(){
}

void RenderSystem::load(){
    hasLights = false;
    hasShadows = false;
    onlyDirectionalLights = false;
    hasFog = false;
    hasFogSky = false;
    fogSkyBlend = 0.0f;
    hasIBL = false;
    hasReflectionProbes = false;
    hasWaterDepth = false;
    hasMultipleCameras = false;
    lastMultiCameraDraw = false;
    capturingReflectionProbe = false;
    lastBatchSort = true;
    lastMeshLodEnabled = false;
    loadedPipelines = 0;
    hasLights2D = false;
    hasShadows2D = false;
    numLights2D = 0;

    createEmptyTextures();

    update(0); // first update
}

void RenderSystem::destroy(){
    // View teardown keeps the scene alive; retain CPU assets for its next load.
    const bool reloadView = !Engine::isViewLoaded();

    // a scene that stays unwinds its IKs next frame
    if (!reloadView){
        clearIK();
    }

    unsettleSprites();

    for (auto& copy : levelTextures){
        copy.second.destroy();
    }
    levelTextures.clear();

    // Before the transform traversal below, which the camera entities are part of.
    while (!mirrorCameras.empty()){
        destroyMirrorCamera(mirrorCameras.begin()->first);
    }

    destroyFroxels();
    instanceComputes.clear();
    skinCaches.clear();
    clusterProgram.destroy();
    clusterMask.destroyTexture();
    clusterData.destroyTexture();
    previousClusterLights.clear();
    clusterReady = clusterFailed = clustersActive = false;
    clusterLights.params = Vector4(0.f);
    skinningProgram.destroy();
    skinningReady = skinningFailed = false;
    hiZProgram.destroy();
    occlusionProgram.destroy();
    hiZTexture.destroyTexture();
    hiZReady = occlusionReady = hiZFailed = false;
    hiZWidth = hiZHeight = 0;
    meshCullProgram.destroy();
    meshCullReady = meshCullFailed = false;
    meshParticleProgram.destroy();
    meshParticleReady = meshParticleFailed = false;
    pointComputes.clear();
    pointProgram.destroy();
    pointReady = pointFailed = false;
    pointSortProgram.destroy();
    pointSortReady = pointSortFailed = false;
    wakeMaps.clear();
    wakeProgram.destroy();
    wakeReady = wakeFailed = false;
    destroyGTAO();
    destroySSR();
    destroyBlit();
    destroyProbeFilter();
    destroySkyCapture();
    destroyPostProcess();
    destroyBloom();
    destroyToneMapping();
    for (InstanceView& view : instanceViews){
        view.buffer.getRender()->destroyBuffer();
        view.data.clear();
        view.capacity = 0;
    }
    instanceViewsDirty = true;
    shadowAtlasFramebuffer.destroyFramebuffer();
    shadowAtlasSlotResolution = 0;
    shadowAtlasCols = 0;
    shadowAtlasRows = 0;
    shadowAtlasUsedSlots = 0;
    hasShadowAtlas = false;
    shadowPointAtlasFramebuffer.destroyFramebuffer();
    shadowPointAtlasSlotResolution = 0;
    hasShadowPointAtlas = false;
    shadow2DAtlasFramebuffer.destroyFramebuffer();
    shadow2DAtlasWidth = 0;
    hasShadow2DAtlas = false;
    destroyOccluder2DPass();
    if (spotMaskAtlasCreated){
        spotMaskAtlas.destroyTexture();
        spotMaskAtlasCreated = false;
    }
    spotMaskAtlasPixels.clear();
    spotMaskAtlasEntries.fill({});
    if (waterExclusionMapLayers > 0){
        waterExclusionMaps.destroyTexture();
        waterExclusionMapLayers = 0;
    }
    needUpdateWaterExclusionMaps = true;

    auto skys = scene->getComponentArray<SkyComponent>();
    if (skys->size() > 0){
        SkyComponent& sky = skys->getComponentFromIndex(0);
        Entity entity = skys->getEntity(0);
        sky.needReload = reloadView;
        if (reloadView){
            releaseSkyEnvironment(sky);
            sky.needUpdateEnvironment = true;
        }
        destroySky(entity, sky);
    }

    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++){
        WaterComponent& water = waters->getComponentFromIndex(i);
        water.needReload = reloadView;
        destroyWater(waters->getEntity(i), water);
    }

    auto probes = scene->getComponentArray<ReflectionProbeComponent>();
    for (int i = 0; i < probes->size(); i++){
        ReflectionProbeComponent& probe = probes->getComponentFromIndex(i);
        destroyReflectionProbe(probes->getEntity(i), probe);
    }
    // defensive sweep: a runtime can outlive its component (e.g. the probe lost
    // its Transform and updateReflectionProbes never revisited it)
    for (auto& entry : reflectionProbeRuntimes){
        entry.second->captureFramebuffer.destroyFramebuffer();
        entry.second->filteredMap.destroyTexture();
        releaseReflectionProbeMaps(*entry.second);
    }
    reflectionProbeRuntimes.clear();

    auto transforms = scene->getComponentArray<Transform>();
    for (int i = 0; i < transforms->size(); i++){
        Transform& transform = transforms->getComponentFromIndex(i);
        Entity entity = transforms->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<MeshComponent>())){
            MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
            mesh.needReload = reloadView;
            destroyMesh(entity, mesh);
        }else if (signature.test(scene->getComponentId<UIComponent>())){
            UIComponent& ui = scene->getComponent<UIComponent>(entity);
            ui.needReload = reloadView;
            destroyUI(entity, ui);
        }else if (signature.test(scene->getComponentId<PointsComponent>())){
            PointsComponent& points = scene->getComponent<PointsComponent>(entity);
            points.needReload = reloadView;
            destroyPoints(entity, points);
        }else if (signature.test(scene->getComponentId<LinesComponent>())){
            LinesComponent& lines = scene->getComponent<LinesComponent>(entity);
            lines.needReload = reloadView;
            destroyLines(entity, lines);
        }else if (signature.test(scene->getComponentId<LightComponent>())){
            LightComponent& light = scene->getComponent<LightComponent>(entity);
            destroyLight(light);
        }else if (signature.test(scene->getComponentId<CameraComponent>())){
            CameraComponent& camera = scene->getComponent<CameraComponent>(entity);
            destroyCamera(camera, false);
        }
    }

    // Cached GPU arrays cannot survive renderer shutdown, even when CPU assets are retained.
    while (!terrainDetailArrays.empty()){
        destroyTerrainDetailArray(terrainDetailArrays.begin()->first);
    }
}

void RenderSystem::updateFramebuffer(CameraComponent& camera){
    if (camera.framebuffer->isCreated()){
        camera.framebuffer->destroy();
        camera.framebuffer->create();
    }
}

void RenderSystem::createEmptyTextures(){
    if (!emptyTexturesCreated){
        void* data_array[6];
        size_t size_array[6];

        for (int i = 0; i < 64; i++) {
            pixelsNormal[i] = 0xFF808080;
        }

        for (int i = 0; i < 6; i++){
            data_array[i]  = (void*)pixelsNormal;
            size_array[i] = 8 * 8 * 4;
        }

        emptyNormal.createTexture(
                "empty|normal", 8, 8, ColorFormat::RGBA, TextureType::TEXTURE_2D, 1, data_array, size_array, 
                TextureFilter::NEAREST, TextureFilter::NEAREST, TextureWrap::REPEAT, TextureWrap::REPEAT);

        for (int i = 0; i < 64; i++) {
            pixelsWhite[i] = 0xFFFFFFFF;
        }

        for (int i = 0; i < 6; i++){
            data_array[i]  = (void*)pixelsWhite;
            size_array[i] = 8 * 8 * 4;
        }

        emptyWhite.createTexture(
                "empty|white", 8, 8, ColorFormat::RGBA, TextureType::TEXTURE_2D, 1, data_array, size_array,
                TextureFilter::NEAREST, TextureFilter::NEAREST, TextureWrap::REPEAT, TextureWrap::REPEAT);

        emptyArrayWhite.createTexture(
                "empty|array|white", 8, 8, ColorFormat::RGBA, TextureType::TEXTURE_ARRAY, 1, data_array, size_array,
                TextureFilter::NEAREST, TextureFilter::NEAREST, TextureWrap::REPEAT, TextureWrap::REPEAT);

        // white cube fallback for the skybox cube sampler: a color-only sky (no
        // texture) multiplies skyParams.color by this, so white keeps the color intact
        emptyCubeWhite.createTexture(
                "empty|cube|white", 8, 8, ColorFormat::RGBA, TextureType::TEXTURE_CUBE, 6, data_array, size_array,
                TextureFilter::NEAREST, TextureFilter::NEAREST, TextureWrap::REPEAT, TextureWrap::REPEAT);

        for (int i = 0; i < 64; i++) {
            pixelsBlack[i] = 0xFF000000;
        }

        for (int i = 0; i < 6; i++){
            data_array[i]  = (void*)pixelsBlack;
            size_array[i] = 8 * 8 * 4;
        }

        emptyBlack.createTexture(
                "empty|black", 8, 8, ColorFormat::RGBA, TextureType::TEXTURE_2D, 1, data_array, size_array, 
                TextureFilter::NEAREST, TextureFilter::NEAREST, TextureWrap::REPEAT, TextureWrap::REPEAT);
        emptyCubeBlack.createTexture(
                "empty|cube|black", 8, 8, ColorFormat::RGBA, TextureType::TEXTURE_CUBE, 6, data_array, size_array, 
                TextureFilter::NEAREST, TextureFilter::NEAREST, TextureWrap::REPEAT, TextureWrap::REPEAT);

        data_array[0] = (void*)pixelsWhite;
        size_array[0] = 4;
        const TextureFilter filters[3] = {TextureFilter::NEAREST, TextureFilter::LINEAR, TextureFilter::LINEAR_MIPMAP_LINEAR};
        const TextureWrap wraps[3] = {TextureWrap::REPEAT, TextureWrap::CLAMP_TO_EDGE, TextureWrap::MIRRORED_REPEAT};
        for (int f = 0; f < 3; f++){
            for (int w = 0; w < 3; w++){
                shaderSamplers[f * 3 + w].createTexture(
                        "sampler|" + std::to_string(f) + "|" + std::to_string(w), 1, 1, ColorFormat::RGBA, TextureType::TEXTURE_2D, 1, data_array, size_array,
                        filters[f], (f == 0) ? TextureFilter::NEAREST : TextureFilter::LINEAR, wraps[w], wraps[w]);
            }
        }

        emptyTexturesCreated = true;
    }

    // Point-only scenes still declare the projective sampler, so keep a
    // type-compatible binding available even if it is never sampled.
    if (!emptyShadowDepth.isCreated()){
        emptyShadowDepth.createFramebufferTexture(
            TextureType::TEXTURE_2D, true, true, 1, 1,
            TextureFilter::NEAREST, TextureFilter::NEAREST,
            TextureWrap::CLAMP_TO_BORDER, TextureWrap::CLAMP_TO_BORDER);
    }
}

// every scene uses them, so they go with the view
void RenderSystem::destroyEmptyTextures(){
    for (TextureRender* texture : {&emptyWhite, &emptyArrayWhite, &emptyBlack, &emptyCubeBlack, &emptyCubeWhite, &emptyNormal, &emptyShadowDepth}){
        texture->destroyTexture();
    }
    for (TextureRender& sampler : shaderSamplers){
        sampler.destroyTexture();
    }

    emptyTexturesCreated = false;
}

// a light without a range reaches everything
bool RenderSystem::isLightInView(size_t index, const CameraComponent& camera){
    auto lights = scene->getComponentArray<LightComponent>();
    const LightComponent& light = lights->getComponentFromIndex(index);
    if (light.type == LightType::DIRECTIONAL || light.range <= 0.0f)
        return true;

    Transform* transform = scene->findComponent<Transform>(lights->getEntity(index));
    return isInsideCamera(camera.farClip, camera.frustumPlanes, transform ? transform->worldPosition : Vector3::ZERO, light.range);
}

// how far a position is outside the planes of the view, 0 between them
static float getDistanceToView(const CameraComponent& camera, const Vector3& position){
    float distance = 0.0f;
    for (int plane = 0; plane < 6; ++plane){
        if (plane != FRUSTUM_PLANE_FAR || camera.farClip != 0)
            distance = std::max(distance, -camera.frustumPlanes[plane].getDistance(position));
    }
    return distance;
}

// Past MAX_LIGHTS, directional ones go first, then those that fill more of the view, each taken
// as bright up to half its range. One in use counts as 10% nearer.
std::vector<size_t> RenderSystem::chooseLights(const CameraComponent* camera, const Vector3& eye, const std::vector<size_t>& inUse){
    auto lights = scene->getComponentArray<LightComponent>();

    std::vector<std::tuple<int, float, float, size_t>> candidates;
    for (size_t i = 0; i < lights->size(); i++){
        const LightComponent& light = lights->getComponentFromIndex(i);
        if (light.intensity <= 0.0f)
            continue;
        int rank = 0;
        float share = 0.0f;
        float distance = 0.0f;
        if (light.type != LightType::DIRECTIONAL){
            Transform* transform = scene->findComponent<Transform>(lights->getEntity(i));
            rank = (!camera || isLightInView(i, *camera)) ? 1 : 2;
            const Vector3 position = transform ? transform->worldPosition : Vector3::ZERO;
            const float nearer = std::binary_search(inUse.begin(), inUse.end(), i) ? 0.9f : 1.0f;
            const float outside = camera ? getDistanceToView(*camera, position) * nearer : 0.0f;
            distance = (position - eye).length() * nearer;
            // one without a range counts as a new one of the editor
            const float range = (light.range > 0.0f) ? light.range : 10.0f;
            const float size = std::min(0.5f * range / std::max(distance, 0.0001f), 1.0f);
            share = size * size * std::max(1.0f - outside / (0.4f * range), 0.0f);
            distance += 4.0f * outside;
        }
        candidates.push_back({rank, -share, distance, i});
    }
    if (candidates.size() > (size_t)MAX_LIGHTS){
        std::nth_element(candidates.begin(), candidates.begin() + MAX_LIGHTS, candidates.end());
        candidates.resize(MAX_LIGHTS);
    }

    // component order, so a light keeps its slot while the set stays the same
    std::vector<size_t> chosen;
    for (const auto& candidate : candidates){
        chosen.push_back(std::get<3>(candidate));
    }
    std::sort(chosen.begin(), chosen.end());
    return chosen;
}

// A light in view that loses its slot fades out before the next one fades in.
// Those just lit, or that came into view, start at full.
void RenderSystem::selectLights(const CameraComponent& camera, const Vector3& eye, float dt){
    auto lights = scene->getComponentArray<LightComponent>();
    const std::vector<size_t> chosen = chooseLights(&camera, eye, activeLights);
    auto isIn = [](const std::vector<size_t>& list, size_t index){
        return std::binary_search(list.begin(), list.end(), index);
    };

    // the clusters draw a light without a slot, and paused scenes change at once
    const float step = (scene->isClusteredLighting() || animationPaused) ? 1.0f : dt / LIGHT_SWAP_TIME;

    std::vector<size_t> slots;
    std::vector<size_t> entering;
    for (size_t index : chosen){
        const bool justLit = lights->getComponentFromIndex(index).slotFade < 0.0f;
        (justLit || isIn(activeLights, index) ? slots : entering).push_back(index);
    }
    for (size_t index : activeLights){
        if (slots.size() >= (size_t)MAX_LIGHTS || index >= lights->size() || isIn(chosen, index))
            continue;
        const LightComponent& light = lights->getComponentFromIndex(index);
        if (light.intensity > 0.0f && light.slotFade > step && isLightInView(index, camera)){
            slots.push_back(index);
        }
    }
    for (size_t index : entering){
        if (slots.size() < (size_t)MAX_LIGHTS)
            slots.push_back(index);
    }
    std::sort(slots.begin(), slots.end());

    for (size_t i = 0; i < lights->size(); i++){
        LightComponent& light = lights->getComponentFromIndex(i);
        if (light.intensity <= 0.0f){
            light.slotFade = -1.0f;
        }else if (light.slotFade < 0.0f || !isLightInView(i, camera)){
            light.slotFade = 1.0f;
        }else if (!isIn(slots, i)){
            light.slotFade = 0.0f;
        }else{
            light.slotFade = std::min(light.slotFade + (isIn(chosen, i) ? step : -step), 1.0f);
        }
    }

    // shadow slots have their own culled instances
    if (slots != activeLights){
        instanceViewsDirty = true;
    }
    activeLights = std::move(slots);
}

// A view other than the main camera's picks its own lights. The main ones it keeps stay in
// their slots, with shadows and masks; the other slots go to other lights, without them.
void RenderSystem::applyViewLights(const CameraComponent* camera, const Vector3& eye){
    if (activeLights.size() < (size_t)MAX_LIGHTS)
        return;

    std::vector<size_t> chosen = chooseLights(camera, eye, activeLights);
    std::vector<size_t> nearer;
    std::set_difference(chosen.begin(), chosen.end(), activeLights.begin(), activeLights.end(), std::back_inserter(nearer));
    size_t next = 0;
    for (int slot = 0; slot < MAX_LIGHTS && next < nearer.size(); slot++){
        if (!std::binary_search(chosen.begin(), chosen.end(), activeLights[slot])){
            setLightSlot(slot, nearer[next++]);
        }
    }
}

void RenderSystem::setLightSlot(int slot, size_t index){
    auto lights = scene->getComponentArray<LightComponent>();
    const LightComponent& light = lights->getComponentFromIndex(index);
    Transform* transform = scene->findComponent<Transform>(lights->getEntity(index));
    Vector3 position = transform ? transform->worldPosition : Vector3::ZERO;
    // no position, so where its first cascades end
    if (light.type == LightType::DIRECTIONAL){
        const int last = (int)getShadowCascades(light) - 1;
        for (int c = 0; c < 3; c++)
            position[c] = light.cameras[std::min(c, last)].nearFar.y;
    }

    int type = 0;
    if (light.type == LightType::POINT)
        type = 1;
    if (light.type == LightType::SPOT)
        type = 2;

    fs_lighting.direction_range[slot] = Vector4(light.worldDirection.x, light.worldDirection.y, light.worldDirection.z, light.range);
    fs_lighting.color_intensity[slot] = Vector4(light.color.x, light.color.y, light.color.z, light.intensity);
    fs_lighting.position_type[slot] = Vector4(position.x, position.y, position.z, (float)type);
    fs_lighting.inCon_ouCon_shadows_cascades[slot] = Vector4(light.innerConeCos, light.outerConeCos, light.shadowMapIndex, getShadowCascades(light));
    fs_lighting.spotUp_maskAspect[slot] = Vector4(
        light.worldUp.x,
        light.worldUp.y,
        light.worldUp.z,
        (light.type == LightType::SPOT && light.spotMaskReady) ? light.spotMaskAspect : 0.0f);
}

void RenderSystem::checkLightsAndShadow(){
    hasLights = false;
    hasShadows = false;

    auto lights = scene->getComponentArray<LightComponent>();

    if (scene->getLightState() == LightState::AUTO){
        if (lights->size() > 0)
            hasLights = true;
    }else if (scene->getLightState() == LightState::ON){
        hasLights = true;
    }

    for (size_t i = 0; i < lights->size(); i++){
        LightComponent& light = lights->getComponentFromIndex(i);
        if (light.shadows){
            hasShadows = true;
        }
    }

    // 2D lights are gated only by their own component count, NOT by
    // scene->getLightState(): the editor forces LightState::OFF in 2D scenes
    // to keep 3D lights out of them, but 2D lights must still work there.
    hasLights2D = false;
    hasShadows2D = false;

    auto lights2d = scene->getComponentArray<Light2DComponent>();
    numLights2D = lights2d->size();
    if (numLights2D > MAX_LIGHTS_2D)
        numLights2D = MAX_LIGHTS_2D;

    if (numLights2D > 0)
        hasLights2D = true;
}

unsigned int RenderSystem::getShadowCascades(const LightComponent& light) const{
    // an orthographic camera has one cascade
    const CameraComponent* camera = scene->findComponent<CameraComponent>(scene->getRenderCamera());
    if (camera && camera->type != CameraType::CAMERA_PERSPECTIVE)
        return 1;

    static_assert(MAX_SHADOWCASCADES >= 1 && MAX_SHADOWCASCADES <= 6, "A light has a camera for up to 6 cascades");
    return std::clamp(light.numShadowCascades, 1u, (unsigned int)MAX_SHADOWCASCADES);
}

bool RenderSystem::loadLights(int numLights){
    int freeProjectiveSlot = 0;
    int freePointSlot = 0;
    unsigned int maxProjectiveSlotResolution = 0;
    unsigned int maxPointSlotResolution = 0;

    auto lights = scene->getComponentArray<LightComponent>();

    // every light, so the shadow passes skip the unselected ones
    for (size_t i = 0; i < lights->size(); i++){
        lights->getComponentFromIndex(i).shadowMapIndex = -1;
    }

    for (int i = 0; i < numLights; i++){
        LightComponent& light = lights->getComponentFromIndex(activeLights[i]);
        
        if (light.shadows){
            if (light.type == LightType::DIRECTIONAL &&
                (light.numShadowCascades < 1 || light.numShadowCascades > MAX_SHADOWCASCADES)){
                unsigned int requestedCascades = light.numShadowCascades;
                light.numShadowCascades = std::clamp(
                    light.numShadowCascades, 1u, (unsigned int)MAX_SHADOWCASCADES);
                Log::warn("Shadow cascades clamped from %u to %u", requestedCascades, light.numShadowCascades);
            }

            if (light.needUpdateShadowMap){
                needUpdateShadowAtlas = true;
                needUpdateShadowPointAtlas = true;
                needUpdateShadowBindings = true;
                light.needUpdateShadowMap = false;
            }
        }
    }

    for (int i = 0; i < numLights; i++){
        LightComponent& light = lights->getComponentFromIndex(activeLights[i]);
        if (!light.shadows) continue;

        if (light.type == LightType::SPOT){
            if (freeProjectiveSlot < MAX_SHADOW_ATLAS_SLOTS){
                light.shadowMapIndex = freeProjectiveSlot;
                freeProjectiveSlot++;
                maxProjectiveSlotResolution = std::max(maxProjectiveSlotResolution, light.mapResolution);
            }
        }else if (light.type == LightType::DIRECTIONAL){
            const int cascades = getShadowCascades(light);
            if ((freeProjectiveSlot + cascades) <= MAX_SHADOW_ATLAS_SLOTS){
                light.shadowMapIndex = freeProjectiveSlot;
                freeProjectiveSlot += cascades;
                maxProjectiveSlotResolution = std::max(maxProjectiveSlotResolution, light.mapResolution);
            }
        }
    }

    for (int i = 0; i < numLights; i++){
        LightComponent& light = lights->getComponentFromIndex(activeLights[i]);
        if (!light.shadows || light.type != LightType::POINT) continue;

        if ((freePointSlot + SHADOW_CUBE_FACES) <= MAX_POINT_SHADOW_ATLAS_SLOTS){
            light.shadowMapIndex = freePointSlot;
            freePointSlot += SHADOW_CUBE_FACES;
            maxPointSlotResolution = std::max(maxPointSlotResolution, light.mapResolution);
        }
    }

    if (freeProjectiveSlot > 0){
        if (!ensureShadowAtlas(maxProjectiveSlotResolution, freeProjectiveSlot)){
            Log::warn("Failed to create projective shadow atlas");
            for (int i = 0; i < numLights; i++){
                LightComponent& light = lights->getComponentFromIndex(activeLights[i]);
                if (light.shadows && light.type != LightType::POINT){
                    light.shadowMapIndex = -1;
                }
            }
        }
    }else{
        if (hasShadowAtlas || shadowAtlasFramebuffer.isCreated()){
            needUpdateShadowBindings = true;
        }
        shadowAtlasFramebuffer.destroyFramebuffer();
        shadowAtlasSlotResolution = 0;
        shadowAtlasCols = 0;
        shadowAtlasRows = 0;
        shadowAtlasUsedSlots = 0;
        initShadowAtlasRects();
        hasShadowAtlas = false;
    }

    if (freePointSlot > 0){
        if (!ensureShadowPointAtlas(maxPointSlotResolution)){
            Log::warn("Failed to create point shadow atlas");
            for (int i = 0; i < numLights; i++){
                LightComponent& light = lights->getComponentFromIndex(activeLights[i]);
                if (light.shadows && light.type == LightType::POINT){
                    light.shadowMapIndex = -1;
                }
            }
        }
    }else{
        if (hasShadowPointAtlas || shadowPointAtlasFramebuffer.isCreated()){
            needUpdateShadowBindings = true;
        }
        shadowPointAtlasFramebuffer.destroyFramebuffer();
        shadowPointAtlasSlotResolution = 0;
        hasShadowPointAtlas = false;
    }

    return true;
}

void RenderSystem::updateSpotMaskAtlas(int numLights){
    auto lights = scene->getComponentArray<LightComponent>();
    std::array<SpotMaskAtlasEntry, MAX_LIGHTS> newEntries;
    std::array<TextureData*, MAX_LIGHTS> sources{};
    std::array<std::shared_ptr<std::array<TextureData, 6>>, MAX_LIGHTS> sourceOwners;
    std::array<bool, MAX_LIGHTS> previousReady{};
    std::array<float, MAX_LIGHTS> previousAspects{};
    std::array<int, MAX_LIGHTS> committedSlots;
    committedSlots.fill(-1);

    for (int i = 0; i < MAX_LIGHTS; i++){
        if (i >= numLights){
            continue;
        }

        LightComponent& light = lights->getComponentFromIndex(activeLights[i]);
        previousReady[i] = light.spotMaskReady;
        previousAspects[i] = light.spotMaskAspect;

        if (light.type == LightType::SPOT && !light.spotMask.empty() && !light.spotMask.isFramebuffer()){
            const std::string sourceId = light.spotMask.getId();

            auto acceptSource = [&](const std::shared_ptr<std::array<TextureData, 6>>& owner){
                if (!owner){
                    return false;
                }

                TextureData& source = owner->at(0);
                if (!source.getData() || source.getWidth() <= 0 || source.getHeight() <= 0 || source.getChannels() <= 0){
                    return false;
                }

                sourceOwners[i] = owner;
                sources[i] = &sourceOwners[i]->at(0);
                newEntries[i].sourceId = sourceId;
                newEntries[i].sourceOwner = owner.get();
                newEntries[i].sourcePixels = source.getData();
                newEntries[i].width = source.getWidth();
                newEntries[i].height = source.getHeight();
                newEntries[i].aspect = std::clamp(
                    static_cast<float>(source.getWidth()) / static_cast<float>(source.getHeight()),
                    0.1f, 10.0f);
                return true;
            };

            std::shared_ptr<std::array<TextureData, 6>> pooledSource = TextureDataPool::get(sourceId);
            bool hasSource = acceptSource(pooledSource);

            if (!hasSource){
                // from any slot, as the light selection can move a light to another one
                for (int j = 0; j < MAX_LIGHTS; j++){
                    const SpotMaskAtlasEntry& committedEntry = spotMaskAtlasEntries[j];
                    if (spotMaskAtlasCreated &&
                        pooledSource &&
                        pooledSource.get() == committedEntry.sourceOwner &&
                        sourceId == committedEntry.sourceId &&
                        !committedEntry.empty()){
                        committedSlots[i] = j;
                        break;
                    }
                }

                if (committedSlots[i] >= 0){
                    newEntries[i] = spotMaskAtlasEntries[committedSlots[i]];
                }else{
                    TextureLoadResult result = light.spotMask.load();
                    if (result.state == ResourceLoadState::Finished){
                        acceptSource(result.data);
                    }
                }
            }
        }
    }

    auto applyCommittedReadiness = [&](){
        for (int i = 0; i < numLights; i++){
            LightComponent& light = lights->getComponentFromIndex(activeLights[i]);
            const bool ready =
                spotMaskAtlasCreated &&
                !newEntries[i].empty() &&
                newEntries[i] == spotMaskAtlasEntries[i];

            light.spotMaskReady = ready;
            light.spotMaskAspect = ready ? spotMaskAtlasEntries[i].aspect : 1.0f;

            if (previousReady[i] != light.spotMaskReady ||
                std::abs(previousAspects[i] - light.spotMaskAspect) > 0.0001f){
                light.needUpdateShadowCamera = true;
            }
        }

        for (size_t i = 0; i < lights->size(); i++){
            if (std::binary_search(activeLights.begin(), activeLights.end(), i))
                continue;
            LightComponent& light = lights->getComponentFromIndex(i);
            if (light.spotMaskReady || std::abs(light.spotMaskAspect - 1.0f) > 0.0001f){
                light.spotMaskReady = false;
                light.spotMaskAspect = 1.0f;
                light.needUpdateShadowCamera = true;
            }
        }
    };

    if (spotMaskAtlasCreated && newEntries == spotMaskAtlasEntries){
        applyCommittedReadiness();
        return;
    }
    if (!Engine::isViewLoaded()){
        applyCommittedReadiness();
        return;
    }

    const bool hasSpotMasks = std::any_of(
        newEntries.begin(),
        newEntries.end(),
        [](const SpotMaskAtlasEntry& entry){ return !entry.empty(); });
    if (!hasSpotMasks){
        if (spotMaskAtlasCreated){
            spotMaskAtlas.destroyTexture();
            spotMaskAtlasCreated = false;
        }
        spotMaskAtlasEntries.fill({});
        spotMaskAtlasPixels.clear();
        applyCommittedReadiness();
        return;
    }

    const int atlasWidth = SPOT_MASK_TILE_SIZE * MAX_LIGHTS;
    // bytes across the atlas, and across a tile
    const size_t rowSize = static_cast<size_t>(atlasWidth) * SPOT_MASK_CHANNELS;
    const size_t tileSize = static_cast<size_t>(SPOT_MASK_TILE_SIZE) * SPOT_MASK_CHANNELS;
    const size_t atlasSize = rowSize * static_cast<size_t>(SPOT_MASK_TILE_SIZE);
    std::vector<unsigned char> newPixels = spotMaskAtlasPixels;
    const bool rebuildAllTiles = newPixels.size() != atlasSize;
    if (rebuildAllTiles){
        newPixels.assign(atlasSize, 255);
    }

    for (int i = 0; i < MAX_LIGHTS; i++){
        if (sources[i] &&
            (rebuildAllTiles || !spotMaskAtlasCreated || !(newEntries[i] == spotMaskAtlasEntries[i]))){
            rasterizeSpotMaskTile(*sources[i], i, atlasWidth, newPixels);
        }else if (committedSlots[i] >= 0 && committedSlots[i] != i){
            for (int y = 0; y < SPOT_MASK_TILE_SIZE; y++){
                const size_t row = static_cast<size_t>(y) * rowSize;
                std::copy_n(
                    spotMaskAtlasPixels.begin() + row + static_cast<size_t>(committedSlots[i]) * tileSize,
                    tileSize,
                    newPixels.begin() + row + static_cast<size_t>(i) * tileSize);
            }
        }else if (newEntries[i].empty() &&
                  (rebuildAllTiles || !spotMaskAtlasEntries[i].empty())){
            for (int y = 0; y < SPOT_MASK_TILE_SIZE; y++){
                auto row = newPixels.begin() + static_cast<size_t>(y) * rowSize + static_cast<size_t>(i) * tileSize;
                std::fill(row, row + tileSize, 255);
            }
        }
    }

    void* data[6] = {};
    size_t size[6] = {};
    data[0] = newPixels.data();
    size[0] = newPixels.size();

    TextureRender newAtlas;
    const bool newAtlasCreated = newAtlas.createTexture(
        "spot-mask-atlas",
        atlasWidth,
        SPOT_MASK_TILE_SIZE,
        ColorFormat::RGBA,
        TextureType::TEXTURE_2D,
        1,
        data,
        size,
        TextureFilter::LINEAR,
        TextureFilter::LINEAR,
        TextureWrap::CLAMP_TO_EDGE,
        TextureWrap::CLAMP_TO_EDGE);

    if (!newAtlasCreated){
        newAtlas.destroyTexture();
        applyCommittedReadiness();
        return;
    }

    if (spotMaskAtlasCreated){
        spotMaskAtlas.destroyTexture();
    }
    spotMaskAtlas = newAtlas;
    spotMaskAtlasCreated = true;
    spotMaskAtlasPixels = std::move(newPixels);
    spotMaskAtlasEntries = newEntries;
    applyCommittedReadiness();

    // The atlas owns its resampled copy, so honor the source Texture's normal
    // release-after-upload policy instead of retaining full-resolution pixels.
    for (int i = 0; i < numLights; i++){
        LightComponent& light = lights->getComponentFromIndex(activeLights[i]);
        if (sourceOwners[i] && light.spotMask.isReleaseDataAfterLoad()){
            sourceOwners[i]->at(0).releaseImageData();
            spotMaskAtlasEntries[i].sourcePixels = nullptr;
        }
    }
}

void RenderSystem::loadSpotMaskTexture(ShaderData& shaderData, ObjectRender& render){
    render.addTexture(
        shaderData.getTextureIndex(TextureShaderType::SPOTMASKATLAS),
        ShaderStageType::FRAGMENT,
        spotMaskAtlasCreated ? &spotMaskAtlas : &emptyWhite);
}

void RenderSystem::processLights(int numLights, CameraComponent& camera, Transform& cameraTransform){
    auto lights = scene->getComponentArray<LightComponent>();

    for (int i = 0; i < numLights; i++){
        LightComponent& light = lights->getComponentFromIndex(activeLights[i]);

        if (light.shadows){
            if (light.shadowMapIndex >= 0){
                size_t numMaps = 1;
                if (light.type == LightType::DIRECTIONAL){
                    numMaps = getShadowCascades(light);
                }else if (light.type == LightType::POINT){
                    numMaps = SHADOW_CUBE_FACES;
                }

                for (int c = 0; c < (int)numMaps; c++){
                    if (light.type == LightType::POINT){
                        fs_shadows.pointBias_texSize_nearFar[light.shadowMapIndex+c] = Vector4(
                            light.shadowBias,
                            (float)shadowPointAtlasSlotResolution,
                            light.cameras[c].nearFar.x,
                            light.cameras[c].nearFar.y);
                    }else{
                        fs_shadows.lightViewProjectionMatrix[light.shadowMapIndex+c] = light.cameras[c].lightViewProjectionMatrix;

                        float projScale = std::max(std::abs(light.cameras[c].lightProjectionMatrix[0][0]),
                                                   std::abs(light.cameras[c].lightProjectionMatrix[1][1]));
                        float texelSizeWorld = (projScale > 0.0f) ? 2.0f / (projScale * (float)shadowAtlasSlotResolution) : 0.0f;
                        // the last cascade fades out, unless the view ends with it
                        float endFade = 0.0f;
                        if (light.type == LightType::DIRECTIONAL && c + 1 == (int)numMaps && light.shadowCameraNearFar.y < getCameraNearFar(camera).y)
                            endFade = std::min(0.1f * light.cameras[c].nearFar.y, light.cameras[c].nearFar.y - light.cameras[c].nearFar.x);
                        fs_shadows.shadowParams[light.shadowMapIndex+c] = Vector4(light.shadowNormalBias * texelSizeWorld, light.cameras[c].splitBlend, endFade, 0.0);

                        fs_shadows.bias_texSize_nearFar[light.shadowMapIndex+c] = Vector4(
                            light.shadowBias,
                            (float)shadowAtlasSlotResolution,
                            light.cameras[c].nearFar.x,
                            light.cameras[c].nearFar.y);
                    }
                }
            }
            // shadowMapIndex < 0 means the atlas had no free slot for this light this
            // frame: it is passed to the shader (inCon_ouCon_shadows_cascades.z) which
            // treats a negative index as "no shadow". The light keeps its shadow intent
            // and reclaims a slot automatically once one frees up.
        }

        setLightSlot(i, activeLights[i]);
        // squared, for even steps on the screen
        fs_lighting.color_intensity[i].w *= light.slotFade * light.slotFade;
    }

    // PCF tap radius of the 3D shadow filter, packed into cameraDir.w
    // (kernel = (2*radius+1)^2 taps; uniform-driven, no shader variant)
    float pcfRadius = 1.0f;
    switch (scene->getShadowQuality()){
        case ShadowQuality::NONE:   pcfRadius = 0.0f; break;
        case ShadowQuality::LOW:    pcfRadius = 1.0f; break;
        case ShadowQuality::MEDIUM: pcfRadius = 2.0f; break;
        case ShadowQuality::HIGH:   pcfRadius = 3.0f; break;
    }

    // w: 1 for perspective cameras
    fs_lighting.eyePos = Vector4(cameraTransform.worldPosition.x, cameraTransform.worldPosition.y, cameraTransform.worldPosition.z,
                                 camera.type == CameraType::CAMERA_PERSPECTIVE ? 1.0f : 0.0f);
    fs_lighting.cameraDir = Vector4(camera.worldDirection.x, camera.worldDirection.y, camera.worldDirection.z, pcfRadius);
    fs_lighting.globalIllum = Vector4(scene->getGlobalIlluminationColorLinear(), scene->getGlobalIlluminationIntensity());

    fs_lighting.envColor = Vector4(1.0, 1.0, 1.0, 0.0);
    if (hasIBL){
        auto skys = scene->getComponentArray<SkyComponent>();
        if (skys->size() > 0){
            fs_lighting.envColor = getSkyLighting(skys->getComponentFromIndex(0));
        }
    }

    // Setting intensity of other lights to zero
    fs_lighting.viewportOrigin.z = (float)numLights;
    for (int i = numLights; i < MAX_LIGHTS; i++){
        fs_lighting.color_intensity[i].w = 0.0;
        fs_lighting.spotUp_maskAspect[i].w = 0.0;
    }
}

bool RenderSystem::loadLights2D(){
    bool prevHasShadows2D = hasShadows2D;
    hasShadows2D = false;

    auto lights2d = scene->getComponentArray<Light2DComponent>();
    auto occluders = scene->getComponentArray<Occluder2DComponent>();

    bool anyOccluder = false;
    for (int i = 0; i < occluders->size(); i++){
        if (occluders->getComponentFromIndex(i).enabled){
            anyOccluder = true;
            break;
        }
    }

    int freeRow = 0;
    unsigned int maxResolution = 0;
    for (int i = 0; i < numLights2D; i++){
        Light2DComponent& light = lights2d->getComponentFromIndex(i);

        light.shadowMapIndex = -1;

        if (light.shadows && anyOccluder){
            light.shadowMapIndex = freeRow++;
            maxResolution = std::max(maxResolution, light.mapResolution);
        }
    }

    hasShadows2D = (freeRow > 0);

    if (hasShadows2D){
        if (!ensureShadow2DAtlas(maxResolution)){
            Log::warn("Failed to create 2D shadow atlas");
            for (int i = 0; i < numLights2D; i++){
                lights2d->getComponentFromIndex(i).shadowMapIndex = -1;
            }
            hasShadows2D = false;
        }
    }

    if (!hasShadows2D){
        if (hasShadow2DAtlas){
            needUpdateShadowBindings = true;
        }
        hasShadow2DAtlas = false;
    }

    // USE_SHADOWS_2D is baked into mesh shader variants, so a flip (first shadow
    // light + occluder appearing, or the last one going away) rebuilds meshes
    if (hasShadows2D != prevHasShadows2D){
        needReloadMeshes();
    }

    return true;
}

bool RenderSystem::ensureShadow2DAtlas(unsigned int width){
    int maxTextureSize = sg_query_limits().max_image_size_2d;
    if (maxTextureSize < 1){
        maxTextureSize = 4096;
    }
    if (width < 1){
        width = 1;
    }
    if ((int)width > maxTextureSize){
        Log::warn("2D shadow atlas width clamped from %u to %d (GPU max texture size)", width, maxTextureSize);
        width = (unsigned int)maxTextureSize;
    }

    if (shadow2DAtlasFramebuffer.isCreated() && shadow2DAtlasWidth == width){
        if (!hasShadow2DAtlas){
            needUpdateShadowBindings = true;
        }
        hasShadow2DAtlas = true;
        return true;
    }

    shadow2DAtlasFramebuffer.destroyFramebuffer();
    if (!shadow2DAtlasFramebuffer.createFramebuffer(
            TextureType::TEXTURE_2D, (int)width, MAX_LIGHTS_2D,
            TextureFilter::NEAREST, TextureFilter::NEAREST,
            TextureWrap::CLAMP_TO_EDGE, TextureWrap::CLAMP_TO_EDGE, true)){
        hasShadow2DAtlas = false;
        return false;
    }

    shadow2DAtlasWidth = width;
    hasShadow2DAtlas = true;
    needUpdateShadowBindings = true;
    return true;
}

void RenderSystem::processLights2D(){
    auto lights2d = scene->getComponentArray<Light2DComponent>();

    for (int i = 0; i < numLights2D; i++){
        Light2DComponent& light = lights2d->getComponentFromIndex(i);
        Entity entity = lights2d->getEntity(i);
        Transform* transform = scene->findComponent<Transform>(entity);

        Vector3 worldPosition;
        if (transform){
            worldPosition = Vector3(transform->worldPosition);
        }

        fs_lighting2d.position_range[i] = Vector4(worldPosition.x, worldPosition.y, light.height, std::max(light.range, 0.001f));
        fs_lighting2d.color_intensity[i] = Vector4(light.color.x, light.color.y, light.color.z, light.intensity);
        fs_lighting2d.falloff_shadow[i] = Vector4(light.falloff, (float)light.shadowMapIndex, light.shadowSoftness, light.shadowBias);
    }

    Vector3 ambient = scene->getAmbientLight2DColorLinear() * scene->getAmbientLight2DIntensity();
    fs_lighting2d.ambient = Vector4(ambient.x, ambient.y, ambient.z, (float)numLights2D);

    // PCF tap radius from the scene's 2D shadow quality (taps = 2*radius + 1)
    float pcfRadius = 2.0f;
    switch (scene->getShadow2DQuality()){
        case ShadowQuality::NONE:   pcfRadius = 0.0f; break;
        case ShadowQuality::LOW:    pcfRadius = 2.0f; break;
        case ShadowQuality::MEDIUM: pcfRadius = 4.0f; break;
        case ShadowQuality::HIGH:   pcfRadius = 6.0f; break;
    }

    // rows without shadows keep shadowMapIndex -1 and never sample the atlas
    float atlasW = (hasShadow2DAtlas && shadow2DAtlasWidth > 0) ? (float)shadow2DAtlasWidth : 1.0f;
    fs_lighting2d.atlasInfo = Vector4(1.0f / atlasW, 1.0f / (float)MAX_LIGHTS_2D, atlasW, pcfRadius);
}

namespace {
    // independent of screen resolution, one 8x8 workgroup per tile
    struct FroxelGrid {
        int columns, rows, slices;
    };
    FroxelGrid getFroxelGrid(FogQuality quality){
        switch (quality){
            case FogQuality::MEDIUM: return {192, 108, 96}; // 15 MiB
            case FogQuality::HIGH:   return {256, 144, 128}; // 36 MiB
            default:                 return {128, 72, 64};  // 4.5 MiB
        }
    }
    struct FroxelParams {
        Matrix4 inverseVP;
        Vector4 eye, forwardRange, medium, heightPhase, toSun, radiance;
        Matrix4 lightVP[4];
        Vector4 atlas[4], splits[4];
    };
}

void RenderSystem::destroyFroxelHistory(){
    auto& history = froxelHistory;
    for (auto& texture : history.visibility) texture.destroyTexture();
    history.program.destroy();
    history.ready = history.failed = false;
    history.frame = 0;
}

void RenderSystem::ensureFroxelHistory(){
    auto& history = froxelHistory;
    if (history.ready || history.failed || Engine::isAsyncThread()) return;
    if (!TextureRender::supportsStorageImage(ColorFormat::RGBA)){
        history.failed = true;
        Log::warn("RGBA storage images unavailable, using single-frame volumetric fog");
        return;
    }
    const auto result = requestCompute(ShaderType::FROXEL, 1);
    if (result.state == ResourceLoadState::Loading || result.state == ResourceLoadState::NotStarted) return;
    const FroxelGrid grid = getFroxelGrid(froxelQuality);
    if (result.state == ResourceLoadState::Finished && history.program.create(result.data) &&
        history.visibility[0].createStorageImage3D("Fog visibility A", grid.columns, grid.rows, grid.slices, ColorFormat::RGBA) &&
        history.visibility[1].createStorageImage3D("Fog visibility B", grid.columns, grid.rows, grid.slices, ColorFormat::RGBA)){
        history.ready = true;
        return;
    }
    destroyFroxelHistory();
    history.failed = true;
    Log::warn("Temporal fog unavailable, using single-frame volumetric fog");
}

void RenderSystem::destroyFroxels(){
    destroyFroxelHistory();
    froxelTexture.destroyTexture();
    froxelProgram.destroy();
    froxelReady = false;
    froxelFailed = false;
}

void RenderSystem::updateFroxels(bool enabled, FogQuality quality){
    if ((!enabled && !froxelReady && !froxelFailed) || Engine::isAsyncThread()) return;
    const bool wasReady = froxelReady;
    const bool resized = quality != froxelQuality;
    if ((!enabled || resized) && (froxelReady || froxelFailed)) destroyFroxels();
    froxelQuality = quality;
    if (enabled && !froxelReady && !froxelFailed && TextureRender::supportsStorageImage(ColorFormat::RGBA16F)){
        const auto result = requestCompute(ShaderType::FROXEL);
        if (result.state == ResourceLoadState::Finished){
            const FroxelGrid grid = getFroxelGrid(quality);
            froxelReady = froxelProgram.create(result.data) &&
                froxelTexture.createStorageImage3D("Volumetric fog", grid.columns, grid.rows, grid.slices, ColorFormat::RGBA16F);
            if (!froxelReady) froxelProgram.destroy();
            froxelFailed = !froxelReady;
        }else if (result.state == ResourceLoadState::Failed){
            froxelFailed = true;
        }
        if (froxelFailed) Log::warn("Volumetric fog unavailable, using analytic fog");
    }
    // materials keep the volume they loaded with
    if (wasReady != froxelReady || (wasReady && resized)){
        needReloadMeshes();
        needReloadWater();
    }
}

void RenderSystem::drawFroxels(Entity cameraEntity, const CameraComponent& camera){
    if (!froxelReady || !hasFog || camera.type == CameraType::CAMERA_UI || currentUnderwater) return;
    // All materials in this view use world distances, including analytic fallbacks
    // and frames where no light contributes to the volume.
    fs_fog.height.z = 1.0f;
    if (!hasLights) return;
    auto lights = scene->getComponentArray<LightComponent>();
    const LightComponent* sun = nullptr;
    Entity sunEntity = NULL_ENTITY;
    bool lamps = clusterLights.params.w > 0.0f;
    for (size_t index : activeLights){
        const auto& light = lights->getComponentFromIndex(index);
        if (light.type != LightType::DIRECTIONAL){
            lamps = true;
        }else if (!sun && light.intensity > 0.0f && light.worldDirection != Vector3::ZERO){
            sun = &light;
            sunEntity = lights->getEntity(index);
        }
    }
    if (!sun && !lamps) return;
    const float extent = std::min(froxelDistance, camera.farClip - (effectView.perspective ? 0.0f : camera.nearClip));
    if (extent <= 0.0f) return;
    FroxelParams params = {};
    params.inverseVP = camera.viewProjectionMatrix.inverse();
    if (!params.inverseVP.isValid()) return;
    params.eye = fs_fog.eye;
    params.forwardRange = Vector4(effectView.forward.x, effectView.forward.y, effectView.forward.z, extent);
    params.medium = Vector4(fs_fog.color_type.w, std::max(0.0f, fs_fog.density_start_end.x),
                            fs_fog.density_start_end.z, fs_fog.density_start_end.w);
    params.heightPhase = Vector4(fs_fog.height.x, fs_fog.height.y, froxelAnisotropy, 0.0f);
    const Vector3 direction = sun ? -sun->worldDirection.normalized() : Vector3::ZERO;
    params.toSun = Vector4(direction.x, direction.y, direction.z, 0.0f);
    if (sun){
        params.radiance = Vector4(sun->color.x * sun->intensity, sun->color.y * sun->intensity, sun->color.z * sun->intensity, 0.0f);
    }
    if (sun && hasShadows && hasShadowAtlas && sun->shadows && sun->shadowMapIndex >= 0){
        for (unsigned int c = 0; c < getShadowCascades(*sun) && c < 4; ++c){
            const int slot = sun->shadowMapIndex + c;
            if (slot >= MAX_SHADOW_ATLAS_SLOTS) break;
            params.lightVP[c] = fs_shadows.lightViewProjectionMatrix[slot];
            params.atlas[c] = fs_shadows.atlasRect[slot];
            params.splits[c] = fs_shadows.bias_texSize_nearFar[slot];
            params.heightPhase.w += 1.0f;
        }
    }
    // lamps have shadows and masks too, those of the clusters do not
    const std::vector<ComputeRender::Uniforms> lampUniforms = {
        {"u_fs_lighting", &fs_lighting, sizeof(fs_lighting)},
        {"u_fs_shadows", &fs_shadows, sizeof(fs_shadows)},
        {"ClusterLamps", &clusterLights, sizeof(clusterLights)}};
    const std::vector<ComputeRender::Image> lampTextures = {
        {"u_shadowAtlas", (hasShadows && hasShadowAtlas) ? &shadowAtlasFramebuffer.getDepthTexture() : &emptyShadowDepth},
        {"u_shadowPointAtlas", hasShadowPointAtlas ? &shadowPointAtlasFramebuffer.getColorTexture() : &emptyWhite},
        {"u_spotMaskAtlas", spotMaskAtlasCreated ? &spotMaskAtlas : &emptyWhite}};
    const FroxelGrid grid = getFroxelGrid(froxelQuality);
    const int groupsX = (grid.columns + 7) / 8;
    const int groupsY = (grid.rows + 7) / 8;
    auto& history = froxelHistory;
    bool submitted = false;
    const bool temporalShadows = froxelTemporal && params.heightPhase.w > 0.0f;
    if (temporalShadows) ensureFroxelHistory();
    if (temporalShadows && history.ready){
        // Cuts and skipped passes invalidate history. Medium, phase and light color
        // are evaluated from this frame's parameters, never accumulated.
        const bool reuse = history.frame && history.lastDraw + 1 == froxelDraw &&
            history.camera == cameraEntity && history.sun == sunEntity &&
            history.projection == camera.projectionMatrix && history.extent == extent &&
            history.cascades == params.heightPhase.w && history.direction.dotProduct(direction) > 0.9999f &&
            history.forward.dotProduct(effectView.forward) > 0.9f &&
            history.eye.distance(effectView.eye) < extent * 0.1f;
        if (!reuse) history.frame = 0;
        struct {
            Matrix4 previousVP;
            Vector4 depthPlane, jitter;
        } temporal = {};
        if (reuse){
            temporal.previousVP = history.viewProjection;
            const Vector3 axis = history.forward / extent;
            const float nearOffset = effectView.perspective ? 0.0f : camera.nearClip / extent;
            temporal.depthPlane = Vector4(axis.x, axis.y, axis.z, -history.eye.dotProduct(axis) - nearOffset);
            // Eight stratified sub-cell offsets with zero mean over a cycle.
            const unsigned int i = (history.frame - 1) % 8;
            auto offset = [](unsigned int v){ return (float(v % 8) - 3.5f) / 8.0f; };
            const bool stationary = history.viewProjection == camera.viewProjectionMatrix;
            temporal.jitter = Vector4(0.7f * offset(3*i), 0.7f * offset(5*i + 2), offset(7*i + 4),
                                      stationary ? 2.0f : 1.0f);
        }
        const unsigned int write = history.frame % 2;
        auto uniforms = lampUniforms;
        uniforms.push_back({"Froxels", &params, sizeof(params)});
        uniforms.push_back({"History", &temporal, sizeof(temporal)});
        auto textures = lampTextures;
        textures.push_back({"previousVisibility", &history.visibility[1 - write]});
        submitted = history.program.dispatch(groupsX, groupsY, 1, {}, uniforms,
            {{"volume", &froxelTexture}, {"nextVisibility", &history.visibility[write]}}, textures);
        // A failed attempt still needs the textures for retry. Only a successful
        // dispatch leaves a nonzero frame that can be reprojected.
        history.lastDraw = froxelDraw;
        if (submitted){
            ++history.frame;
            history.camera = cameraEntity;
            history.sun = sunEntity;
            history.viewProjection = camera.viewProjectionMatrix;
            history.projection = camera.projectionMatrix;
            history.forward = effectView.forward;
            history.eye = effectView.eye;
            history.direction = direction;
            history.extent = extent;
            history.cascades = params.heightPhase.w;
        }
    }
    if (!submitted){
        history.frame = 0;
        auto uniforms = lampUniforms;
        uniforms.push_back({"Froxels", &params, sizeof(params)});
        submitted = froxelProgram.dispatch(groupsX, groupsY, 1, {}, uniforms, {{"volume", &froxelTexture}}, lampTextures);
    }
    if (submitted){
        fs_volume.viewProjection = camera.viewProjectionMatrix;
        fs_volume.range.x = 1.0f / extent;
    }
}

bool RenderSystem::loadAndProcessFog(){

    FogComponent* fog = disableFog ? nullptr : scene->findComponentFromIndex<FogComponent>(0);
    hasFog = false;
    heightFogEnabled = fog && fog->heightEnabled;
    froxelTemporal = fog && fog->volumetricTemporal;
    if (fog){
        hasFog = true;
        froxelDistance = fog->volumetricDistance;
        froxelAnisotropy = std::clamp(fog->volumetricAnisotropy, 0.0f, 0.95f);

        int fogTypeI;
        if (fog->type == FogType::LINEAR){
            fogTypeI = 0;
        }else if (fog->type == FogType::EXPONENTIAL){
            fogTypeI = 1;
        }else if (fog->type == FogType::EXPONENTIALSQUARED){
            fogTypeI = 2;
        }

        fs_fog.color_type = Vector4(fog->color.x, fog->color.y, fog->color.z, fogTypeI);
        fs_fog.density_start_end = Vector4(fog->density, 0.0, fog->linearStart, fog->linearEnd);
        fs_fog.height = Vector4(fog->baseHeight, heightFogEnabled ? std::max(0.0f, fog->heightFalloff) : 0.0f, 0.0f, 0.0f);
    }

    // taking the sky's color is a variant of the meshes the sky does not light, kept once taken
    fogSkyBlend = fog ? std::clamp(fog->skyBlend, 0.0f, 1.0f) : 0.0f;
    if (!hasFogSky && fogSkyBlend > 0.0f && scene->getComponentArray<SkyComponent>()->size() > 0){
        hasFogSky = true;
        needReloadMeshes();
    }

    updateFroxels(fog && fog->volumetricEnabled && fog->volumetricDistance > 0.0f, fog ? fog->volumetricQuality : FogQuality::LOW);
    // Keep the textures across brief gaps in shadow coverage, then reclaim them.
    constexpr unsigned int historyIdleFrames = 60;
    if (!Engine::isAsyncThread() && (froxelHistory.ready || froxelHistory.failed) &&
            (!froxelTemporal || (froxelHistory.ready && froxelDraw - froxelHistory.lastDraw >= historyIdleFrames)))
        destroyFroxelHistory();
    return hasFog;
}

// how much the fog takes of the sky this frame draws: none until it has its lighting maps
void RenderSystem::updateFogSky(){
    fs_fog.forward_skyBlend.w = 0.0f;
    fs_fog.skyEnvironment = Vector4(1.0f, 1.0f, 1.0f, 0.0f);

    auto skys = scene->getComponentArray<SkyComponent>();
    if (skys->size() == 0)
        return;

    const SkyComponent& sky = skys->getComponentFromIndex(0);
    if (sky.irradianceMap && sky.prefilteredMap){
        fs_fog.forward_skyBlend.w = fogSkyBlend;
        fs_fog.skyEnvironment = getSkyEnvironment(sky);
    }
}

// pooled maps stay alive in TexturePool for reuse; only unpooled ones are destroyed
void RenderSystem::releaseSkyEnvironment(SkyComponent& sky){
    if (sky.irradianceMap && sky.irradianceMap.use_count() == 1){
        sky.irradianceMap->destroyTexture();
    }
    if (sky.prefilteredMap && sky.prefilteredMap.use_count() == 1){
        sky.prefilteredMap->destroyTexture();
    }
    sky.irradianceMap.reset();
    sky.prefilteredMap.reset();
    sky.envMapsLoaded = false;
}

bool RenderSystem::isSkyCaptured(const SkyComponent& sky) const{
    return !(sky.shader.empty() ? scene->getDefaultCustomShader(ShaderType::SKYBOX) : sky.shader).empty();
}

// a capture has the tint the shader drew
Vector4 RenderSystem::getSkyEnvironment(const SkyComponent& sky) const{
    const Vector3 tint = isSkyCaptured(sky) ? Vector3(1.0f, 1.0f, 1.0f) :
        Color::sRGBToLinear(Vector3(sky.color.x, sky.color.y, sky.color.z)) * std::max(0.0f, sky.intensity);
    return Vector4(tint.x, tint.y, tint.z, Angle::defaultToRad(sky.rotation));
}

// the sky's tint times Sky Lighting, which the fog leaves out
Vector4 RenderSystem::getSkyLighting(const SkyComponent& sky) const{
    const Vector4 environment = getSkyEnvironment(sky);
    const Vector3 lighting = scene->getSkyLightingColorLinear() * std::max(0.0f, scene->getSkyLightingIntensity());
    return Vector4(environment.x * lighting.x, environment.y * lighting.y, environment.z * lighting.z, environment.w);
}

// the sky's color, and the strongest directional light as its sun
void RenderSystem::updateSkyParams(const SkyComponent& sky){
    // encoded, as the shaders decode the color
    const float intensity = std::pow(std::max(0.0f, sky.intensity), 1.0f / 2.2f);
    fs_sky.color = Vector4(sky.color.x * intensity, sky.color.y * intensity, sky.color.z * intensity, sky.color.w);
    fs_sky.sunDirection = Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    fs_sky.sunColor = Vector4(0.0f, 0.0f, 0.0f, 0.0f);

    // the sky's own space, as its directions are
    const Quaternion worldToSky(0, -sky.rotation, 0);
    float strongest = 0.0f;
    auto lights = scene->getComponentArray<LightComponent>();
    for (int i = 0; i < lights->size(); i++){
        const LightComponent& light = lights->getComponentFromIndex(i);
        if (light.type != LightType::DIRECTIONAL || light.intensity <= strongest)
            continue;

        strongest = light.intensity;
        const Vector3 toSun = worldToSky * (-light.worldDirection.normalized());
        fs_sky.sunDirection = Vector4(toSun.x, toSun.y, toSun.z, 1.0f);
        fs_sky.sunColor = Vector4(light.color.x * light.intensity, light.color.y * light.intensity, light.color.z * light.intensity, light.intensity);
    }
}

// Draws the sky into a cube in its own space, as mesh lighting turns it with sky.rotation,
// and filters it into the lighting maps. It runs again when what the shader reads changes.
void RenderSystem::captureSky(SkyComponent& sky){
    if (!sky.loaded || !isSkyCaptured(sky))
        return;

    Transform captureTransform;
    CameraComponent captureCamera;
    // a camera makes its own framebuffer, which a capture never uses
    const std::unique_ptr<Framebuffer> unusedFramebuffer(captureCamera.framebuffer);
    setCaptureCamera(captureCamera, captureTransform, Vector3(0.0f, 0.0f, 0.0f), 0, 0.1f, 10.0f);
    // no camera owns a capture, so view parameters read their declared defaults
    setEffectView(NULL_ENTITY, captureCamera, captureTransform);
    effectView.pass = ShaderPass::SKY_CAPTURE;
    const Vector2 resolution((float)SKY_CAPTURE_SIZE, (float)SKY_CAPTURE_SIZE);

    // what the shader reads, as the capture would write it; the sun only when it reads it
    writeComponentParameters(sky, scene, ShaderType::SKYBOX);
    sky.paramsFS.writeFrame(effectView, resolution);
    fs_sky_t read = fs_sky;
    const uint32_t flags = sky.shaderRender->shaderData.flags;
    if (!(flags & ShaderFlag_SkySun)){
        read.sunDirection = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
        read.sunColor = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
    }else if (!(flags & ShaderFlag_SkySunColor)){
        read.sunColor = Vector4(0.0f, 0.0f, 0.0f, read.sunColor.w);
    }
    // the background shows where the sky is transparent
    const Vector4 background = scene->getBackgroundColor();
    std::vector<uint8_t> inputs(sizeof(fs_sky_t) + sizeof(Vector4) + sky.paramsFS.data.size());
    std::memcpy(inputs.data(), &read, sizeof(fs_sky_t));
    std::memcpy(inputs.data() + sizeof(fs_sky_t), &background, sizeof(Vector4));
    if (!sky.paramsFS.data.empty())
        std::memcpy(inputs.data() + sizeof(fs_sky_t) + sizeof(Vector4), sky.paramsFS.data.data(), sky.paramsFS.data.size());

    // a framebuffer it samples changes without a value changing; a sky that keeps changing
    // is captured again every SKY_CAPTURE_INTERVAL at most
    const bool live = sky.texture.isFramebuffer() || samplesFramebuffer(sky.shaderTextures, sky.shaderRender->shaderData);
    const bool changed = live || changesSky(skyCaptureInputs, inputs, SKY_CAPTURE_STEP);
    const ColorFormat format = environmentFormat();
    if (sky.needUpdateEnvironment || skyCaptureInputs.empty() || (changed && skyCaptureElapsed >= SKY_CAPTURE_INTERVAL)){
        if (!skyCaptureFramebuffer.isCreated() && !skyCaptureFramebuffer.createFramebuffer(TextureType::TEXTURE_CUBE,
                SKY_CAPTURE_SIZE, SKY_CAPTURE_SIZE, TextureFilter::LINEAR, TextureFilter::LINEAR, TextureWrap::CLAMP_TO_EDGE, TextureWrap::CLAMP_TO_EDGE, false, format))
            return;

        const Matrix4 viewProjection = sky.skyViewProjectionMatrix;
        capturingReflectionProbe = true;
        passResolution = resolution;
        skyCapturePass.setClearColor(background);
        for (int face = 0; face < 6; face++){
            setCaptureCamera(captureCamera, captureTransform, Vector3(0.0f, 0.0f, 0.0f), face, 0.1f, 10.0f);
            setEffectView(NULL_ENTITY, captureCamera, captureTransform);
            effectView.pass = ShaderPass::SKY_CAPTURE;
            sky.skyViewProjectionMatrix = getSkyViewProjection(captureCamera, 0.0f);
            skyCapturePass.startRenderPass(&skyCaptureFramebuffer, (size_t)face);
            drawSky(sky, PIP_RTT_INVERT);
            skyCapturePass.endRenderPass();
        }
        capturingReflectionProbe = false;
        sky.skyViewProjectionMatrix = viewProjection;

        // a texture still loading left the faces undrawn
        if (sky.needUpdateTexture)
            return;

        skyCaptureInputs = std::move(inputs);
        skyCaptureElapsed = 0.0f;
        if (live)
            skyFilterInputs.clear();
    }

    // a new sky is filtered at once, one that changes over some frames
    if (sky.needUpdateEnvironment)
        skyFilterPass = 0;
    if (skyFilterPass == 0){
        if (!sky.needUpdateEnvironment && !changesSky(skyFilterInputs, skyCaptureInputs, SKY_FILTER_STEP))
            return;
        skyFilterInputs = skyCaptureInputs;
    }

    if (!skyCaptureIrradiance)
        skyCaptureIrradiance = std::make_shared<TextureRender>();
    if (!skyCapturePrefiltered)
        skyCapturePrefiltered = std::make_shared<TextureRender>();
    const int lastPass = sky.needUpdateEnvironment ? INT_MAX : skyFilterPass + SKY_FILTER_PASSES;
    const int passes = filterEnvironment(skyCaptureFramebuffer.getColorTexture(), SKY_CAPTURE_SIZE, format, skyChain,
            *skyCapturePrefiltered, skyCaptureIrradiance.get(), skyFilterPass, lastPass);
    skyFilterPass = passes > lastPass ? lastPass : 0;
    if (passes == 0) // again in the next frame
        skyFilterInputs.clear();
    if (passes == 0 || skyFilterPass > 0)
        return;

    sky.needUpdateEnvironment = false;
    // the meshes drew with the IBL variant all along and bind the maps on each draw
    if (sky.irradianceMap != skyCaptureIrradiance){
        releaseSkyEnvironment(sky);
        sky.irradianceMap = skyCaptureIrradiance;
        sky.prefilteredMap = skyCapturePrefiltered;
        sky.envMapsLoaded = true;
    }
}

// the sky a fog takes its color from: the maps the lighting reads, which a capture replaces
void RenderSystem::addFogSky(ObjectRender& render, Submesh& submesh){
    if (hasFogSky)
        addSkyEnvironment(render, submesh.shader->shaderData);
}

void RenderSystem::addSkyEnvironment(ObjectRender& render, ShaderData& shaderData){
    TextureRender* irradiance = &emptyCubeBlack;
    TextureRender* prefiltered = &emptyCubeBlack;
    auto skys = scene->getComponentArray<SkyComponent>();
    if (skys->size() > 0){
        SkyComponent& sky = skys->getComponentFromIndex(0);
        if (sky.irradianceMap && sky.prefilteredMap){
            irradiance = sky.irradianceMap.get();
            prefiltered = sky.prefilteredMap.get();
        }
    }
    render.addTexture(shaderData.getTextureIndex(TextureShaderType::IRRADIANCEMAP), ShaderStageType::FRAGMENT, irradiance);
    render.addTexture(shaderData.getTextureIndex(TextureShaderType::PREFILTEREDMAP), ShaderStageType::FRAGMENT, prefiltered);
}

void RenderSystem::destroySkyCapture(){
    skyCaptureFramebuffer.destroyFramebuffer();
    if (skyCaptureIrradiance)
        skyCaptureIrradiance->destroyTexture();
    if (skyCapturePrefiltered)
        skyCapturePrefiltered->destroyTexture();
    skyCaptureIrradiance.reset();
    skyCapturePrefiltered.reset();
    destroyEnvironmentChain(skyChain);
    skyCaptureInputs.clear();
    skyFilterInputs.clear();
    skyFilterPass = 0;
}

// generates (or regenerates) the IBL environment maps from the sky texture,
// must run while the texture pixels are still on CPU (before the sky GPU upload)
void RenderSystem::updateSkyEnvironment(SkyComponent& sky){
    // a shader file's sky is captured in the draw
    if (isSkyCaptured(sky))
        return;

    // the maps of a shader file the sky no longer has give way to the texture's
    if (skyCaptureFramebuffer.isCreated()){
        releaseSkyEnvironment(sky);
        destroySkyCapture();
        sky.needUpdateEnvironment = true;
    }

    if (!sky.needUpdateEnvironment)
        return;

    if (sky.texture.empty() || sky.texture.getNumFaces() != 6){
        releaseSkyEnvironment(sky);
        sky.needUpdateEnvironment = false;
        return;
    }

    // generation is expensive (cosine + GGX convolution), reuse cached maps
    const std::string texId = sky.texture.getId();
    const std::string irradianceId = texId + "|ibl|irradiance";
    const std::string prefilteredId = texId + "|ibl|prefiltered";

    if (!texId.empty()){
        std::shared_ptr<TextureRender> irradiance = TexturePool::get(irradianceId);
        std::shared_ptr<TextureRender> prefiltered = TexturePool::get(prefilteredId);
        if (irradiance && prefiltered){
            // A hidden sky never clears needUpdateTexture, so this is requested every frame
            if (sky.irradianceMap != irradiance || sky.prefilteredMap != prefiltered){
                releaseSkyEnvironment(sky);
                sky.irradianceMap = irradiance;
                sky.prefilteredMap = prefiltered;
                sky.envMapsLoaded = true;
                needReloadMeshes();
            }
            sky.needUpdateEnvironment = false;
            return;
        }
    }

    TextureLoadResult texResult = sky.texture.load();

    if (texResult.state == ResourceLoadState::Loading){
        return; // try again next frame
    }

    // one that fails leaves no light of the last one
    releaseSkyEnvironment(sky);

    if (texResult.state == ResourceLoadState::Finished && texResult.data){
        std::shared_ptr<TextureRender> irradiance = std::make_shared<TextureRender>();
        std::shared_ptr<TextureRender> prefiltered = std::make_shared<TextureRender>();

        if (IBLEnvironment::generate(texId, *(texResult.data), *irradiance, *prefiltered)){
            sky.irradianceMap = irradiance;
            sky.prefilteredMap = prefiltered;
            sky.envMapsLoaded = true;
            TexturePool::add(irradianceId, irradiance);
            TexturePool::add(prefilteredId, prefiltered);
            needReloadMeshes();
        }
    }

    sky.needUpdateEnvironment = false;
}

void RenderSystem::releaseReflectionProbeMaps(ReflectionProbeRuntime& runtime){
    if (runtime.irradianceMap && runtime.irradianceMap.use_count() == 1)
        runtime.irradianceMap->destroyTexture();
    if (runtime.prefilteredMap && runtime.prefilteredMap.use_count() == 1)
        runtime.prefilteredMap->destroyTexture();
    runtime.irradianceMap.reset();
    runtime.prefilteredMap.reset();
}

void RenderSystem::destroyReflectionProbe(Entity entity, ReflectionProbeComponent& probe){
    auto it = reflectionProbeRuntimes.find(entity);
    if (it != reflectionProbeRuntimes.end()){
        it->second->captureFramebuffer.destroyFramebuffer();
        it->second->filteredMap.destroyTexture();
        releaseReflectionProbeMaps(*it->second);
        reflectionProbeRuntimes.erase(it);
    }
    probe.texture.destroy();
    if (activeReflectionProbe == entity)
        activeReflectionProbe = NULL_ENTITY;
}

void RenderSystem::updateReflectionProbes(double dt){
    auto probes = scene->getComponentArray<ReflectionProbeComponent>();
    bool newHasReflectionProbes = probes->size() > 0;
    if (newHasReflectionProbes != hasReflectionProbes){
        hasReflectionProbes = newHasReflectionProbes;
        needReloadMeshes();
    }

    activeReflectionProbe = NULL_ENTITY;

    // Finish an already-started cube before scheduling another probe. This keeps
    // the one-face-per-frame budget without interleaving two partial cubemaps.
    for (int i = 0; i < probes->size(); i++){
        Entity entity = probes->getEntity(i);
        auto runtimeIt = reflectionProbeRuntimes.find(entity);
        if (runtimeIt != reflectionProbeRuntimes.end() && runtimeIt->second->captureInProgress &&
            probes->getComponentFromIndex(i).needUpdate && scene->findComponent<Transform>(entity)){
            activeReflectionProbe = entity;
            break;
        }
    }

    for (int i = 0; i < probes->size(); i++){
        Entity entity = probes->getEntity(i);
        ReflectionProbeComponent& probe = probes->getComponentFromIndex(i);
        Transform* transform = scene->findComponent<Transform>(entity);
        if (!transform)
            continue;

        auto& runtimePtr = reflectionProbeRuntimes[entity];
        if (!runtimePtr)
            runtimePtr = std::make_unique<ReflectionProbeRuntime>();
        ReflectionProbeRuntime& runtime = *runtimePtr;

        if (!runtime.modeInitialized){
            runtime.lastMode = probe.mode;
            runtime.modeInitialized = true;
        }else if (runtime.lastMode != probe.mode){
            if (activeReflectionProbe == entity)
                activeReflectionProbe = NULL_ENTITY;
            runtime.lastMode = probe.mode;
            runtime.captureInProgress = false;
            runtime.nextFace = 0;
            runtime.ready = false;
            runtime.elapsed = 0.0f;
            runtime.retryDelay = 0.0f;
            probe.needUpdate = true;
        }

        // Capture-affecting editor changes can arrive while a six-face job is
        // already running. Restart that job so no face uses the old settings.
        if (runtime.observedCaptureRevision != probe.captureRevision){
            if (activeReflectionProbe == entity)
                activeReflectionProbe = NULL_ENTITY;
            runtime.observedCaptureRevision = probe.captureRevision;
            runtime.captureInProgress = false;
            runtime.nextFace = 0;
        }

        auto scheduleCapture = [&](){
            if (activeReflectionProbe != NULL_ENTITY && activeReflectionProbe != entity)
                return;
            if (!runtime.captureInProgress){
                runtime.captureInProgress = true;
                // A finished cube keeps being sampled while its faces are
                // rewritten. Only the first capture leaves the probe unselectable.
                if (!runtime.captureFramebuffer.isCreated())
                    runtime.ready = false;
                runtime.nextFace = 0;
                // Freeze the entity origin for all six faces. boxOffset controls
                // only the influence volume and is intentionally not a capture offset.
                runtime.capturePosition = transform->worldPosition;
            }
            activeReflectionProbe = entity;
        };

        if (probe.mode == ReflectionProbeMode::STATIC){
            bool hasAuthoredCubemap = !probe.texture.empty() && probe.texture.getNumFaces() == 6;
            if (hasAuthoredCubemap && runtime.ready)
                runtime.capturedPosition = transform->worldPosition;

            if (!probe.needUpdate)
                continue;

            if (!Engine::isViewLoaded())
                continue;

            // An authored cubemap is the preferred static path because it can be
            // GGX-prefiltered once and cached. With no cubemap, capture the scene
            // once on load (or when Refresh is pressed) and then keep that result.
            if (!hasAuthoredCubemap){
                runtime.retryDelay = 0.0f;
                releaseReflectionProbeMaps(runtime);
                scheduleCapture();
                continue;
            }

            if (activeReflectionProbe == entity)
                activeReflectionProbe = NULL_ENTITY;
            runtime.captureInProgress = false;
            runtime.captureFramebuffer.destroyFramebuffer();
            runtime.filteredMap.destroyTexture();
            runtime.resolution = 0;
            runtime.nextFace = 0;
            runtime.ready = false;
            releaseReflectionProbeMaps(runtime);

            const std::string textureId = probe.texture.getId();
            const std::string irradianceId = textureId + "|probe|irradiance";
            const std::string prefilteredId = textureId + "|probe|prefiltered";
            if (!textureId.empty()){
                runtime.irradianceMap = TexturePool::get(irradianceId);
                runtime.prefilteredMap = TexturePool::get(prefilteredId);
                if (runtime.irradianceMap && runtime.prefilteredMap){
                    runtime.ready = true;
                    runtime.capturedPosition = transform->worldPosition;
                    runtime.retryDelay = 0.0f;
                    probe.needUpdate = false;
                    continue;
                }
            }

            runtime.retryDelay = std::max(0.0f, runtime.retryDelay - (float)dt);
            if (runtime.retryDelay > 0.0f)
                continue;

            TextureLoadResult loadResult = probe.texture.load();
            if (loadResult.state == ResourceLoadState::Loading)
                continue;

            if (loadResult.state == ResourceLoadState::Finished && loadResult.data){
                auto irradiance = std::make_shared<TextureRender>();
                auto prefiltered = std::make_shared<TextureRender>();
                if (IBLEnvironment::generate(textureId, *loadResult.data, *irradiance, *prefiltered)){
                    runtime.irradianceMap = irradiance;
                    runtime.prefilteredMap = prefiltered;
                    runtime.ready = true;
                    runtime.capturedPosition = transform->worldPosition;
                    runtime.retryDelay = 0.0f;
                    probe.needUpdate = false;
                    if (!textureId.empty()){
                        TexturePool::add(irradianceId, irradiance);
                        TexturePool::add(prefilteredId, prefiltered);
                    }
                    continue;
                }
            }

            // Texture::load disables its own load latch after a failure. Re-arm
            // it and back off so a transient authored-bake failure is recoverable
            // without logging/retrying on every frame.
            if (loadResult.state == ResourceLoadState::Failed)
                probe.texture.retryLoad();
            runtime.retryDelay = 1.0f;
            continue;
        }

        // A component switched from an authored static probe to dynamic must not
        // keep selecting the stale prefiltered map while its live capture updates.
        releaseReflectionProbeMaps(runtime);
        runtime.retryDelay = 0.0f;
        runtime.elapsed += (float)dt;
        Vector3 capturePosition = transform->worldPosition;
        if (probe.updateMode == ReflectionProbeUpdateMode::ON_MOVE && runtime.ready){
            if ((capturePosition - runtime.capturedPosition).length() > 0.0001f)
                probe.needUpdate = true;
        }else if (probe.updateMode == ReflectionProbeUpdateMode::INTERVAL && runtime.ready){
            if (runtime.elapsed >= std::max(probe.updateInterval, 0.01f))
                probe.needUpdate = true;
        }

        if (probe.needUpdate)
            scheduleCapture();
    }
}

bool RenderSystem::selectReflectionProbe(const Vector3& worldPosition, fs_reflection_probe_t& params, TextureRender*& texture){
    params.position_weight = Vector4(0.0, 0.0, 0.0, 0.0);
    params.boxMin_intensity = Vector4(-1.0, -1.0, -1.0, 1.0);
    params.boxMax_lod = Vector4(1.0, 1.0, 1.0, 0.0);
    texture = &emptyCubeBlack;

    if (capturingReflectionProbe)
        return false;

    auto probes = scene->getComponentArray<ReflectionProbeComponent>();
    ReflectionProbeComponent* selected = nullptr;
    ReflectionProbeRuntime* selectedRuntime = nullptr;
    Vector3 selectedMin;
    Vector3 selectedMax;
    float selectedDistance = 0.0f;

    for (int i = 0; i < probes->size(); i++){
        Entity entity = probes->getEntity(i);
        ReflectionProbeComponent& probe = probes->getComponentFromIndex(i);
        Transform* transform = scene->findComponent<Transform>(entity);
        auto runtimeIt = reflectionProbeRuntimes.find(entity);
        if (!transform || runtimeIt == reflectionProbeRuntimes.end() || !runtimeIt->second->ready)
            continue;

        Vector3 center = transform->modelMatrix * probe.boxOffset;
        Vector3 half(
            std::abs(probe.boxSize.x * transform->worldScale.x) * 0.5f,
            std::abs(probe.boxSize.y * transform->worldScale.y) * 0.5f,
            std::abs(probe.boxSize.z * transform->worldScale.z) * 0.5f);
        Vector3 boxMin = center - half;
        Vector3 boxMax = center + half;
        if (worldPosition.x < boxMin.x || worldPosition.y < boxMin.y || worldPosition.z < boxMin.z ||
            worldPosition.x > boxMax.x || worldPosition.y > boxMax.y || worldPosition.z > boxMax.z)
            continue;

        float distance = (worldPosition - center).length();
        if (!selected || probe.priority > selected->priority ||
            (probe.priority == selected->priority && distance < selectedDistance)){
            selected = &probe;
            selectedRuntime = runtimeIt->second.get();
            selectedMin = boxMin;
            selectedMax = boxMax;
            selectedDistance = distance;
        }
    }

    if (!selected || !selectedRuntime)
        return false;

    bool hasPrefilteredMap = selectedRuntime->prefilteredMap && selectedRuntime->prefilteredMap->isCreated();
    if (hasPrefilteredMap){
        texture = selectedRuntime->prefilteredMap.get();
    }else if (selectedRuntime->filteredMap.isCreated()){
        texture = &selectedRuntime->filteredMap;
        hasPrefilteredMap = true;
    }else{
        if (!selectedRuntime->captureFramebuffer.isCreated())
            return false;
        texture = &selectedRuntime->captureFramebuffer.getColorTexture();
    }

    float edgeDistance = std::min(
        std::min(worldPosition.x - selectedMin.x, selectedMax.x - worldPosition.x),
        std::min(std::min(worldPosition.y - selectedMin.y, selectedMax.y - worldPosition.y),
                 std::min(worldPosition.z - selectedMin.z, selectedMax.z - worldPosition.z)));
    Vector3 selectedHalf = (selectedMax - selectedMin) * 0.5f;
    float maxBlendDistance = std::max(0.0f, std::min(selectedHalf.x, std::min(selectedHalf.y, selectedHalf.z)));
    float blendDistance = std::min(std::max(selected->blendDistance, 0.0f), maxBlendDistance);
    float weight = blendDistance > 0.0001f
        ? std::max(0.0f, std::min(1.0f, edgeDistance / blendDistance))
        : 1.0f;

    params.position_weight = Vector4(selectedRuntime->capturedPosition.x, selectedRuntime->capturedPosition.y,
                                     selectedRuntime->capturedPosition.z, weight);
    params.boxMin_intensity = Vector4(selectedMin.x, selectedMin.y, selectedMin.z, std::max(selected->intensity, 0.0f));
    params.boxMax_lod = Vector4(selectedMax.x, selectedMax.y, selectedMax.z,
        hasPrefilteredMap ? (float)(IBLEnvironment::SPECULAR_MIPS - 1) : 0.0f);
    return true;
}

void RenderSystem::refreshPartialProbes(){
    auto probes = scene->getComponentArray<ReflectionProbeComponent>();
    for (int i = 0; i < probes->size(); i++){
        ReflectionProbeComponent& probe = probes->getComponentFromIndex(i);
        auto runtimeIt = reflectionProbeRuntimes.find(probes->getEntity(i));
        if (probe.needUpdate || runtimeIt == reflectionProbeRuntimes.end() || !runtimeIt->second->partial)
            continue;

        if (isAllLoaded() && !waitingTextures){
            runtimeIt->second->partial = false;
            probe.needUpdate = true;
        }
    }
}

void RenderSystem::renderReflectionProbeCapture(){
    if (activeReflectionProbe == NULL_ENTITY || !scene->isEntityCreated(activeReflectionProbe))
        return;

    ReflectionProbeComponent* probe = scene->findComponent<ReflectionProbeComponent>(activeReflectionProbe);
    Transform* probeTransform = scene->findComponent<Transform>(activeReflectionProbe);
    auto runtimeIt = reflectionProbeRuntimes.find(activeReflectionProbe);
    if (!probe || !probeTransform || runtimeIt == reflectionProbeRuntimes.end())
        return;

    ReflectionProbeRuntime& runtime = *runtimeIt->second;
    if (!runtime.captureInProgress || !probe->needUpdate)
        return;
    unsigned int resolution = std::max(16u, std::min(probe->resolution, 1024u));
    if (!runtime.captureFramebuffer.isCreated() || runtime.resolution != resolution){
        runtime.captureFramebuffer.destroyFramebuffer();
        if (!runtime.captureFramebuffer.createFramebuffer(TextureType::TEXTURE_CUBE, (int)resolution, (int)resolution,
                TextureFilter::LINEAR, TextureFilter::LINEAR, TextureWrap::CLAMP_TO_EDGE, TextureWrap::CLAMP_TO_EDGE, false, environmentFormat())){
            return;
        }
        runtime.resolution = resolution;
        runtime.nextFace = 0;
        runtime.ready = false;
    }

    int face = runtime.nextFace;
    Vector3 capturePosition = runtime.capturePosition;
    if (face == 0){
        // the sky's light is not complete yet
        if (skyFilterPass > 0)
            return;
        const bool manual = probe->mode == ReflectionProbeMode::DYNAMIC && probe->updateMode == ReflectionProbeUpdateMode::MANUAL;
        runtime.partial = !manual && (!isAllLoaded() || waitingTextures);
    }

    Transform captureTransform;
    CameraComponent captureCamera;
    setCaptureCamera(captureCamera, captureTransform, capturePosition, face, probe->nearClip, probe->farClip);

    const fs_lighting_t mainLighting = fs_lighting;
    fs_lighting.eyePos = Vector4(capturePosition.x, capturePosition.y, capturePosition.z, 1.0f);
    fs_lighting.cameraDir = Vector4(captureCamera.worldDirection.x, captureCamera.worldDirection.y,
                                    captureCamera.worldDirection.z, mainLighting.cameraDir.w);
    // GTAO is the main camera's, not last frame's in a probe
    fs_lighting.viewportInfo.z = 0.0f;
    currentGTAOTexture = &emptyWhite;
    // the faces share their lights, or a seam would show between them
    applyViewLights(nullptr, capturePosition);

    capturingReflectionProbe = true;
    // no camera owns a capture, so view parameters read their declared defaults
    setEffectView(NULL_ENTITY, captureCamera, captureTransform);
    passResolution = Vector2((float)resolution, (float)resolution);
    runtime.capturePass.setClearColor(probe->includeSky ? scene->getBackgroundColor() : Vector4(0.0f, 0.0f, 0.0f, 1.0f));
    runtime.capturePass.startRenderPass(&runtime.captureFramebuffer, (size_t)face);

    auto skys = scene->getComponentArray<SkyComponent>();
    if (probe->includeSky && skys->size() > 0){
        SkyComponent& sky = skys->getComponentFromIndex(0);
        if (sky.visible){
            updateSkyViewProjection(sky, captureCamera);
            drawSky(sky, PIP_RTT_INVERT);
        }
    }

    auto transforms = scene->getComponentArray<Transform>();
    // Point/spot shadows are light-space and can be reused here. Directional
    // cascades are fitted to the main camera, so their coverage is a known
    // limitation until probe-specific directional shadow rendering is added.
    for (int i = 0; i < transforms->size(); i++){
        Entity entity = transforms->getEntity(i);
        if (entity == activeReflectionProbe)
            continue;
        Transform& transform = transforms->getComponentFromIndex(i);
        MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
        if (!mesh || !transform.visibleInHierarchy || mesh->transparent || !mesh->renderInReflectionProbes || !(transform.layersInHierarchy & DEFAULT_CULL_MASK))
            continue;

        updateMVP(i, transform, captureCamera, captureTransform);
        InstancedMeshComponent* instanced = scene->findComponent<InstancedMeshComponent>(entity);
        TerrainComponent* terrain = scene->findComponent<TerrainComponent>(entity);
        TilemapComponent* tilemap = scene->findComponent<TilemapComponent>(entity);
        drawMesh(entity, *mesh, transform, captureCamera, captureTransform, PIP_RTT_INVERT, instanced, terrain, tilemap, 0);
    }

    runtime.capturePass.endRenderPass();
    capturingReflectionProbe = false;
    fs_lighting = mainLighting;

    delete captureCamera.framebuffer;
    captureCamera.framebuffer = nullptr;

    runtime.nextFace++;
    if (runtime.nextFace >= 6){
        runtime.nextFace = 0;
        runtime.ready = true;
        runtime.captureInProgress = false;
        runtime.elapsed = 0.0f;
        runtime.capturedPosition = capturePosition;
        runtime.needFilter = true;
        probe->needUpdate = false;
        activeReflectionProbe = NULL_ENTITY;
    }
}

void RenderSystem::setCaptureCamera(CameraComponent& camera, Transform& transform, const Vector3& position, int face, float nearClip, float farClip){
    static const Vector3 directions[6] = {
        Vector3(1, 0, 0), Vector3(-1, 0, 0), Vector3(0, 1, 0),
        Vector3(0, -1, 0), Vector3(0, 0, 1), Vector3(0, 0, -1)
    };
    static const Vector3 ups[6] = {
        Vector3(0, -1, 0), Vector3(0, -1, 0), Vector3(0, 0, 1),
        Vector3(0, 0, -1), Vector3(0, -1, 0), Vector3(0, -1, 0)
    };

    transform.position = position;
    transform.worldPosition = position;
    transform.worldScale = Vector3(1.0f, 1.0f, 1.0f);
    transform.parent = NULL_ENTITY;

    camera.type = CameraType::CAMERA_PERSPECTIVE;
    camera.renderToTexture = true;
    // cube faces flip on the opposite backends from 2D RTT (see
    // isRenderingFlipped), so the matching winding is PIP_RTT_INVERT
    camera.invertCulling = true;
    camera.autoResize = false;
    camera.useTarget = true;
    camera.target = position + directions[face];
    camera.up = ups[face];
    camera.yfov = 1.57079632679f;
    camera.aspect = 1.0f;
    camera.nearClip = std::max(nearClip, 0.001f);
    camera.farClip = std::max(farClip, camera.nearClip + 0.001f);
    updateCamera(camera, transform);
}

void RenderSystem::loadProbeFilter(){
    if (probeFilterLoaded)
        return;

    // the probe filter shader may still be building (async in the editor)
    probeFilterShader = requestShader(ShaderType::PROBE_FILTER, 0);
    if (!probeFilterShader || !probeFilterShader->isCreated())
        return;

    probeFilterRender.beginLoad(PrimitiveType::TRIANGLES);
    probeFilterRender.setShader(probeFilterShader.get());
    probeFilterSlotParams = probeFilterShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::PROBE_FILTER_FS_PARAMS);
    if (!probeFilterRender.endLoad(PIP_RTT_COLORONLY, false, false, CullingMode::BACK, WindingOrder::CCW))
        return;

    probeFilterLoaded = true;
}

void RenderSystem::destroyProbeFilter(){
    if (probeFilterLoaded){
        probeFilterRender.destroy();
    }
    if (probeFilterShader){
        probeFilterShader.reset();
        ShaderPool::remove(ShaderType::PROBE_FILTER, 0);
    }

    destroyEnvironmentChain(probeChain);
    probeFilterSlotParams = -1;
    probeFilterLoaded = false;
}

void RenderSystem::filterReflectionProbes(){
    for (auto& entry : reflectionProbeRuntimes){
        ReflectionProbeRuntime& runtime = *entry.second;
        if (!runtime.needFilter || !runtime.ready || !runtime.captureFramebuffer.isCreated())
            continue;

        loadProbeFilter();
        if (!probeFilterLoaded)
            return;

        if (filterEnvironment(runtime.captureFramebuffer.getColorTexture(), (int)runtime.resolution, environmentFormat(), probeChain, runtime.filteredMap, nullptr) > 0)
            runtime.needFilter = false;
    }
}

void RenderSystem::destroyEnvironmentChain(EnvironmentChain& chain){
    chain.map.destroyTexture();
    chain.reduced.destroyTexture();
    chain.size = 0;
}

// Prefilters a capture like IBLEnvironment does a sky texture: a box mip chain of it,
// then one GGX roughness per level sampled from it, and the irradiance from the same chain.
// Returns how many passes it takes, 0 on failure, and draws those from firstPass to lastPass.
int RenderSystem::filterEnvironment(TextureRender& capture, int captureSize, ColorFormat format, EnvironmentChain& chain, TextureRender& prefiltered, TextureRender* irradiance, int firstPass, int lastPass){
    loadProbeFilter();
    if (!probeFilterLoaded)
        return 0;

    const int size = IBLEnvironment::SPECULAR_BASE_SIZE;
    const int levels = IBLEnvironment::SPECULAR_MIPS;
    // like IBLEnvironment, the chain starts no larger than the prefiltered map
    const int sourceSize = std::min(captureSize, size);
    int sourceLevels = 1;
    while ((sourceSize >> sourceLevels) > 0)
        sourceLevels++;
    // in the capture's format, kept when it already is
    auto createMap = [format](TextureRender& map, int mapSize, int mapLevels){
        if (map.isCreated() && map.getColorFormat() == format)
            return true;
        map.destroyTexture();
        return map.createFramebufferTexture(TextureType::TEXTURE_CUBE, false, false, mapSize, mapSize,
                mapLevels > 1 ? TextureFilter::LINEAR_MIPMAP_LINEAR : TextureFilter::LINEAR, TextureFilter::LINEAR,
                TextureWrap::CLAMP_TO_EDGE, TextureWrap::CLAMP_TO_EDGE, format, mapLevels);
    };
    if (!chain.map.isCreated() || chain.size != sourceSize || chain.map.getColorFormat() != format){
        destroyEnvironmentChain(chain);
        if (!createMap(chain.map, sourceSize, sourceLevels) || !createMap(chain.reduced, sourceSize, sourceLevels))
            return 0;
        chain.size = sourceSize;
    }
    if (!createMap(prefiltered, size, levels))
        return 0;
    if (irradiance && !createMap(*irradiance, IBLEnvironment::IRRADIANCE_SIZE, 1))
        return 0;

    int passes = 0;
    ShaderData& sd = probeFilterShader.get()->shaderData;
    auto filterPass = [&](TextureRender& target, TextureRender& source, int level, int face){
        const int pass = passes++;
        if (pass < firstPass || pass >= lastPass)
            return;
        probeFilterPassRender.startRenderPass(&target, (size_t)face, level);
        if (probeFilterRender.beginDraw(PIP_RTT_COLORONLY)){
            probeFilterRender.addTexture(sd.getTextureIndex(TextureShaderType::PROBESOURCE), ShaderStageType::FRAGMENT, &source);
            probeFilterRender.applyUniformBlock(probeFilterSlotParams, sizeof(fs_probe_filter_t), &fs_probe_filter);
            probeFilterRender.draw(0, 3, 1);
        }
        probeFilterPassRender.endRenderPass();
    };

    auto downsampleLevel = [&](TextureRender& target, TextureRender& source, int level, int sourceLevel, int sourceBaseSize){
        const int levelSize = sourceSize >> level;
        const int sourceLevelSize = sourceBaseSize >> sourceLevel;
        const float taps = (float)std::min(16, (sourceLevelSize + levelSize - 1) / levelSize);
        for (int face = 0; face < 6; face++){
            fs_probe_filter.params = Vector4(0.0f, (float)face, taps, 1.0f);
            fs_probe_filter.source = Vector4((float)levelSize, (float)sourceBaseSize, 1.0f, (float)sourceLevel);
            filterPass(target, source, level, face);
        }
    };

    // each level is a 2x2 box of the one above, reduced into chain.reduced and
    // copied back, as a pass can't sample the texture it renders to
    downsampleLevel(chain.map, capture, 0, 0, captureSize);
    for (int level = 1; level < sourceLevels; level++){
        downsampleLevel(chain.reduced, chain.map, level, level - 1, sourceSize);
        downsampleLevel(chain.map, chain.reduced, level, level, sourceSize);
    }

    for (int level = 0; level < levels; level++){
        const float roughness = (float)level / (float)(levels - 1);
        for (int face = 0; face < 6; face++){
            fs_probe_filter.params = Vector4(roughness, (float)face, 64.0f, 0.0f);
            fs_probe_filter.source = Vector4((float)(size >> level), (float)sourceSize, (float)sourceLevels, 0.0f);
            filterPass(prefiltered, chain.map, level, face);
        }
    }

    if (irradiance){
        for (int face = 0; face < 6; face++){
            fs_probe_filter.params = Vector4(0.0f, (float)face, 128.0f, 2.0f);
            fs_probe_filter.source = Vector4((float)IBLEnvironment::IRRADIANCE_SIZE, (float)sourceSize, (float)sourceLevels, 0.0f);
            filterPass(*irradiance, chain.map, 0, face);
        }
    }

    return passes;
}

void RenderSystem::initShadowAtlasRects(){
    for (int s = 0; s < MAX_SHADOW_ATLAS_SLOTS; s++){
        if (s >= shadowAtlasUsedSlots || shadowAtlasCols < 1 || shadowAtlasRows < 1){
            fs_shadows.atlasRect[s] = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
            continue;
        }

        int col = s % shadowAtlasCols;
        int row = s / shadowAtlasCols;
        fs_shadows.atlasRect[s] = Vector4(
            (float)col / (float)shadowAtlasCols,
            (float)row / (float)shadowAtlasRows,
            1.0f / (float)shadowAtlasCols,
            1.0f / (float)shadowAtlasRows);
    }
}

void RenderSystem::initShadowPointAtlasRects(){
    for (int s = 0; s < MAX_POINT_SHADOW_ATLAS_SLOTS; s++){
        int col = s % SHADOW_POINT_ATLAS_COLS;
        int row = s / SHADOW_POINT_ATLAS_COLS;
        fs_shadows.pointAtlasRect[s] = Vector4(
            (float)col / (float)SHADOW_POINT_ATLAS_COLS,
            (float)row / (float)SHADOW_POINT_ATLAS_ROWS,
            1.0f / (float)SHADOW_POINT_ATLAS_COLS,
            1.0f / (float)SHADOW_POINT_ATLAS_ROWS);
    }
}

// Clamps a per-slot shadow resolution so the whole atlas (slotResolution * grid) stays
// within the GPU's max 2D texture size (sg_query_limits().max_image_size_2d). The atlas
// is square-tiled, so the limiting dimension is the larger grid axis. Returns the usable
// per-slot resolution (possibly reduced, logged once when clamped), or 0 when even a
// 1px slot cannot fit. This keeps shadow allocation succeeding at lower quality instead
// of failing outright on GPUs with small texture caps (e.g. 4096/8192).
unsigned int RenderSystem::clampShadowAtlasSlotResolution(unsigned int requestedResolution, int atlasCols, int atlasRows) const{
    if (requestedResolution < 1 || atlasCols < 1 || atlasRows < 1){
        return 0;
    }

    int maxTextureSize = sg_query_limits().max_image_size_2d;
    if (maxTextureSize < 1){
        maxTextureSize = 4096;
    }

    int gridMax = std::max(atlasCols, atlasRows);
    unsigned int maxSlotResolution = (unsigned int)(maxTextureSize / gridMax);
    if (maxSlotResolution < 1){
        Log::warn("Shadow atlas grid %dx%d does not fit in GPU max texture size %d", atlasCols, atlasRows, maxTextureSize);
        return 0;
    }

    if (requestedResolution > maxSlotResolution){
        // once, every frame asks again
        static bool warned = false;
        if (!warned){
            Log::warn("Shadow atlas slot resolution clamped from %u to %u (GPU max texture %d, %dx%d grid)",
                      requestedResolution, maxSlotResolution, maxTextureSize, atlasCols, atlasRows);
            warned = true;
        }
        return maxSlotResolution;
    }

    return requestedResolution;
}

bool RenderSystem::ensureShadowAtlas(unsigned int slotResolution, int usedSlots){
    usedSlots = std::clamp(usedSlots, 1, MAX_SHADOW_ATLAS_SLOTS);

    // Smallest grid within the 3x3 capacity; equal-area layouts prefer more
    // columns so three cascades pack into a 3x1 row.
    int atlasCols = 1;
    int atlasRows = usedSlots;
    int bestArea = MAX_SHADOW_ATLAS_SLOTS + 1;
    for (int cols = 1; cols <= SHADOW_ATLAS_COLS; cols++){
        int rows = (usedSlots + cols - 1) / cols;
        if (rows > SHADOW_ATLAS_ROWS){
            continue;
        }

        int area = cols * rows;
        if (area < bestArea || (area == bestArea && cols > atlasCols)){
            atlasCols = cols;
            atlasRows = rows;
            bestArea = area;
        }
    }

    slotResolution = clampShadowAtlasSlotResolution(slotResolution, atlasCols, atlasRows);
    if (slotResolution < 1){
        return false;
    }

    int atlasWidth = (int)slotResolution * atlasCols;
    int atlasHeight = (int)slotResolution * atlasRows;

    if (shadowAtlasFramebuffer.isCreated() &&
        shadowAtlasSlotResolution == slotResolution &&
        shadowAtlasCols == atlasCols &&
        shadowAtlasRows == atlasRows &&
        shadowAtlasUsedSlots == usedSlots &&
        !needUpdateShadowAtlas){
        if (!hasShadowAtlas){
            needUpdateShadowBindings = true;
        }
        hasShadowAtlas = true;
        return true;
    }

    shadowAtlasFramebuffer.destroyFramebuffer();
    // LINEAR on a comparison sampler is hardware PCF: each tap is bilinearly filtered
    // over 2x2 comparison results, so every quality level gets softer edges for free.
    if (!shadowAtlasFramebuffer.createDepthOnlyFramebuffer(
            atlasWidth, atlasHeight,
            TextureFilter::LINEAR, TextureFilter::LINEAR,
            TextureWrap::CLAMP_TO_BORDER, TextureWrap::CLAMP_TO_BORDER, true)){
        shadowAtlasSlotResolution = 0;
        shadowAtlasCols = 0;
        shadowAtlasRows = 0;
        shadowAtlasUsedSlots = 0;
        initShadowAtlasRects();
        hasShadowAtlas = false;
        needUpdateShadowBindings = true;
        return false;
    }

    if (shadowAtlasSlotResolution != slotResolution){
        // cascades are fitted to the slot texels
        auto lights = scene->getComponentArray<LightComponent>();
        for (size_t i = 0; i < lights->size(); i++){
            LightComponent& light = lights->getComponentFromIndex(i);
            if (light.type == LightType::DIRECTIONAL){
                light.needUpdateShadowCamera = true;
            }
        }
    }

    shadowAtlasSlotResolution = slotResolution;
    shadowAtlasCols = atlasCols;
    shadowAtlasRows = atlasRows;
    shadowAtlasUsedSlots = usedSlots;
    initShadowAtlasRects();
    needUpdateShadowAtlas = false;
    hasShadowAtlas = true;
    needUpdateShadowBindings = true;
    return true;
}

bool RenderSystem::ensureShadowPointAtlas(unsigned int slotResolution){
    slotResolution = clampShadowAtlasSlotResolution(slotResolution, SHADOW_POINT_ATLAS_COLS, SHADOW_POINT_ATLAS_ROWS);
    if (slotResolution < 1){
        return false;
    }

    int atlasWidth = (int)slotResolution * SHADOW_POINT_ATLAS_COLS;
    int atlasHeight = (int)slotResolution * SHADOW_POINT_ATLAS_ROWS;

    if (shadowPointAtlasFramebuffer.isCreated() && shadowPointAtlasSlotResolution == slotResolution && !needUpdateShadowPointAtlas){
        if (!hasShadowPointAtlas){
            needUpdateShadowBindings = true;
        }
        hasShadowPointAtlas = true;
        return true;
    }

    shadowPointAtlasFramebuffer.destroyFramebuffer();
    if (!shadowPointAtlasFramebuffer.createFramebuffer(
            TextureType::TEXTURE_2D, atlasWidth, atlasHeight,
            TextureFilter::NEAREST, TextureFilter::NEAREST,
            TextureWrap::CLAMP_TO_BORDER, TextureWrap::CLAMP_TO_BORDER, true)){
        hasShadowPointAtlas = false;
        return false;
    }

    shadowPointAtlasSlotResolution = slotResolution;
    needUpdateShadowPointAtlas = false;
    hasShadowPointAtlas = true;
    needUpdateShadowBindings = true;
    return true;
}

Rect RenderSystem::getShadowAtlasSlotRect(int slotIndex) const{
    if (shadowAtlasCols < 1 || slotIndex < 0 || slotIndex >= shadowAtlasUsedSlots){
        return Rect();
    }

    int col = slotIndex % shadowAtlasCols;
    int row = slotIndex / shadowAtlasCols;
    float x = (float)(col * (int)shadowAtlasSlotResolution);
    float y = (float)(row * (int)shadowAtlasSlotResolution);
    return Rect(x, y, (float)shadowAtlasSlotResolution, (float)shadowAtlasSlotResolution);
}

Rect RenderSystem::getShadowPointAtlasSlotRect(int slotIndex) const{
    int col = slotIndex % SHADOW_POINT_ATLAS_COLS;
    int row = slotIndex / SHADOW_POINT_ATLAS_COLS;
    float x = (float)(col * (int)shadowPointAtlasSlotResolution);
    float y = (float)(row * (int)shadowPointAtlasSlotResolution);
    return Rect(x, y, (float)shadowPointAtlasSlotResolution, (float)shadowPointAtlasSlotResolution);
}

bool RenderSystem::checkPBRFrabebufferUpdate(Material& material){
    return (
        ShaderTextures::isFramebufferOutdated(material.shaderTextures) ||
        material.baseColorTexture.isFramebufferOutdated() ||
        material.metallicRoughnessTexture.isFramebufferOutdated() ||
        material.normalTexture.isFramebufferOutdated() ||
        material.occlusionTexture.isFramebufferOutdated() ||
        material.emissiveTexture.isFramebufferOutdated() );
}

bool RenderSystem::checkPBRTextures(const Material& material, const MeshComponent& mesh, const SceneShading& shading){
    bool hasBaseColor = hasTexture(material.baseColorTexture);

    // lit by lights, or by the environment alone, as getSubmeshShading decides
    const bool receiveLights = mesh.receiveLights;
    const bool lit = (shading.lights || ((shading.ibl || shading.reflectionProbes) && mesh.receiveIBL)) && receiveLights;
    bool hasOtherPBRTextures = false;
    if (lit) {
        hasOtherPBRTextures = hasTexture(material.metallicRoughnessTexture) ||
                              hasTexture(material.normalTexture) ||
                              hasTexture(material.occlusionTexture) ||
                              hasTexture(material.emissiveTexture);
    } else if (shading.lights2D && receiveLights) {
        // the 2D light path samples only the normal map from the PBR set
        hasOtherPBRTextures = hasTexture(material.normalTexture);
    }

    return hasBaseColor || hasOtherPBRTextures;
}

// asks for all of them, so they load at the same time
bool RenderSystem::areTexturesReady(Material& material, ShaderData& shaderData, bool terrain){
    bool ready = true;
    auto ask = [&](Texture& texture, TextureShaderType type){
        const TextureFilter minFilter = terrain ? getTerrainMinFilter(texture.getMinFilter()) : texture.getMinFilter();
        if (shaderData.getTextureIndex(type).first != -1 && !isTextureReady(texture, minFilter))
            ready = false;
    };

    ask(material.baseColorTexture, TextureShaderType::BASECOLOR);
    ask(material.metallicRoughnessTexture, TextureShaderType::METALLICROUGHNESS);
    ask(material.occlusionTexture, TextureShaderType::OCCULSION);
    ask(material.emissiveTexture, TextureShaderType::EMISSIVE);
    ask(material.normalTexture, TextureShaderType::NORMAL);

    return areShaderTexturesReady(material.shaderTextures, shaderData) && ready;
}

bool RenderSystem::areShaderTexturesReady(ShaderTextureValues& textures, ShaderData& shaderData){
    bool ready = true;
    for (const ShaderTextureInfo& parameter : shaderData.textureParameters){
        for (auto& texture : textures){
            if (texture.first == parameter.name && texture.second.getType() == parameter.type &&
                    !isTextureReady(texture.second, getParameterMinFilter(parameter, texture.second)))
                ready = false;
        }
    }

    return ready;
}

// what is not a mesh changes with all of its textures too
bool RenderSystem::updateTextures(Texture& texture, TextureShaderType type, TextureRender* fallback, ShaderTextureValues& textures, ShaderData& shaderData, ObjectRender& render, bool tiled){
    const bool ready = isTextureReady(texture, tiled ? getTerrainMinFilter(texture.getMinFilter()) : texture.getMinFilter());
    if (!areShaderTexturesReady(textures, shaderData) || !ready)
        return false;

    TextureRender* textureRender = getMaterialTextureRender(texture, fallback, tiled);
    if (!textureRender || !textureRender->isCreated() || !loadShaderTextures(textures, shaderData, render))
        return false;

    render.addTexture(shaderData.getTextureIndex(type), ShaderStageType::FRAGMENT, textureRender);
    return true;
}

// a material changes with all of its textures
bool RenderSystem::loadMaterialTextures(Material& material, ShaderData& shaderData, ObjectRender& render, bool receiveLights, bool terrain){
    if (!areTexturesReady(material, shaderData, terrain) ||
            !loadPBRTextures(material, shaderData, render, receiveLights, terrain) ||
            !loadShaderTextures(material.shaderTextures, shaderData, render)){
        return false;
    }

    // also those this variant does not read
    for (Texture* texture : {&material.baseColorTexture, &material.metallicRoughnessTexture, &material.normalTexture, &material.occlusionTexture, &material.emissiveTexture}){
        texture->releaseShown();
    }
    for (auto& texture : material.shaderTextures){
        texture.second.releaseShown();
    }

    return true;
}

void RenderSystem::updateMaterialTextures(MeshComponent& mesh, Submesh& submesh, bool terrain){
    if (loadMaterialTextures(submesh.material, submesh.shader->shaderData, submesh.render, mesh.receiveLights, terrain)){
        // and other parameter values
        if (submesh.needUpdateTexture)
            mesh.needUpdateShaderUniforms = true;
        submesh.needUpdateTexture = false;
        submesh.hideUntilTexture = false;
    }
}

// a new material may have other maps or another shader file
bool RenderSystem::changesVariant(const MeshComponent& mesh, int submeshIndex, const TerrainComponent* terrain){
    const Submesh& submesh = mesh.submeshes[submeshIndex];
    const bool textured = (submesh.shaderProperties & ((1u << 1) | (1u << 2))) != 0; // 'Uv1' or 'Uv2'
    bool textures = checkPBRTextures(submesh.material, mesh, getSceneShading());
    if (terrain){
        textures = textures || !terrain->blendMaps.empty();
    }else if (textures && !textured){
        // without coordinates it draws none
        textures = getSubmeshAttributes(mesh, submeshIndex, false).texCoord1;
    }
    const std::string& ownShader = submesh.material.shader;
    return textured != textures ||
        submesh.hasNormalMap != hasTexture(submesh.material.normalTexture) ||
        submesh.shaderFileId != ShaderPool::registerCustomShader(ownShader.empty() && !terrain ? scene->getDefaultCustomShader(ShaderType::MESH) : ownShader);
}

bool RenderSystem::loadPBRTextures(Material& material, ShaderData& shaderData, ObjectRender& render, bool receiveLights, bool terrain){
    // the textures the variant declares, as lights, the environment or 2D lights make it read them
    auto bind = [&](Texture& texture, TextureShaderType type, TextureRender* fallback){
        const std::pair<int, int> slot = shaderData.getTextureIndex(type);
        if (slot.first == -1)
            return true;
        TextureRender* textureRender = getMaterialTextureRender(texture, fallback, terrain);
        if (textureRender && !textureRender->isCreated())
            return false;
        render.addTexture(slot, ShaderStageType::FRAGMENT, textureRender ? textureRender : fallback);
        return true;
    };

    // a missing emissive texture is white, as glTF multiplies emissiveFactor by it
    if (!bind(material.baseColorTexture, TextureShaderType::BASECOLOR, &emptyWhite) ||
            !bind(material.metallicRoughnessTexture, TextureShaderType::METALLICROUGHNESS, &emptyWhite) ||
            !bind(material.occlusionTexture, TextureShaderType::OCCULSION, &emptyWhite) ||
            !bind(material.emissiveTexture, TextureShaderType::EMISSIVE, &emptyWhite) ||
            !bind(material.normalTexture, TextureShaderType::NORMAL, &emptyNormal)){
        return false;
    }

    if (hasLights && receiveLights){
        loadSpotMaskTexture(shaderData, render);
    }

    return true;
}

void RenderSystem::updateShadowBindings(){
    if (!needUpdateShadowBindings){
        return;
    }

    auto meshes = scene->getComponentArray<MeshComponent>();
    for (int i = 0; i < meshes->size(); i++){
        MeshComponent& mesh = meshes->getComponentFromIndex(i);
        if (!mesh.loaded || mesh.needReload){
            continue;
        }

        for (int s = 0; s < mesh.numSubmeshes; s++){
            bool has3DShadows = mesh.submeshes[s].shaderProperties & (1u << 4);  // 'Shw'
            bool has2DShadows = mesh.submeshes[s].shaderProperties & (1u << 23); // 'S2d'
            if (!has3DShadows && !has2DShadows){
                continue;
            }
            if (!mesh.submeshes[s].shader){
                continue;
            }

            ShaderData& shaderData = mesh.submeshes[s].shader.get()->shaderData;
            if (has3DShadows){
                loadShadowTextures(shaderData, mesh.submeshes[s].render, mesh.receiveLights, true);
            }
            if (has2DShadows){
                loadShadow2DTexture(shaderData, mesh.submeshes[s].render, true);
            }
        }
    }

    needUpdateShadowBindings = false;
}

void RenderSystem::loadShadowTextures(ShaderData& shaderData, ObjectRender& render, bool receiveLights, bool receiveShadows){
    std::pair<int, int> slotTex(-1, -1);

    if (hasLights && receiveLights && hasShadows && receiveShadows){
        // Bind a depth/comparison fallback when the projective atlas is absent.
        slotTex = shaderData.getTextureIndex(TextureShaderType::SHADOWATLAS);
        render.addTexture(slotTex, ShaderStageType::FRAGMENT,
                          hasShadowAtlas ? &shadowAtlasFramebuffer.getDepthTexture() : &emptyShadowDepth);

        slotTex = shaderData.getTextureIndex(TextureShaderType::SHADOWPOINTATLAS);
        render.addTexture(slotTex, ShaderStageType::FRAGMENT,
                          hasShadowPointAtlas ? &shadowPointAtlasFramebuffer.getColorTexture() : &emptyWhite);
    }
}

void RenderSystem::loadShadow2DTexture(ShaderData& shaderData, ObjectRender& render, bool receiveShadows2D){
    if (receiveShadows2D){
        // same white fallback as the 3D atlases: decoded depth ~1.0 = unoccluded
        std::pair<int, int> slotTex = shaderData.getTextureIndex(TextureShaderType::SHADOW2DATLAS);
        render.addTexture(slotTex, ShaderStageType::FRAGMENT,
                          hasShadow2DAtlas ? &shadow2DAtlasFramebuffer.getColorTexture() : &emptyWhite);
    }
}

// Merges every enabled Occluder2D into occluder2DSegments as a world-space line
// list: each vertex carries its own endpoint (POSITION) plus the segment's other
// endpoint (TEXCOORD1), which the shadow2d vertex shader needs to unwrap segments
// crossing the polar seam. Returns the vertex count.
unsigned int RenderSystem::buildOccluder2DSegments(){
    occluder2DSegments.clear();

    auto occluders = scene->getComponentArray<Occluder2DComponent>();

    std::vector<Vector2> worldPoints;
    for (int i = 0; i < occluders->size(); i++){
        Occluder2DComponent& occluder = occluders->getComponentFromIndex(i);
        if (!occluder.enabled){
            continue;
        }
        Entity entity = occluders->getEntity(i);
        Transform* transform = scene->findComponent<Transform>(entity);
        if (!transform || !transform->visibleInHierarchy){
            continue;
        }

        worldPoints.clear();
        bool closed = true;

        if (occluder.shape == Occluder2DShape::AUTO_QUAD){
            MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
            if (!mesh || mesh->aabb == AABB::ZERO){
                continue;
            }
            Vector3 mn = mesh->aabb.getMinimum();
            Vector3 mx = mesh->aabb.getMaximum();
            worldPoints.push_back(Vector2(mn.x, mn.y));
            worldPoints.push_back(Vector2(mx.x, mn.y));
            worldPoints.push_back(Vector2(mx.x, mx.y));
            worldPoints.push_back(Vector2(mn.x, mx.y));
        }else{
            worldPoints.assign(occluder.points.begin(), occluder.points.end());
            closed = occluder.closed;
        }

        size_t numPoints = worldPoints.size();
        if (numPoints < 2){
            continue;
        }

        for (size_t p = 0; p < numPoints; p++){
            Vector3 world = transform->modelMatrix * Vector3(worldPoints[p].x, worldPoints[p].y, 0.0f);
            worldPoints[p] = Vector2(world.x, world.y);
        }

        size_t numSegments = closed ? numPoints : (numPoints - 1);
        for (size_t s = 0; s < numSegments; s++){
            const Vector2& a = worldPoints[s];
            const Vector2& b = worldPoints[(s + 1) % numPoints];

            occluder2DSegments.push_back(a.x);
            occluder2DSegments.push_back(a.y);
            occluder2DSegments.push_back(b.x);
            occluder2DSegments.push_back(b.y);

            occluder2DSegments.push_back(b.x);
            occluder2DSegments.push_back(b.y);
            occluder2DSegments.push_back(a.x);
            occluder2DSegments.push_back(a.y);
        }
    }

    return (unsigned int)(occluder2DSegments.size() / 4);
}

bool RenderSystem::loadOccluder2DPass(unsigned int vertexCapacity){
    if (!Engine::isViewLoaded())
        return false;

    destroyOccluder2DPass(); // also called when growing the buffer capacity

    ObjectRender& render = occluder2DRender;

    render.beginLoad(PrimitiveType::LINES);

    shadow2DShader = requestShader(ShaderType::SHADOW2D, 0);
    if (!shadow2DShader->isCreated())
        return false;
    render.setShader(shadow2DShader.get());
    ShaderData& shaderData = shadow2DShader.get()->shaderData;

    shadow2DSlotParams = shaderData.getUniformBlockIndex(UniformBlockType::SHADOW2D_VS_PARAMS);

    occluder2DBuffer.clear();
    occluder2DBuffer.addAttribute(AttributeType::POSITION, 2, 0);
    occluder2DBuffer.addAttribute(AttributeType::TEXCOORD1, 2, 2 * sizeof(float));
    occluder2DBuffer.setStride(4 * sizeof(float));
    occluder2DBuffer.setRenderAttributes(true);
    occluder2DBuffer.setUsage(BufferUsage::STREAM);

    size_t bufferSize = vertexCapacity * occluder2DBuffer.getStride();
    if (bufferSize == 0)
        return false;

    occluder2DBuffer.getRender()->createBuffer(bufferSize, occluder2DBuffer.getData(), occluder2DBuffer.getType(), occluder2DBuffer.getUsage());
    for (auto const &attr : occluder2DBuffer.getAttributes()) {
        render.addAttribute(shaderData.getAttrIndex(attr.first), occluder2DBuffer.getRender(), attr.second.getElements(), attr.second.getDataType(), occluder2DBuffer.getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
    }

    if (!render.endLoad(PIP_DEPTH, false, true, CullingMode::BACK, WindingOrder::CCW)){
        return false;
    }

    occluder2DBufferCapacity = vertexCapacity;
    occluder2DLoaded = true;
    return true;
}

void RenderSystem::destroyOccluder2DPass(){
    if (!occluder2DLoaded)
        return;

    if (shadow2DShader){
        shadow2DShader.reset();
        ShaderPool::remove(ShaderType::SHADOW2D, 0);
    }

    occluder2DRender.destroy();

    occluder2DBuffer.clearAll();
    occluder2DBuffer.getRender()->destroyBuffer();

    shadow2DSlotParams = -1;
    occluder2DBufferCapacity = 0;
    occluder2DLoaded = false;
}

TextureRender* RenderSystem::getShaderSampler(TextureFilter filter, TextureWrap wrap){
    const int f = (filter == TextureFilter::NEAREST) ? 0 : (filter == TextureFilter::LINEAR) ? 1 : 2;
    const int w = (wrap == TextureWrap::REPEAT) ? 0 : (wrap == TextureWrap::MIRRORED_REPEAT) ? 2 : 1;

    return &shaderSamplers[f * 3 + w];
}

bool RenderSystem::loadShaderTextures(ShaderTextureValues& textures, ShaderData& shaderData, ObjectRender& render){
    for (const ShaderTextureInfo& parameter : shaderData.textureParameters){
        const std::pair<int, int> slot = shaderData.getTextureParameterIndex(parameter);
        if (slot.first == -1)
            continue;

        TextureRender* fallback = &emptyWhite;
        if (parameter.type == TextureType::TEXTURE_CUBE){
            fallback = (parameter.defaultTexture == ShaderTextureDefault::WHITE) ? &emptyCubeWhite : &emptyCubeBlack;
        }else if (parameter.defaultTexture == ShaderTextureDefault::BLACK){
            fallback = &emptyBlack;
        }else if (parameter.defaultTexture == ShaderTextureDefault::NORMAL){
            fallback = &emptyNormal;
        }

        TextureRender* textureRender = NULL;
        for (auto& texture : textures){
            if (texture.first == parameter.name){
                if (!texture.second.empty() && !texture.second.isFramebuffer() && texture.second.getType() != parameter.type){
                    Log::warn("Shader texture '%s' is not of the type its parameter declares", parameter.name.c_str());
                    break;
                }
                textureRender = getLevelsRender(texture.second, getParameterMinFilter(parameter, texture.second));
                if (!textureRender){
                    textureRender = texture.second.getRender(fallback);
                }else if (textureRender->isCreated()){
                    texture.second.releaseShown();
                }
                break;
            }
        }
        if (textureRender && !textureRender->isCreated()){
            return false;
        }

        render.addTexture(slot, parameter.stage, textureRender ? textureRender : fallback, getShaderSampler(parameter.filter, parameter.wrap));
    }

    return true;
}

bool RenderSystem::loadDepthTexture(Material& material, ShaderData& shaderData, ObjectRender& render, bool terrain){
    TextureRender* textureDepthRender = getMaterialTextureRender(material.baseColorTexture, &emptyWhite, terrain);
    std::pair<int, int> slotTex = shaderData.getTextureIndex(TextureShaderType::DEPTHTEXTURE);
    if (textureDepthRender){
        if (!textureDepthRender->isCreated()){
            return false;
        }
        render.addTexture(slotTex, ShaderStageType::FRAGMENT, textureDepthRender);
    }else{
        render.addTexture(slotTex, ShaderStageType::FRAGMENT, &emptyWhite);
    }

    return true;
}

bool RenderSystem::loadGBufferTextures(Material& material, ShaderData& shaderData, ObjectRender& render, bool terrain){
    // base color (albedo + alpha cutout); bound only when the gbuffer variant declares it
    std::pair<int, int> slotBase = shaderData.getTextureIndex(TextureShaderType::BASECOLOR);
    if (slotBase.first != -1){
        TextureRender* t = getMaterialTextureRender(material.baseColorTexture, &emptyWhite, terrain);
        if (!t || !t->isCreated()){
            return false;
        }
        render.addTexture(slotBase, ShaderStageType::FRAGMENT, t);
    }

    // metallic-roughness (per-pixel roughness/metallic)
    std::pair<int, int> slotMR = shaderData.getTextureIndex(TextureShaderType::METALLICROUGHNESS);
    if (slotMR.first != -1){
        TextureRender* t = getMaterialTextureRender(material.metallicRoughnessTexture, &emptyWhite, terrain);
        if (!t || !t->isCreated()){
            return false;
        }
        render.addTexture(slotMR, ShaderStageType::FRAGMENT, t);
    }

    // baked occlusion, written to color[3] for the SSR composite
    std::pair<int, int> slotOcclusion = shaderData.getTextureIndex(TextureShaderType::OCCULSION);
    if (slotOcclusion.first != -1){
        TextureRender* t = getMaterialTextureRender(material.occlusionTexture, &emptyWhite, terrain);
        if (!t || !t->isCreated()){
            return false;
        }
        render.addTexture(slotOcclusion, ShaderStageType::FRAGMENT, t);
    }

    return true;
}

namespace {
    // The loader parses the scale back out of the suffix, so the cache key carries it
    std::string terrainSourceKey(const Texture& texture){
        const std::string path = texture.getPath(0);
        if (path.empty()){
            return std::string();
        }
        return TextureData::hasSvgExtension(path.c_str()) ? TextureData::buildSvgScalePath(path, texture.getSvgScale()) : path;
    }

    bool terrainLayerHasSurfaceMaps(const TerrainSurfaceLayer& layer){
        return !layer.occlusionTexture.empty() || !layer.roughnessTexture.empty() ||
               !layer.metallicTexture.empty() || !layer.heightTexture.empty();
    }

    // A map is read from its conventional channel when it has color, and from its only
    // channel when it is grayscale, so packed and separate sources both work
    unsigned char terrainSourceChannel(TextureData* source, size_t texel, int channel, unsigned char fallback){
        if (!source || !source->getData()){
            return fallback;
        }
        const int channels = source->getChannels();
        if (channel == 3 && channels < 4){
            return fallback;
        }
        const unsigned char* pixels = static_cast<const unsigned char*>(source->getData());
        return pixels[texel * channels + ((channels < 3) ? 0 : channel)];
    }
}

// a copy with this filter, or null when it is the one of the texture
TextureRender* RenderSystem::getLevelsRender(Texture& texture, TextureFilter minFilter){
    if (texture.empty() || texture.isFramebuffer() || minFilter == texture.getMinFilter()){
        return NULL;
    }

    Texture levels = texture;
    levels.setMinFilter(minFilter);
    TextureRender* render = levels.getRender(nullptr);
    // nothing else holds the copy, and the pool drops what nothing holds
    if (render){
        levels.releaseShown();
        levelTextures[levels.getRenderId()] = levels;
    }else if (levels.empty()){
        // a file that fails is not read again
        levels.setMinFilter(texture.getMinFilter());
        texture = levels;
    }

    return render;
}

// a terrain or water map left at Linear binds a mipmapped copy
TextureRender* RenderSystem::getMaterialTextureRender(Texture& texture, TextureRender* fallback, bool tiled){
    TextureRender* levels = tiled ? getLevelsRender(texture, getTerrainMinFilter(texture.getMinFilter())) : NULL;
    if (levels && levels->isCreated()){
        texture.releaseShown();
    }
    return levels ? levels : texture.getRender(fallback);
}

bool RenderSystem::isTextureReady(Texture& texture, TextureFilter minFilter){
    if (texture.empty()){
        return true;
    }

    TextureRender* levels = getLevelsRender(texture, minFilter);
    const bool ready = levels ? levels->isCreated() : texture.isReady();
    waitingTextures = waitingTextures || (!ready && !texture.isFramebuffer());

    return ready;
}

// Read here rather than through Texture, which would upload a 2D image per layer on top
// of the array. Rebuilt only when the set of source files changes.
RenderSystem::TerrainDetailArray* RenderSystem::getTerrainDetailArray(Entity entity, TerrainComponent& terrain){
    // The shader reaches all three layers of any bound blend map, so colors come in threes
    const bool indexed = hasTerrainMaterialIndex(terrain);
    const size_t layerCount = std::min(terrain.surfaceLayers.size(), (size_t)getTerrainLayerLimit(terrain));
    const size_t colorSlices = indexed ? layerCount : ((layerCount + 2) / 3) * 3;

    // One slice key per array slice: the color slices first, then the normal and packed
    // surface slices of the layers that have them
    std::vector<std::string> sliceKeys(colorSlices);
    std::array<int, MAX_TERRAIN_MATERIALS> normalSlice;
    std::array<int, MAX_TERRAIN_MATERIALS> surfaceSlice;
    std::array<bool, MAX_TERRAIN_MATERIALS> colorAlpha;
    normalSlice.fill(-1);
    surfaceSlice.fill(-1);
    colorAlpha.fill(false);

    bool anySource = false;
    for (size_t i = 0; i < layerCount; i++){
        const TerrainSurfaceLayer& layer = terrain.surfaceLayers[i];
        sliceKeys[i] = terrainSourceKey(layer.colorTexture);
        anySource = anySource || !sliceKeys[i].empty();

        if (!layer.pbr){
            continue;
        }
        if (!layer.normalTexture.empty()){
            normalSlice[i] = (int)sliceKeys.size();
            sliceKeys.push_back("normal|" + terrainSourceKey(layer.normalTexture));
            anySource = true;
        }
        if (terrainLayerHasSurfaceMaps(layer)){
            surfaceSlice[i] = (int)sliceKeys.size();
            sliceKeys.push_back("surface|" + terrainSourceKey(layer.occlusionTexture) + "|" + terrainSourceKey(layer.roughnessTexture) +
                                "|" + terrainSourceKey(layer.metallicTexture) + "|" + terrainSourceKey(layer.heightTexture));
            anySource = true;
        }
    }

    const bool indexedLibrary = indexed && layerCount > 0;
    if (!anySource && !indexedLibrary){
        destroyTerrainDetailArray(entity);
        return NULL;
    }

    // One sampler covers every slice, so the first assigned layer sets it for all of them
    const Texture* sampled = &terrain.surfaceLayers[0].colorTexture;
    for (size_t i = 0; i < layerCount; i++){
        if (!terrain.surfaceLayers[i].colorTexture.empty()){
            sampled = &terrain.surfaceLayers[i].colorTexture;
            break;
        }
    }

    const TextureFilter minFilter = getTerrainMinFilter(sampled->getMinFilter());

    auto matches = [&](const TerrainDetailArray& other){
        return !other.outdated && other.sliceKeys == sliceKeys && other.minFilter == minFilter && other.magFilter == sampled->getMagFilter() &&
               other.wrapU == sampled->getWrapU() && other.wrapV == sampled->getWrapV();
    };

    auto it = terrainDetailArrays.find(entity);
    if (it != terrainDetailArrays.end()){
        if (matches(it->second)){
            // A set that could not be built is remembered, not retried every frame
            return it->second.failed ? NULL : &it->second;
        }
        destroyTerrainDetailArray(entity);
    }

    auto remember = [&](bool failed) -> TerrainDetailArray& {
        TerrainDetailArray& entry = terrainDetailArrays[entity];
        entry.sliceKeys = sliceKeys;
        entry.colorSlices = (int)colorSlices;
        entry.normalSlice = normalSlice;
        entry.surfaceSlice = surfaceSlice;
        entry.colorAlpha = colorAlpha;
        entry.minFilter = minFilter;
        entry.magFilter = sampled->getMagFilter();
        entry.wrapU = sampled->getWrapU();
        entry.wrapV = sampled->getWrapV();
        entry.failed = failed;
        return entry;
    };

    std::shared_ptr<TextureRender> shared;
    for (const auto& entry : terrainDetailArrays){
        if (!entry.second.failed && matches(entry.second)){
            shared = entry.second.render;
            colorAlpha = entry.second.colorAlpha;
            break;
        }
    }
    if (shared){
        TerrainDetailArray& detail = remember(false);
        detail.render = shared;
        return &detail;
    }

    // A map shared by several layers is read once, and the array takes the largest of them
    std::map<std::string, TextureData> sources;
    int width = 0;
    int height = 0;
    auto source = [&](const Texture& texture) -> TextureData* {
        const std::string key = terrainSourceKey(texture);
        if (key.empty()){
            return NULL;
        }
        auto found = sources.find(key);
        if (found == sources.end()){
            found = sources.emplace(key, TextureData()).first;
            if (!found->second.loadTextureFromFile(key.c_str())){
                return NULL;
            }
            // stb hands over the pixels, and nothing else will free them
            found->second.setDataOwned(true);
            found->second.convertHDRToRGBA();
            width = std::max(width, found->second.getWidth());
            height = std::max(height, found->second.getHeight());
        }
        return found->second.getData() ? &found->second : NULL;
    };

    struct SliceSources{
        enum Kind{ SLICE_COLOR, SLICE_NORMAL, SLICE_SURFACE };
        Kind kind = SLICE_COLOR;
        TextureData* color = NULL;
        TextureData* normal = NULL;
        TextureData* occlusion = NULL;
        TextureData* roughness = NULL;
        TextureData* metallic = NULL;
        TextureData* height = NULL;
    };
    std::vector<SliceSources> sliceSources(sliceKeys.size());
    for (size_t i = 0; i < layerCount; i++){
        const TerrainSurfaceLayer& layer = terrain.surfaceLayers[i];
        sliceSources[i].color = source(layer.colorTexture);
        colorAlpha[i] = sliceSources[i].color && sliceSources[i].color->isTransparent();
        if (normalSlice[i] >= 0){
            sliceSources[normalSlice[i]].kind = SliceSources::SLICE_NORMAL;
            sliceSources[normalSlice[i]].normal = source(layer.normalTexture);
        }
        if (surfaceSlice[i] >= 0){
            SliceSources& packed = sliceSources[surfaceSlice[i]];
            packed.kind = SliceSources::SLICE_SURFACE;
            packed.occlusion = source(layer.occlusionTexture);
            packed.roughness = source(layer.roughnessTexture);
            packed.metallic = source(layer.metallicTexture);
            packed.height = source(layer.heightTexture);
        }
    }

    if (width == 0){
        if (!indexedLibrary){
            remember(true);
            return NULL;
        }
        width = 1;
        height = 1;
    }
    if (width > MAX_TERRAIN_DETAIL_SIZE || height > MAX_TERRAIN_DETAIL_SIZE){
        Log::warn("Terrain detail maps are capped at %d px, larger sources are downscaled", MAX_TERRAIN_DETAIL_SIZE);
        width = std::min(width, MAX_TERRAIN_DETAIL_SIZE);
        height = std::min(height, MAX_TERRAIN_DETAIL_SIZE);
    }

    const size_t arrayBytes = (size_t)sliceKeys.size() * (size_t)width * (size_t)height * 4ull;
    if (width > 512 && arrayBytes > 512ull * 1024ull * 1024ull){
        Log::warn("Terrain detail array would be %d MB with %d px sources and %d slices; using 512 px",
                  (int)(arrayBytes / (1024ull * 1024ull)), width, (int)sliceKeys.size());
        width = 512;
        height = 512;
    }

    for (auto& entry : sources){
        // A map that failed to load is kept so it is not retried, but it has nothing to resize
        if (!entry.second.getData()){
            continue;
        }
        if (entry.second.getWidth() != width || entry.second.getHeight() != height){
            entry.second.resize(width, height);
        }
    }

    // Slices share one format, and the packed ones need four channels anyway
    const size_t texels = (size_t)width * height;
    std::vector<std::vector<unsigned char>> slices(sliceKeys.size());
    std::vector<void*> data(sliceKeys.size());
    std::vector<size_t> size(sliceKeys.size());
    for (size_t s = 0; s < sliceKeys.size(); s++){
        const SliceSources& src = sliceSources[s];
        // An unassigned map falls back to the neutral value of its channel: white for
        // color and surface, and a flat normal that leaves the geometry alone
        slices[s].resize(texels * 4, 0xFF);
        for (size_t t = 0; t < texels; t++){
            unsigned char* texel = &slices[s][t * 4];
            if (src.kind == SliceSources::SLICE_NORMAL){
                texel[0] = terrainSourceChannel(src.normal, t, 0, 0x80);
                texel[1] = terrainSourceChannel(src.normal, t, 1, 0x80);
                texel[2] = terrainSourceChannel(src.normal, t, 2, 0xFF);
            }else if (src.kind == SliceSources::SLICE_SURFACE){
                texel[0] = terrainSourceChannel(src.occlusion, t, 0, 0xFF);
                texel[1] = terrainSourceChannel(src.roughness, t, 1, 0xFF);
                texel[2] = terrainSourceChannel(src.metallic, t, 2, 0xFF);
                texel[3] = terrainSourceChannel(src.height, t, 0, 0xFF);
            }else{
                texel[0] = terrainSourceChannel(src.color, t, 0, 0xFF);
                texel[1] = terrainSourceChannel(src.color, t, 1, 0xFF);
                texel[2] = terrainSourceChannel(src.color, t, 2, 0xFF);
                texel[3] = terrainSourceChannel(src.color, t, 3, 0xFF);
            }
        }
        data[s] = slices[s].data();
        size[s] = slices[s].size();
    }

    TerrainDetailArray& detail = remember(false);
    detail.render = std::make_shared<TextureRender>();
    if (!detail.render->createTexture("terrain|detail|" + std::to_string(entity), width, height,
            ColorFormat::RGBA, TextureType::TEXTURE_ARRAY, (int)sliceKeys.size(), data.data(), size.data(),
            minFilter, sampled->getMagFilter(), sampled->getWrapU(), sampled->getWrapV())){
        detail.failed = true;
        return NULL;
    }

    return &detail;
}

void RenderSystem::needReloadTerrainLayers(const std::string& path){
    for (auto& [entity, detail] : terrainDetailArrays){
        for (const std::string& key : detail.sliceKeys){
            detail.outdated = detail.outdated || key.find(path) != std::string::npos;
        }
    }
}

void RenderSystem::destroyTerrainDetailArray(Entity entity){
    auto it = terrainDetailArrays.find(entity);
    if (it != terrainDetailArrays.end()){
        it->second.materialTexture.destroyTexture();
        // the last terrain using it
        if (it->second.render.use_count() == 1){
            it->second.render->destroyTexture();
        }
        terrainDetailArrays.erase(it);
    }
}

// Factors change without rebuilding the array, so the block is filled at draw time
void RenderSystem::applyTerrainLayersUniform(ObjectRender& render, int slot, Entity entity, TerrainComponent& terrain){
    if (slot == -1){
        return;
    }

    auto it = terrainDetailArrays.find(entity);
    const TerrainDetailArray* detail = (it != terrainDetailArrays.end() && !it->second.failed) ? &it->second : NULL;

    fs_terrain_layers_t layers;
    fillTerrainMaterialUniforms(layers.colorFactor, layers.uvTransform, layers.surface, layers.slices,
                                MAX_TERRAIN_LAYERS, terrain, detail);

    render.applyUniformBlock(slot, sizeof(fs_terrain_layers_t), &layers);
}

void RenderSystem::fillTerrainMaterialUniforms(Vector4* colorFactor, Vector4* uvTransform, Vector4* surface, Vector4* slices,
                                               int count, const TerrainComponent& terrain, const TerrainDetailArray* detail) const{
    static const TerrainSurfaceLayer emptyLayer;
    const size_t colorDepth = detail ? (size_t)detail->colorSlices : 0;
    const size_t totalSlices = detail ? detail->sliceKeys.size() : 0;
    const float heightScale = 1.0f / std::clamp(terrain.baseBlendHeight, 0.01f, 1.0f);

    for (int i = 0; i < count; i++){
        const bool present = i < (int)terrain.surfaceLayers.size();
        const TerrainSurfaceLayer& layer = present ? terrain.surfaceLayers[i] : emptyLayer;
        const bool pbr = present && layer.pbr;

        colorFactor[i] = Vector4(layer.colorFactor.x, layer.colorFactor.y, layer.colorFactor.z, pbr ? 1.0f : 0.0f);
        uvTransform[i] = Vector4(layer.uvScale.x, layer.uvScale.y, layer.uvOffset.x, layer.uvOffset.y);
        surface[i] = Vector4(layer.roughnessFactor, layer.metallicFactor, layer.normalStrength, layer.occlusionStrength);

        const float colorSlice = ((size_t)i < colorDepth) ? (float)i : 0.0f;
        const int normalIndex = detail ? detail->normalSlice[i] : -1;
        const int surfaceIndex = detail ? detail->surfaceSlice[i] : -1;
        const float normalSlice = (normalIndex >= 0 && (size_t)normalIndex < totalSlices) ? (float)normalIndex : -1.0f;
        const float surfaceSlice = (surfaceIndex >= 0 && (size_t)surfaceIndex < totalSlices) ? (float)surfaceIndex : -1.0f;
        // w weighs the layer's height, if it has one, against the base's; the indexed shader skips an entry at 0
        const bool hasHeight = pbr ? !layer.heightTexture.empty() : (!terrain.materialIndexMode && detail && detail->colorAlpha[i]);
        slices[i] = Vector4(colorSlice, normalSlice, surfaceSlice, (!present && terrain.materialIndexMode) ? 0.0f : hasHeight ? heightScale : 1.0f);
    }
}

bool RenderSystem::loadTerrainTextures(Entity entity, TerrainComponent& terrain, ObjectRender& render, ShaderData& shaderData){
    TextureRender* textureRender = NULL;
    std::pair<int, int> slotTex(-1, -1);

    // The heightmap and the blend map span the whole 0..1 range, so their borders must read
    // the border texels, not the REPEAT blend with the opposite edge (detail maps are tiled).
    terrain.heightMap.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    terrain.heightMap.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    for (Texture& blendMap : terrain.blendMaps){
        blendMap.setWrapU(TextureWrap::CLAMP_TO_EDGE);
        blendMap.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    }

    terrain.heightMap.setHeightMapMode(true);
    textureRender = terrain.heightMap.getRender(&emptyWhite);
    slotTex = shaderData.getTextureIndex(TextureShaderType::HEIGHTMAP);
    if (textureRender){
        if (!textureRender->isCreated()){
            return false;
        }
        render.addTexture(slotTex, ShaderStageType::VERTEX, textureRender);
    }else{
        render.addTexture(slotTex, ShaderStageType::VERTEX, &emptyWhite);
    }

    // Resolve the map before sizing the array. A file-backed map has no dimensions until loaded.
    TextureRender* materialMap = &emptyWhite;
    if (terrain.materialIndexMode && !terrain.materialMap.empty()){
        terrain.materialMap.setWrapU(TextureWrap::CLAMP_TO_EDGE);
        terrain.materialMap.setWrapV(TextureWrap::CLAMP_TO_EDGE);
        terrain.materialMap.setMinFilter(TextureFilter::NEAREST);
        terrain.materialMap.setMagFilter(TextureFilter::NEAREST);
        materialMap = terrain.materialMap.getRender(&emptyWhite);
        if (!materialMap || !materialMap->isCreated()){
            return false;
        }
    }

    // Only enable blend maps covered by the array. The fallback has just one slice.
    TerrainDetailArray* detail = getTerrainDetailArray(entity, terrain);
    const bool arrayCreated = detail && detail->render->isCreated();
    slotTex = shaderData.getTextureIndex(TextureShaderType::TERRAINDETAIL);
    render.addTexture(slotTex, ShaderStageType::FRAGMENT, arrayCreated ? detail->render.get() : &emptyArrayWhite);

    // Only the indexed variant has these, and the nearest table sampler reads the IDs too
    const bool indexed = hasTerrainMaterialIndex(terrain);
    const std::pair<int, int> materialMapSlot = shaderData.getTextureIndex(TextureShaderType::TERRAINMATERIALMAP);
    if (materialMapSlot.first != -1){
        TextureRender* table = &emptyWhite;
        if (indexed && arrayCreated){
            table = &detail->materialTexture;
            if (!table->isCreated() && !table->createDynamicTexture("terrain|materials", MAX_TERRAIN_MATERIALS, 4)){
                return false;
            }
        }
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::TERRAINMATERIALS), ShaderStageType::FRAGMENT, table);
        render.addTexture(materialMapSlot, ShaderStageType::FRAGMENT, materialMap, table);
    }

    // With no ID map, or before the indexed variant loads, show the base rather than
    // reading weights as classic channels
    int coveredMaps = arrayCreated ? detail->colorSlices / 3 : 0;
    if (terrain.materialIndexMode){
        coveredMaps = (indexed && arrayCreated && materialMapSlot.first != -1) ? 1 : 0;
    }
    TextureRender* blendSampler = &emptyBlack;    // the first map's, shared by all
    for (int m = 0; m < MAX_TERRAIN_BLENDMAPS; m++){
        const bool covered = m < coveredMaps && m < static_cast<int>(terrain.blendMaps.size());
        textureRender = covered ? terrain.blendMaps[m].getRender(&emptyBlack) : NULL;
        slotTex = shaderData.getTextureIndex(static_cast<TextureShaderType>(static_cast<int>(TextureShaderType::BLENDMAP) + m));
        if (textureRender){
            if (!textureRender->isCreated()){
                return false;
            }
            if (m == 0)
                blendSampler = textureRender;
            render.addTexture(slotTex, ShaderStageType::FRAGMENT, textureRender, blendSampler);
        }else{
            render.addTexture(slotTex, ShaderStageType::FRAGMENT, &emptyBlack, blendSampler);
        }
    }

    return true;
}

bool RenderSystem::loadTerrainHeightTexture(TerrainComponent& terrain, ObjectRender& render, ShaderData& shaderData){
    std::pair<int, int> slotTex = shaderData.getTextureIndex(TextureShaderType::HEIGHTMAP);
    if (slotTex.first == -1){
        return true;
    }

    terrain.heightMap.setHeightMapMode(true);
    TextureRender* textureRender = terrain.heightMap.getRender(&emptyWhite);
    if (!textureRender || !textureRender->isCreated()){
        return false;
    }

    render.addTexture(slotTex, ShaderStageType::VERTEX, textureRender);
    return true;
}

bool RenderSystem::updateTerrainRenderTextures(Entity entity, TerrainComponent& terrain, MeshComponent& mesh){
    if (!terrain.needUpdateTexture){
        return true;
    }

    bool texLoaded = true;
    for (int s = 0; s < 2; s++){
        if (s >= mesh.numSubmeshes){
            break;
        }
        if (!mesh.submeshes[s].shader){
            texLoaded = false;
            continue;
        }
        ShaderData& shaderData = mesh.submeshes[s].shader.get()->shaderData;
        if (!loadTerrainTextures(entity, terrain, mesh.submeshes[s].render, shaderData)){
            texLoaded = false;
        }
        if (mesh.submeshes[s].depthShader){
            ShaderData& depthShaderData = mesh.submeshes[s].depthShader.get()->shaderData;
            if (!loadTerrainHeightTexture(terrain, mesh.submeshes[s].depthRender, depthShaderData)){
                texLoaded = false;
            }
        }
        if (mesh.submeshes[s].gbufferShader){
            ShaderData& gbufferShaderData = mesh.submeshes[s].gbufferShader.get()->shaderData;
            // the indexed variant has no layers block, so the bit tells
            const bool painted = (mesh.submeshes[s].gbufferShaderProperties & (1u << 9)) != 0; // 'Tpb'
            if (painted ? !loadTerrainTextures(entity, terrain, mesh.submeshes[s].gbufferRender, gbufferShaderData)
                        : !loadTerrainHeightTexture(terrain, mesh.submeshes[s].gbufferRender, gbufferShaderData)){
                texLoaded = false;
            }
        }
    }

    if (texLoaded){
        terrain.needUpdateTexture = false;
    }

    return texLoaded;
}

void RenderSystem::updateAllTerrainRenderTextures(){
    auto terrains = scene->getComponentArray<TerrainComponent>();
    for (int i = 0; i < terrains->size(); i++){
        Entity entity = terrains->getEntity(i);
        MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
        if (!mesh || !mesh->loaded || mesh->needReload){
            continue;
        }

        TerrainComponent& terrain = terrains->getComponentFromIndex(i);
        if (!updateTerrainRenderTextures(entity, terrain, *mesh) || !hasTerrainMaterialIndex(terrain)){
            continue;
        }
        auto it = terrainDetailArrays.find(entity);
        if (it == terrainDetailArrays.end() || !it->second.materialTexture.isCreated()){
            continue;
        }
        // Compared each frame: scripts can change factors without invalidating the array.
        TerrainDetailArray& detail = it->second;
        TerrainMaterialTable table;
        static_assert(sizeof(table) == 4 * MAX_TERRAIN_MATERIALS * 4 * sizeof(float));
        fillTerrainMaterialUniforms(table.colorFactor, table.uvTransform, table.surface, table.slices,
                                    MAX_TERRAIN_MATERIALS, terrain, &detail);
        if (!detail.uploadedMaterials || std::memcmp(detail.uploadedMaterials.get(), &table, sizeof(table)) != 0){
            detail.materialTexture.updateTexture(&table, sizeof(table));
            if (!detail.uploadedMaterials){
                detail.uploadedMaterials = std::make_unique<TerrainMaterialTable>();
            }
            *detail.uploadedMaterials = table;
        }
    }
}

void RenderSystem::setDisableFaceCulling(bool disableFaceCulling){
    if (this->disableFaceCulling == disableFaceCulling){
        return;
    }
    this->disableFaceCulling = disableFaceCulling;

    // Cull mode is baked into the pipeline at creation time, so every mesh must be
    // reloaded for the override to take effect (editor-only debug view).
    needReloadMeshes();
}

void RenderSystem::setDisableFog(bool disableFog){
    if (this->disableFog == disableFog){
        return;
    }
    this->disableFog = disableFog;

    // fog is a shader variant
    needReloadMeshes();
}

void RenderSystem::setDisableUnderwater(bool disableUnderwater){
    this->disableUnderwater = disableUnderwater;
}

void RenderSystem::setDisableFixedResolution(bool disableFixedResolution){
    // No reload needed: the editor always renders through Engine::getFramebuffer(),
    // so the PIP_RTT pipeline is already baked whether fixed resolution is on or off.
    this->disableFixedResolution = disableFixedResolution;
}

bool RenderSystem::isDisableFixedResolution() const{
    return disableFixedResolution;
}

std::shared_ptr<ShaderRender> RenderSystem::requestShader(ShaderType type, uint64_t properties, uint16_t customId, Entity entity){
#ifdef DORIAX_EDITOR
    // not for what the editor draws in the scene, like its icons
    if (entity == NULL_ENTITY || EntityManager::isUserEntity(entity)){
        requestedShaders.insert(ShaderPool::getShaderKey(type, properties, customId));
    }
#endif
    return ShaderPool::get(type, properties, customId);
}

ShaderBuildResult RenderSystem::requestCompute(ShaderType type, uint32_t properties){
#ifdef DORIAX_EDITOR
    requestedShaders.insert(ShaderPool::getShaderKey(type, properties));
#endif
    return ShaderPool::getComputeData(type, properties);
}

const std::set<ShaderKey>& RenderSystem::getRequestedShaders() const{
    return requestedShaders;
}

void RenderSystem::clearRequestedShaders(){
    requestedShaders.clear();
}

void RenderSystem::setAnimationPaused(bool animationPaused){
    this->animationPaused = animationPaused;
}

double RenderSystem::getAnimationTime() const{
    return animationTime;
}

void RenderSystem::resetAnimationTime(){
    animationTime = 0.0;

    auto tilemaps = scene->getComponentArray<TilemapComponent>();
    for (int i = 0; i < tilemaps->size(); i++){
        TilemapComponent& tilemap = tilemaps->getComponentFromIndex(i);
        if (tilemap.numFrames > 0)
            tilemap.needUpdateTilemap = true;
    }

    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++){
        WaterComponent& water = waters->getComponentFromIndex(i);
        std::fill_n(water.wavePhase, WATER_WAVE_COUNT, 0.0f);
        std::fill_n(water.rippleOffset, 2, Vector2(0.0f, 0.0f));
        water.crestTravel = 0.0f;
        water.time = 0.0f;
        water.pendingTime = 0.0f;
        water.spectrum.reset(); // with its old foam
        water.spectrumTime = 0.0f;
        water.surfTime = 0.0f;
        water.surfWave = 0;
    }
}

RenderSystem::SceneShading RenderSystem::getSceneShading() const{
    SceneShading shading;
    shading.lights = hasLights;
    shading.shadows = hasShadows;
    shading.onlyDirectionalLights = onlyDirectionalLights;
    shading.fog = hasFog;
    shading.fogSky = hasFogSky;
    shading.ibl = hasIBL;
    shading.reflectionProbes = hasReflectionProbes;
    shading.waterDepth = hasWaterDepth;
    shading.lights2D = hasLights2D;
    shading.shadows2D = hasShadows2D;
    return shading;
}

RenderSystem::SceneShading RenderSystem::getAuthoredSceneShading() const{
    SceneShading shading;

    // as checkLightsAndShadow and update do
    auto lights = scene->getComponentArray<LightComponent>();
    shading.lights = scene->getLightState() == LightState::ON || (scene->getLightState() == LightState::AUTO && lights->size() > 0);
    for (size_t i = 0; i < lights->size(); i++){
        shading.shadows = shading.shadows || lights->getComponentFromIndex(i).shadows;
    }
    shading.onlyDirectionalLights = shading.lights && allLightsDirectional(scene);

    // the project draws the fog the editor can hide
    auto fogs = scene->getComponentArray<FogComponent>();
    shading.fog = fogs->size() > 0;

    // as updateSkyEnvironment, which makes the maps of a cube sky, and captureSky those of a shader sky
    auto skys = scene->getComponentArray<SkyComponent>();
    if (skys->size() > 0){
        const SkyComponent& sky = skys->getComponentFromIndex(0);
        shading.ibl = isSkyCaptured(sky) || (!sky.texture.empty() && sky.texture.getNumFaces() == 6);
        shading.fogSky = shading.fog && fogs->getComponentFromIndex(0).skyBlend > 0.0f;
    }
    shading.reflectionProbes = scene->getComponentArray<ReflectionProbeComponent>()->size() > 0;

    // a shader that reads the depth is only known once built
    auto waters = scene->getComponentArray<WaterComponent>();
    for (size_t i = 0; i < waters->size(); i++){
        shading.waterDepth = shading.waterDepth || waters->getComponentFromIndex(i).depthEffects;
    }

    // as loadLights2D
    auto lights2d = scene->getComponentArray<Light2DComponent>();
    auto occluders = scene->getComponentArray<Occluder2DComponent>();
    shading.lights2D = lights2d->size() > 0;
    bool anyOccluder = false;
    for (size_t i = 0; i < occluders->size(); i++){
        anyOccluder = anyOccluder || occluders->getComponentFromIndex(i).enabled;
    }
    for (size_t i = 0; anyOccluder && i < lights2d->size() && i < MAX_LIGHTS_2D; i++){
        shading.shadows2D = shading.shadows2D || lights2d->getComponentFromIndex(i).shadows;
    }

    return shading;
}

RenderSystem::SubmeshAttributes RenderSystem::getSubmeshAttributes(const MeshComponent& mesh, int submeshIndex, bool skinned){
    const Submesh& submesh = mesh.submeshes[submeshIndex];
    SubmeshAttributes attributes;

    const auto scan = [&attributes](const std::map<AttributeType, Attribute>& list){
        for (auto const& attr : list){
            if (attr.first == AttributeType::TEXCOORD1){
                attributes.texCoord1 = true;
            }
            if (attr.first == AttributeType::TEXCOORD2){
                attributes.texCoord2 = true;
            }
            if (attr.first == AttributeType::NORMAL){
                attributes.normal = true;
            }
            if (attr.first == AttributeType::TANGENT){
                attributes.tangent = true;
            }
            if (attr.first == AttributeType::COLOR){
                if (attr.second.getElements() == 3){
                    attributes.vertexColor3 = true;
                }else{
                    attributes.vertexColor4 = true;
                }
            }
            if (attr.first == AttributeType::BONEIDS || attr.first == AttributeType::BONEWEIGHTS){
                attributes.skinning = true;
            }
            if (attr.first == AttributeType::MORPHTARGET0){
                attributes.morphTarget = true;
            }
            if (attr.first == AttributeType::MORPHNORMAL0){
                attributes.morphNormal = true;
            }
            if (attr.first == AttributeType::MORPHTANGENT0){
                attributes.morphTangent = true;
            }
        }
    };
    // the buffers loadMesh creates
    if (mesh.buffer.getSize() > 0 && mesh.buffer.isRenderAttributes()){
        scan(mesh.buffer.getAttributes());
    }
    if (mesh.indices.getSize() > 0 && mesh.indices.isRenderAttributes()){
        scan(mesh.indices.getAttributes());
    }
    for (int i = 0; i < mesh.numExternalBuffers; i++){
        if (mesh.eBuffers[i].isRenderAttributes()){
            scan(mesh.eBuffers[i].getAttributes());
        }
    }
    scan(submesh.attributes);

    // without a SkinComponent there is no palette, so the mesh draws in its bind pose
    if (!skinned){
        attributes.skinning = false;
    }
    attributes.normalMap = hasTexture(submesh.material.normalTexture);

    return attributes;
}

RenderSystem::SubmeshShading RenderSystem::getSubmeshShading(Entity entity, const MeshComponent& mesh, int submeshIndex, const SubmeshAttributes& attributes, const SceneShading& shading, const InstancedMeshComponent* instmesh, const TerrainComponent* terrain) const{
    const Submesh& submesh = mesh.submeshes[submeshIndex];
    const Material& material = submesh.material;
    SubmeshShading sh;

    bool hasPBRTextures = checkPBRTextures(material, mesh, shading);

    sh.mirror = (scene->findComponent<MirrorComponent>(entity) != NULL);

    if (attributes.texCoord1 && hasPBRTextures){
        sh.hasTexture1 = true;
    }
    // second UV set: only when both UV attributes and PBR textures are present
    // (never for terrain, which generates its UVs in the shader)
    if (attributes.texCoord1 && attributes.texCoord2 && hasPBRTextures){
        sh.hasTexture2 = true;
    }
    if (terrain && (!terrain->blendMaps.empty() || hasPBRTextures)){
        sh.hasTexture1 = true;
    }
    // Painted layers that bring their own surface need the wider terrain path; a
    // terrain of plain color layers keeps the cheaper one it always had.
    sh.terrainSurface = terrain && hasTerrainSurfaceLayers(*terrain);
    sh.terrainIndex = sh.terrainSurface && hasTerrainMaterialIndex(*terrain);
    sh.useIBL = (shading.ibl || shading.reflectionProbes) && mesh.receiveIBL;
    if ((shading.lights || sh.useIBL) && mesh.receiveLights){
        sh.punctual = shading.lights;
        sh.ibl = sh.useIBL;

        // a mesh without normals gets flat ones from the shader
        sh.hasNormal = attributes.normal;
        if (sh.hasNormal && attributes.tangent){
            sh.hasTangent = true;
        }
        if (attributes.normalMap){
            sh.hasNormalMap = true;
        }
        if (shading.shadows && mesh.receiveShadows){
            sh.receiveShadows = true;
        }
    }else{
        sh.unlit = true;
    }

    // dedicated 2D light path: composes with MATERIAL_UNLIT (sprites keep the
    // cheap unlit shader; accumulated 2D light multiplies the base color) and
    // with the lit path in mixed scenes (contributions add)
    bool useLight2D = shading.lights2D && mesh.receiveLights;
    sh.light2d = useLight2D;
    sh.shadows2d = useLight2D && shading.shadows2D && mesh.receiveShadows;
    if (useLight2D){
        sh.hasNormal = attributes.normal;
        // the 2D lighting reads tangents only for a normal map
        if (sh.hasNormal && attributes.tangent && attributes.normalMap){
            sh.hasTangent = true;
        }
        if (attributes.normalMap){
            sh.hasNormalMap = true;
        }
    }

    // screen-space AO modulates ambient/indirect light on lit submeshes.
    sh.gtao = scene->isGTAOEnabled() && !sh.unlit && (sh.punctual || sh.ibl);
    sh.alphaMask = material.alphaMode == MaterialAlphaMode::MASK;
    sh.alphaOpaque = material.alphaMode == MaterialAlphaMode::ALPHA_OPAQUE;
    // AUTO + textureShadow preserves the legacy opt-in for editor-created
    // materials; explicit glTF modes derive the depth behavior from alphaMode.
    sh.depthAlphaMask = usesAlphaMask(material, submesh.textureShadow);
    sh.depthTexture = sh.depthAlphaMask && attributes.texCoord1 && hasTexture(material.baseColorTexture);

    // Opted in per field, not per band, so emptying the band (editor preview) neither
    // rebuilds the shader nor drops the variant from an export.
    sh.instanceFade = instmesh && instmesh->distanceFade;
    // the material's shader, else the scene's; a terrain takes only its own
    sh.materialShader = material.shader.empty() && !terrain ? scene->getDefaultCustomShader(ShaderType::MESH) : material.shader;
    sh.shaderFileId = ShaderPool::registerCustomShader(sh.materialShader);
    // what its hooks can read of the mesh, the same in every pass
    const bool hooks = !sh.materialShader.empty();
    sh.hookUV1 = hooks && attributes.texCoord1;
    sh.hookNormals = hooks && attributes.normal;
    sh.hookColor3 = hooks && attributes.vertexColor3;
    sh.hookColor4 = hooks && attributes.vertexColor4;
    sh.hookUV2 = hooks && attributes.texCoord2;
    sh.hookTangents = sh.hookNormals && attributes.tangent;
    sh.properties = ShaderPool::getMeshProperties(
                    sh.unlit, sh.hasTexture1, sh.hasTexture2, sh.punctual,
                    sh.receiveShadows, sh.hasNormal, sh.hasNormalMap,
                    sh.hasTangent, attributes.vertexColor3, attributes.vertexColor4, submesh.hasTextureRect,
                    shading.fog, attributes.skinning, attributes.morphTarget, attributes.morphNormal, attributes.morphTangent,
                    (terrain)?true:false, (instmesh)?true:false, sh.ibl, sh.mirror, sh.gtao, sh.light2d, sh.shadows2d,
                    sh.alphaMask, sh.alphaOpaque, sh.instanceFade, sh.terrainSurface, sh.hookUV1 && !sh.hasTexture1, sh.hookNormals && !sh.hasNormal,
                    sh.hookUV2 && !sh.hasTexture2, sh.terrainIndex);
    // 'Fsk': the fog takes the sky's color, from a map the sky's own lighting would bring
    if (shading.fog && shading.fogSky && !sh.ibl){
        sh.properties |= 1u << 5;
    }
    // 'Dlo': without the point/spot paths
    if (sh.punctual && shading.onlyDirectionalLights){
        sh.properties |= 1u << 28;
    }else if (sh.punctual && !sh.shaderFileId && scene->isClusteredLighting()){
        sh.properties |= 1ull << 33;
    }

    // the depth shader feeds shadow maps (casters) and the depth pre-pass
    sh.depthPass = (shading.shadows && mesh.castShadows) || scene->isGTAOEnabled() || scene->isDepthPrepassEnabled() || shading.waterDepth;
    sh.depthProperties = ShaderPool::getDepthMeshProperties(
        sh.depthTexture, attributes.skinning, attributes.morphTarget,
        attributes.morphNormal, attributes.morphTangent, (terrain)?true:false, (instmesh)?true:false,
        sh.depthAlphaMask, sh.instanceFade, sh.hookUV1, sh.hookNormals, sh.hookColor3, sh.hookColor4, sh.hookUV2, sh.hookTangents,
        sh.depthTexture && submesh.hasTextureRect && !terrain);

    // the G-buffer shader feeds the SSR geometry pass (MRT: packed depth + view-space
    // normal/roughness/metallic). Built only when SSR is enabled (it needs normals).
    sh.gbuffer = scene->isSSREnabled();
    bool gbufferHasBaseColorTex = hasTexture(material.baseColorTexture);
    bool gbufferHasMRTex = hasTexture(material.metallicRoughnessTexture);
    // the color pass's baked occlusion, on the same UV set
    bool gbufferHasOcclusionTex = !terrain && sh.hasTexture1 && hasTexture(material.occlusionTexture);
    bool gbufferOcclusionUV2 = sh.hasTexture2 && material.occlusionTexCoord == 1;
    sh.gbufferProperties = ShaderPool::getGBufferMeshProperties(
        gbufferHasBaseColorTex, attributes.normal, attributes.skinning,
        attributes.morphTarget, attributes.morphNormal, attributes.morphTangent,
        (terrain)?true:false, (instmesh)?true:false, gbufferHasMRTex, sh.terrainSurface && attributes.normal,
        gbufferHasOcclusionTex, gbufferOcclusionUV2, sh.hookUV1, sh.hookColor3, sh.hookColor4, sh.hookUV2, sh.hookTangents,
        (gbufferHasBaseColorTex || gbufferHasMRTex || gbufferHasOcclusionTex) && submesh.hasTextureRect && !terrain,
        sh.terrainIndex && attributes.normal);

    return sh;
}

bool RenderSystem::loadMesh(Entity entity, MeshComponent& mesh, uint16_t pipelines, InstancedMeshComponent* instmesh, TerrainComponent* terrain){

    if (!Engine::isViewLoaded()) 
        return false;

    // Mesh::load can reload a settled sprite or replace joint attributes.
    unsettleSprite(entity);
    skinCaches.erase(entity);

    if (terrain && !terrain->heightMapLoaded)
        return false;

    if (terrain && instmesh){
        Log::warn("Terrain cannot be an InstancedMesh");
    }

    // Recomputed from every current submesh below. This also clears a stale
    // transparent flag when a model is reloaded with OPAQUE/MASK materials.
    bool transparent = false;

    std::map<std::string, Buffer*> buffers;
    std::map<std::string, BufferRender*> bufferNameToRender;
    bool allBuffersEmpty = true;

    if (mesh.buffer.getSize() > 0){
        buffers["vertices"] = &mesh.buffer;
        allBuffersEmpty = false;
        if (mesh.buffer.getUsage() != BufferUsage::IMMUTABLE){
            mesh.needUpdateBuffer = true;
        }
    }
    if (mesh.indices.getSize() > 0){
        buffers["indices"] = &mesh.indices;
        allBuffersEmpty = false;
        if (mesh.indices.getUsage() != BufferUsage::IMMUTABLE){
            mesh.needUpdateBuffer = true;
        }
    }
    for (int i = 0; i < mesh.numExternalBuffers; i++){
        buffers[mesh.eBuffers[i].getName()] = &mesh.eBuffers[i];
        allBuffersEmpty = false;
        if (mesh.eBuffers[i].getUsage() != BufferUsage::IMMUTABLE){
            mesh.needUpdateBuffer = true;
        }
    }

    if (mesh.vertexCount == 0){
        mesh.vertexCount = mesh.buffer.getCount();
    }

    if (allBuffersEmpty) {
        // Multi-node glTF models use their root entity only as a hierarchy
        // container; renderable geometry lives in child MeshComponents. Treat
        // that empty root as successfully loaded so one-time preview scenes can
        // complete instead of waiting forever in RenderSystem::isAllLoaded().
        ModelComponent* model = scene->findComponent<ModelComponent>(entity);
        if (model && !model->meshNodesMapping.empty() && mesh.numSubmeshes == 0) {
            mesh.needReload = false;
            mesh.needUpdateAABB = true;
            mesh.loadCalled = true;
            SystemRender::addQueueCommand(&changeLoaded, new check_load_t{scene, entity});
            return true;
        }
        return false;
    }

    std::map<std::string, unsigned int> bufferStride;

    std::vector<BufferRender*> buffersCreatedThisLoad;
    for (auto const& buf : buffers){
        BufferRender* bufferRender = buf.second->getRender();

        // A GPU buffer keeps for life the usage it was created with, so a generator
        // that turns its buffer dynamic after the mesh was first loaded from
        // serialized data (a tilemap rebuilding its indices) needs the buffer
        // recreated — updating an immutable one is rejected by the backend.
        // Or its data changed while the mesh waited for its textures.
        if (bufferRender->isCreated() && (bufferRender->getCreatedUsage() != buf.second->getUsage() || bufferRender->getCreatedSize() != buf.second->getSize())) {
            bufferRender->destroyBuffer();
        }

        if (!bufferRender->isCreated()) {
            if (!bufferRender->createBuffer(buf.second->getSize(), buf.second->getData(), buf.second->getType(), buf.second->getUsage())) {
                Log::error("Cannot create GPU buffer '%s' (%zu bytes) for mesh entity %u; resource pool may be exhausted",
                           buf.first.c_str(), buf.second->getSize(), entity);
                for (BufferRender* created : buffersCreatedThisLoad) {
                    created->destroyBuffer();
                }
                return false;
            }
            buffersCreatedThisLoad.push_back(bufferRender);
        }
        bufferNameToRender[buf.first] = bufferRender;
        bufferStride[buf.first] = buf.second->getStride();
    }

    if (instmesh){
        // Now buffer size is zero than it needed to be calculated
        size_t bufferSize = instmesh->maxInstances * instmesh->buffer.getStride();
        instmesh->buffer.getRender()->createBuffer(bufferSize, instmesh->buffer.getData(), instmesh->buffer.getType(), instmesh->buffer.getUsage());

        instmesh->needUpdateBuffer = true;
    }

    if (terrain){
        for (int v = 0; v < MAX_TERRAIN_VIEWS; v++){
            for (int s = 0; s < 2; s++){
                size_t bufferSize = terrain->nodes.size() * terrain->views[v].nodesbuffer[s].getStride();
                terrain->views[v].nodesbuffer[s].getRender()->createBuffer(bufferSize, terrain->views[v].nodesbuffer[s].getData(), terrain->views[v].nodesbuffer[s].getType(), terrain->views[v].nodesbuffer[s].getUsage());
            }
        }

        // using same material in both terrain submeshes
        mesh.submeshes[1].material = mesh.submeshes[0].material;
    }

    // sprites, tilemaps and polygons draw images with transparent borders
    Signature signature = scene->getSignature(entity);
    if (signature.test(scene->getComponentId<SpriteComponent>()) || signature.test(scene->getComponentId<TilemapComponent>()) || signature.test(scene->getComponentId<MeshPolygonComponent>())){
        for (int i = 0; i < mesh.numSubmeshes; i++){
            mesh.submeshes[i].material.baseColorTexture.setAlphaBorderAuto(true);
        }
    }

    SkinComponent* skin = findComponent<SkinComponent>(scene, entity, signature);
    const SceneShading shading = getSceneShading();

    for (int i = 0; i < mesh.numSubmeshes; i++){

        ObjectRender& render = mesh.submeshes[i].render;

        render.beginLoad(mesh.submeshes[i].primitiveType);

        // from the current buffers: a model reload can replace and reorder submeshes
        const SubmeshAttributes attributes = getSubmeshAttributes(mesh, i, skin != nullptr);
        mesh.submeshes[i].hasTexCoord1 = attributes.texCoord1;
        mesh.submeshes[i].hasTexCoord2 = attributes.texCoord2;
        mesh.submeshes[i].hasNormal = attributes.normal;
        mesh.submeshes[i].hasNormalMap = attributes.normalMap;
        mesh.submeshes[i].hasTangent = attributes.tangent;
        mesh.submeshes[i].hasVertexColor3 = attributes.vertexColor3;
        mesh.submeshes[i].hasVertexColor4 = attributes.vertexColor4;
        mesh.submeshes[i].hasSkinning = attributes.skinning;
        mesh.submeshes[i].cachedSkinVertices = 0;
        mesh.submeshes[i].hasMorphTarget = attributes.morphTarget;
        mesh.submeshes[i].hasMorphNormal = attributes.morphNormal;
        mesh.submeshes[i].hasMorphTangent = attributes.morphTangent;

        const SubmeshShading sh = getSubmeshShading(entity, mesh, i, attributes, shading, instmesh, terrain);
        // remember whether this submesh's lit shader applies IBL specular, so the SSR
        // G-buffer can flag those pixels for the energy-conserving composite
        mesh.submeshes[i].hasIBL = sh.ibl;
        const std::string& ownShader = mesh.submeshes[i].material.shader;
        const std::string& materialShader = sh.materialShader;
        const uint16_t shaderFileId = sh.shaderFileId;
        mesh.submeshes[i].shaderProperties = sh.properties;
        // An async loader cannot query device features. The clustered
        // shader still renders the standard light slots with a zero count.
        if ((sh.properties & (1ull << 33)) && !Engine::isAsyncThread() &&
            !TextureRender::supportsStorageImage(ColorFormat::RGBA)){
            mesh.submeshes[i].shaderProperties &= ~(1ull << 33);
        }
        mesh.submeshes[i].colorShaderType = froxelReady && hasFog ? ShaderType::VOLUME_MESH : ShaderType::MESH;
        const ShaderUniformValues* inheritedUniforms = scene->getInheritedShaderUniforms(ShaderType::MESH, ownShader);
        // failures already logged, as a load that waits runs again each frame
        const bool sameFile = mesh.submeshes[i].shaderFileId == shaderFileId;
        const bool colorFailed = sameFile && mesh.submeshes[i].customShaderId == 0;
        const bool depthFailed = sameFile && mesh.submeshes[i].depthShader && mesh.submeshes[i].customDepthShaderId == 0;
        mesh.submeshes[i].shaderFileId = shaderFileId;
        mesh.submeshes[i].customShaderId = shaderFileId;
        mesh.submeshes[i].shader = requestShader(mesh.submeshes[i].colorShaderType, mesh.submeshes[i].shaderProperties, mesh.submeshes[i].customShaderId, entity);
        // the depth shader feeds shadow maps (casters) and the depth pre-pass
        // (SSR uses its own G-buffer shader, built below)
        const bool needPrepass = scene->isDepthPrepassEnabled();
        if (sh.depthPass){
            mesh.submeshes[i].depthShaderProperties = sh.depthProperties;
            mesh.submeshes[i].customDepthShaderId = shaderFileId;
            mesh.submeshes[i].depthShader = requestShader(ShaderType::DEPTH, mesh.submeshes[i].depthShaderProperties, mesh.submeshes[i].customDepthShaderId, entity);
            if (!mesh.submeshes[i].depthShader->isCreated()){
                // same fallback as the main shader below
                if (mesh.submeshes[i].customDepthShaderId != 0 &&
                    ShaderPool::isShaderBuildFailed(ShaderType::DEPTH, mesh.submeshes[i].depthShaderProperties, mesh.submeshes[i].customDepthShaderId)){
                    if (!depthFailed)
                        Log::error("Shader '%s' failed to compile in the depth pass; rendering '%s' with the built-in shader",
                                   ShaderPool::getCustomShaderName(mesh.submeshes[i].customDepthShaderId).c_str(), scene->getEntityName(entity).c_str());
                    mesh.submeshes[i].customDepthShaderId = 0;
                    mesh.submeshes[i].depthShader = requestShader(ShaderType::DEPTH, mesh.submeshes[i].depthShaderProperties, 0, entity);
                }
                if (!mesh.submeshes[i].depthShader->isCreated())
                    return false;
            }
            // the depth shader's parameters, sharing the mesh values
            ShaderData& depthShaderData = mesh.submeshes[i].depthShader.get()->shaderData;
            mesh.submeshes[i].depthParamsVS.resolve(depthShaderData, "u_vs_params", ShaderStageType::VERTEX);
            mesh.submeshes[i].depthParamsFS.resolve(depthShaderData, "u_fs_params", ShaderStageType::FRAGMENT);
            mesh.submeshes[i].depthParamsVS.writeObject(mesh.submeshes[i].material.shaderUniforms, inheritedUniforms);
            mesh.submeshes[i].depthParamsFS.writeObject(mesh.submeshes[i].material.shaderUniforms, inheritedUniforms);
        }else if (mesh.submeshes[i].depthShader){
            // a reload keeps the handle; release it with the key it was taken with
            mesh.submeshes[i].depthShader.reset();
            ShaderPool::remove(ShaderType::DEPTH, mesh.submeshes[i].depthShaderProperties, mesh.submeshes[i].customDepthShaderId);
            mesh.submeshes[i].customDepthShaderId = 0;
        }
        // the G-buffer shader feeds the SSR geometry pass (MRT: packed depth + view-space
        // normal/roughness/metallic). Built only when SSR is enabled (it needs normals).
        if (sh.gbuffer){
            mesh.submeshes[i].gbufferShaderProperties = sh.gbufferProperties;
            mesh.submeshes[i].customGBufferShaderId = shaderFileId;
            mesh.submeshes[i].gbufferShader = requestShader(ShaderType::GBUFFER, mesh.submeshes[i].gbufferShaderProperties, mesh.submeshes[i].customGBufferShaderId, entity);
            if (!mesh.submeshes[i].gbufferShader->isCreated()){
                // the color pass reports the failure
                if (mesh.submeshes[i].customGBufferShaderId != 0 &&
                    ShaderPool::isShaderBuildFailed(ShaderType::GBUFFER, mesh.submeshes[i].gbufferShaderProperties, mesh.submeshes[i].customGBufferShaderId)){
                    mesh.submeshes[i].customGBufferShaderId = 0;
                    mesh.submeshes[i].gbufferShader = requestShader(ShaderType::GBUFFER, mesh.submeshes[i].gbufferShaderProperties, 0, entity);
                }
                if (!mesh.submeshes[i].gbufferShader->isCreated())
                    return false;
            }
        }
        if (!mesh.submeshes[i].shader->isCreated()){
            // A shader file that failed to compile falls back to the built-in shader so
            // the object stays visible and the mesh finishes loading (otherwise needReload
            // stays set and we retry forever). It is retried after its source changes
            // (invalidateCustomShaders clears the failure and re-flags needReload).
            if (mesh.submeshes[i].customShaderId != 0 &&
                ShaderPool::isShaderBuildFailed(mesh.submeshes[i].colorShaderType, mesh.submeshes[i].shaderProperties, mesh.submeshes[i].customShaderId)){
                if (!colorFailed)
                    Log::error("Custom shader '%s' failed to compile; rendering '%s' with the built-in shader",
                               ShaderPool::getCustomShaderName(mesh.submeshes[i].customShaderId).c_str(), scene->getEntityName(entity).c_str());
                mesh.submeshes[i].customShaderId = 0;
                mesh.submeshes[i].shader = requestShader(mesh.submeshes[i].colorShaderType, mesh.submeshes[i].shaderProperties, 0, entity);
            }
            if (!mesh.submeshes[i].shader->isCreated())
                return false;
        }
        render.setShader(mesh.submeshes[i].shader.get());
        ShaderData& shaderData = mesh.submeshes[i].shader.get()->shaderData;
        mesh.submeshes[i].slotSceneColor = (shaderData.flags & ShaderFlag_SceneColor) ? shaderData.getTextureIndexByName("u_sceneColorTexture") : std::make_pair(-1, -1);
        mesh.submeshes[i].slotSceneDepth = (shaderData.flags & ShaderFlag_SceneDepth) ? shaderData.getTextureIndexByName("u_depthTexture") : std::make_pair(-1, -1);

        mesh.submeshes[i].slotVSParams = shaderData.getUniformBlockIndex(UniformBlockType::PBR_VS_PARAMS);
        mesh.submeshes[i].slotFSParams = shaderData.getUniformBlockIndex(UniformBlockType::PBR_FS_PARAMS);
        if (sh.hasTexture2){
            mesh.submeshes[i].slotFSTexCoordSets = shaderData.getUniformBlockIndex(UniformBlockType::PBR_FS_TEXCOORDSETS);
        }
        if (sh.instanceFade){
            mesh.submeshes[i].slotVSFade = shaderData.getUniformBlockIndex(UniformBlockType::PBR_VS_FADE);
        }
        // the fragment stage keeps them in the material block, having no block to spare
        mesh.submeshes[i].paramsVS.resolve(shaderData, "u_vs_params", ShaderStageType::VERTEX);
        mesh.submeshes[i].paramsFS.resolve(shaderData, "u_fs_pbrParams", ShaderStageType::FRAGMENT);
        mesh.submeshes[i].paramsVS.writeObject(mesh.submeshes[i].material.shaderUniforms, inheritedUniforms);
        mesh.submeshes[i].paramsFS.writeObject(mesh.submeshes[i].material.shaderUniforms, inheritedUniforms);
        mesh.submeshes[i].slotFSFog = hasFog ? shaderData.getUniformBlockIndex(UniformBlockType::FS_FOG) : -1;
        mesh.submeshes[i].slotFSVolume = hasFog ? shaderData.getUniformBlockIndexByName("u_fs_volume") : -1;
        // Each sprite run owns its bindings, even when it reuses the previous run's uniforms.
        if (mesh.submeshes[i].slotFSVolume >= 0){
            render.addTexture(shaderData.getTextureIndexByName("u_fogVolume"), ShaderStageType::FRAGMENT, &froxelTexture);
        }
        if (sh.mirror){
            mesh.submeshes[i].slotFSMirror = shaderData.getUniformBlockIndex(UniformBlockType::FS_MIRROR);
        }
        if ((hasLights || sh.useIBL) && mesh.receiveLights){
            mesh.submeshes[i].slotFSLighting = shaderData.getUniformBlockIndex(UniformBlockType::FS_LIGHTING);
            mesh.submeshes[i].slotFSClusters = shaderData.getUniformBlockIndexByName("u_fs_clusters");
            if (mesh.submeshes[i].slotFSClusters >= 0){
                mesh.submeshes[i].clusterTextureSlot = shaderData.getTextureIndexByName("u_clusterMask");
                mesh.submeshes[i].clusterDataSlot = shaderData.getTextureIndexByName("u_clusterData");
            }
            if (sh.ibl){
                mesh.submeshes[i].slotFSReflectionProbe = shaderData.getUniformBlockIndex(UniformBlockType::FS_REFLECTION_PROBE);
            }
            if (sh.receiveShadows){
                mesh.submeshes[i].slotFSShadows = shaderData.getUniformBlockIndex(UniformBlockType::FS_SHADOWS);
                shaderData.getUniformBlockMembers("u_fs_shadows", mesh.submeshes[i].sizeFSShadows);
            }
        }
        if (sh.light2d){
            mesh.submeshes[i].slotFSLighting2D = shaderData.getUniformBlockIndex(UniformBlockType::FS_LIGHTING2D);
        }
        if (mesh.submeshes[i].hasTextureRect){
            mesh.submeshes[i].slotVSSprite = shaderData.getUniformBlockIndex(UniformBlockType::SPRITE_VS_PARAMS);
        }
        if (mesh.submeshes[i].hasSkinning){
            mesh.submeshes[i].slotVSSkinning = shaderData.getUniformBlockIndex(UniformBlockType::VS_SKINNING);
            if (!bindSkinningResource(render, shaderData, *skin))
                return false;
        }
        if (mesh.submeshes[i].hasMorphTarget){
            mesh.submeshes[i].slotVSMorphTarget = shaderData.getUniformBlockIndex(UniformBlockType::VS_MORPHTARGET);
        }
        if (!loadMaterialTextures(mesh.submeshes[i].material, shaderData, mesh.submeshes[i].render, mesh.receiveLights, terrain != NULL)){
            return false;
        }
        loadShadowTextures(shaderData, mesh.submeshes[i].render, mesh.receiveLights, sh.receiveShadows);
        loadShadow2DTexture(shaderData, mesh.submeshes[i].render, sh.shadows2d);

        if (sh.ibl){
            addSkyEnvironment(render, shaderData);
            render.addTexture(shaderData.getTextureIndex(TextureShaderType::REFLECTIONPROBE), ShaderStageType::FRAGMENT, &emptyCubeBlack);
        }else if (shading.fogSky){
            // the fog reads the sky's prefiltered map
            addSkyEnvironment(render, shaderData);
        }

        if (terrain){
            mesh.submeshes[i].slotVSTerrain = shaderData.getUniformBlockIndex(UniformBlockType::TERRAIN_VS_PARAMS);
            if (sh.terrainSurface){
                mesh.submeshes[i].slotFSTerrainLayers = shaderData.getUniformBlockIndex(UniformBlockType::FS_TERRAIN_LAYERS);
            }

            if (!loadTerrainTextures(entity, *terrain, mesh.submeshes[i].render, shaderData)){
                return false;
            }

            terrain->needUpdateTexture = false;

            // bind view 0 as the load-time default; per-view buffers (same layout) are
            // swapped in at draw via ObjectRender::replaceVertexBuffer
            for (auto const &attr : terrain->views[0].nodesbuffer[i].getAttributes()) {
                render.addAttribute(shaderData.getAttrIndex(attr.first), terrain->views[0].nodesbuffer[i].getRender(), attr.second.getElements(), attr.second.getDataType(), terrain->views[0].nodesbuffer[i].getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
            }
        }

        mesh.submeshes[i].needUpdateTexture = false;
        mesh.submeshes[i].needUpdateDepthTexture = false;
        mesh.submeshes[i].needUpdateGBufferTexture = false;
        mesh.submeshes[i].hideUntilTexture = false;

        const bool alphaBlend = usesAlphaBlend(mesh.submeshes[i].material);
        mesh.submeshes[i].alphaBlend = alphaBlend;
        if (alphaBlend){
            transparent = true;
        }
    
        unsigned int indexCount = 0;
        // an indexed submesh draws indexCount elements even when that count is zero;
        // only a submesh without any index data falls back to the whole vertex buffer
        bool indexed = false;

        for (auto const& buf : buffers){
            if (buf.second->isRenderAttributes()) {
                if (buf.second->getType() == BufferType::INDEX_BUFFER){
                    indexed = true;
                    indexCount = buf.second->getCount();
                    Attribute indexattr = buf.second->getAttributes()[AttributeType::INDEX];
                    render.setIndex(buf.second->getRender(), indexattr.getDataType(), indexattr.getOffset());
                }else{
                    for (auto const &attr : buf.second->getAttributes()) {
                        render.addAttribute(shaderData.getAttrIndex(attr.first), buf.second->getRender(), attr.second.getElements(), attr.second.getDataType(), buf.second->getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                    }
                }
            }
        }

        for (auto const& attr : mesh.submeshes[i].attributes){
            if (bufferNameToRender.count(attr.second.getBufferName())){
                if (attr.first == AttributeType::INDEX){
                    indexed = true;
                    indexCount = attr.second.getCount();
                    render.setIndex(bufferNameToRender[attr.second.getBufferName()], attr.second.getDataType(), attr.second.getOffset());
                }else{
                    render.addAttribute(shaderData.getAttrIndex(attr.first), bufferNameToRender[attr.second.getBufferName()], attr.second.getElements(), attr.second.getDataType(), bufferStride[attr.second.getBufferName()], attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                }
            }else{
                Log::error("Cannot load submesh attribute from buffer name: %s", attr.second.getBufferName().c_str());
            }
        }

        if (instmesh){
            for (auto const &attr : instmesh->buffer.getAttributes()) {
                render.addAttribute(shaderData.getAttrIndex(attr.first), instmesh->buffer.getRender(), attr.second.getElements(), attr.second.getDataType(), instmesh->buffer.getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
            }
        }

        if (indexed){
            // An empty indexed submesh (a tilemap rect with no tile placed on it)
            // must draw nothing: falling back to the mesh vertex count would read
            // indices belonging to the other submeshes, and past the index buffer.
            mesh.submeshes[i].vertexCount = indexCount;
        }else{
            mesh.submeshes[i].vertexCount = mesh.vertexCount;
        }

        bool faceCulling = disableFaceCulling ? false : mesh.submeshes[i].faceCulling;
        if (!render.endLoad(pipelines, faceCulling, !alphaBlend,
                            mesh.cullingMode, mesh.windingOrder)){
            return false;
        }

        //----------Start depth shader---------------
        if (sh.depthPass){
            ObjectRender& depthRender = mesh.submeshes[i].depthRender;

            depthRender.beginLoad(mesh.submeshes[i].primitiveType);

            depthRender.setShader(mesh.submeshes[i].depthShader.get());
            ShaderData& depthShaderData = mesh.submeshes[i].depthShader.get()->shaderData;

            mesh.submeshes[i].slotVSDepthParams = depthShaderData.getUniformBlockIndex(UniformBlockType::DEPTH_VS_PARAMS);
            depthShaderData.getUniformBlockMembers("u_vs_depthParams", mesh.submeshes[i].sizeVSDepthParams);
            if (sh.depthAlphaMask){
                mesh.submeshes[i].slotFSDepthMaterial = depthShaderData.getUniformBlockIndex(UniformBlockType::DEPTH_FS_MATERIAL);
                depthShaderData.getUniformBlockMembers("u_fs_depthMaterial", mesh.submeshes[i].sizeFSDepthMaterial);
            }
            if (sh.instanceFade){
                mesh.submeshes[i].slotVSDepthFade = depthShaderData.getUniformBlockIndex(UniformBlockType::PBR_VS_FADE);
            }
            mesh.submeshes[i].slotVSDepthSprite = depthShaderData.getUniformBlockIndex(UniformBlockType::SPRITE_VS_PARAMS);

            if (mesh.submeshes[i].hasSkinning){
                mesh.submeshes[i].slotVSDepthSkinning = depthShaderData.getUniformBlockIndex(UniformBlockType::DEPTH_VS_SKINNING);
                if (!bindSkinningResource(depthRender, depthShaderData, *skin))
                    return false;
            }
            if (mesh.submeshes[i].hasMorphTarget){
                mesh.submeshes[i].slotVSDepthMorphTarget = depthShaderData.getUniformBlockIndex(UniformBlockType::DEPTH_VS_MORPHTARGET);
            }

            if (sh.depthTexture){
                if (!loadDepthTexture(mesh.submeshes[i].material, depthShaderData, depthRender, terrain != NULL)){
                    return false;
                }
            }
            if (!loadShaderTextures(mesh.submeshes[i].material.shaderTextures, depthShaderData, depthRender)){
                return false;
            }

            if (terrain){
                mesh.submeshes[i].slotVSDepthTerrain = depthShaderData.getUniformBlockIndex(UniformBlockType::DEPTH_TERRAIN_VS_PARAMS);

                if (!loadTerrainHeightTexture(*terrain, depthRender, depthShaderData)){
                    return false;
                }

                // shadow depth pass always renders the main camera's selection (view 0)
                for (auto const &attr : terrain->views[0].nodesbuffer[i].getAttributes()) {
                    depthRender.addAttribute(depthShaderData.getAttrIndex(attr.first), terrain->views[0].nodesbuffer[i].getRender(), attr.second.getElements(), attr.second.getDataType(), terrain->views[0].nodesbuffer[i].getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                }
            }

            for (auto const& buf : buffers){
                if (buf.second->isRenderAttributes()) {

                    if (buf.second->getType() == BufferType::INDEX_BUFFER){
                        indexCount = buf.second->getCount();
                        Attribute indexattr = buf.second->getAttributes()[AttributeType::INDEX];
                        depthRender.setIndex(buf.second->getRender(), indexattr.getDataType(), indexattr.getOffset());
                    }else{
                        for (auto const &attr : buf.second->getAttributes()){
                            // optional attributes only for shaders that read them
                            if (attr.first == AttributeType::POSITION || attr.first == AttributeType::TEXCOORD1 || attr.first == AttributeType::NORMAL ||
                                    attr.first == AttributeType::TEXCOORD2 || attr.first == AttributeType::TANGENT || attr.first == AttributeType::COLOR){
                                depthRender.addAttribute(depthShaderData.getAttrIndex(attr.first), buf.second->getRender(), attr.second.getElements(), attr.second.getDataType(), buf.second->getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                            }
                            if (mesh.submeshes[i].hasSkinning){
                                if (attr.first == AttributeType::BONEIDS || attr.first == AttributeType::BONEWEIGHTS){
                                    depthRender.addAttribute(depthShaderData.getAttrIndex(attr.first), buf.second->getRender(), attr.second.getElements(), attr.second.getDataType(), buf.second->getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                                }
                            }
                            if (mesh.submeshes[i].hasMorphTarget){
                                if (attr.first == AttributeType::MORPHTARGET0 || attr.first == AttributeType::MORPHTARGET1 ||
                                    attr.first == AttributeType::MORPHTARGET2 || attr.first == AttributeType::MORPHTARGET3 ||
                                    attr.first == AttributeType::MORPHTARGET4 || attr.first == AttributeType::MORPHTARGET5 ||
                                    attr.first == AttributeType::MORPHTARGET6 || attr.first == AttributeType::MORPHTARGET7 ||
                                    attr.first == AttributeType::MORPHNORMAL0 || attr.first == AttributeType::MORPHNORMAL1 ||
                                    attr.first == AttributeType::MORPHNORMAL2 || attr.first == AttributeType::MORPHNORMAL3 ||
                                    attr.first == AttributeType::MORPHTANGENT0 || attr.first == AttributeType::MORPHTANGENT1){
                                    depthRender.addAttribute(depthShaderData.getAttrIndex(attr.first), buf.second->getRender(), attr.second.getElements(), attr.second.getDataType(), buf.second->getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                                }
                            }
                        }
                    }
                }
            }

            for (auto const& attr : mesh.submeshes[i].attributes){
                if (bufferNameToRender.count(attr.second.getBufferName())){
                    if (attr.first == AttributeType::INDEX){
                        depthRender.setIndex(bufferNameToRender[attr.second.getBufferName()], attr.second.getDataType(), attr.second.getOffset());
                    }else if (attr.first == AttributeType::POSITION || attr.first == AttributeType::TEXCOORD1 || attr.first == AttributeType::NORMAL ||
                            attr.first == AttributeType::TEXCOORD2 || attr.first == AttributeType::TANGENT || attr.first == AttributeType::COLOR){
                        depthRender.addAttribute(depthShaderData.getAttrIndex(attr.first), bufferNameToRender[attr.second.getBufferName()], attr.second.getElements(), attr.second.getDataType(), bufferStride[attr.second.getBufferName()], attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                    }
                    if (mesh.submeshes[i].hasSkinning){
                        if (attr.first == AttributeType::BONEIDS || attr.first == AttributeType::BONEWEIGHTS){
                            depthRender.addAttribute(depthShaderData.getAttrIndex(attr.first), bufferNameToRender[attr.second.getBufferName()], attr.second.getElements(), attr.second.getDataType(), bufferStride[attr.second.getBufferName()], attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                        }
                    }
                    if (mesh.submeshes[i].hasMorphTarget){
                        if (attr.first == AttributeType::MORPHTARGET0 || attr.first == AttributeType::MORPHTARGET1 ||
                            attr.first == AttributeType::MORPHTARGET2 || attr.first == AttributeType::MORPHTARGET3 ||
                            attr.first == AttributeType::MORPHTARGET4 || attr.first == AttributeType::MORPHTARGET5 ||
                            attr.first == AttributeType::MORPHTARGET6 || attr.first == AttributeType::MORPHTARGET7 ||
                            attr.first == AttributeType::MORPHNORMAL0 || attr.first == AttributeType::MORPHNORMAL1 ||
                            attr.first == AttributeType::MORPHNORMAL2 || attr.first == AttributeType::MORPHNORMAL3 ||
                            attr.first == AttributeType::MORPHTANGENT0 || attr.first == AttributeType::MORPHTANGENT1){
                            depthRender.addAttribute(depthShaderData.getAttrIndex(attr.first), bufferNameToRender[attr.second.getBufferName()], attr.second.getElements(), attr.second.getDataType(), bufferStride[attr.second.getBufferName()], attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                        }
                    }
                }else{
                    Log::error("Cannot load (depth) submesh attribute from buffer name: %s", attr.second.getBufferName().c_str());
                }
            }

            if (instmesh){
                for (auto const &attr : instmesh->buffer.getAttributes()) {
                    depthRender.addAttribute(depthShaderData.getAttrIndex(attr.first), instmesh->buffer.getRender(), attr.second.getElements(), attr.second.getDataType(), instmesh->buffer.getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                }
            }

            CullingMode depthCullingMode = mesh.cullingMode;
            bool depthFaceCulling = (mesh.submeshes[i].textureShadow)? false : mesh.submeshes[i].faceCulling;

            uint16_t depthPipelines = PIP_DEPTH | PIP_SHADOW_DEPTH;
            if (needPrepass){
                if (pipelines & PIP_DEFAULT) depthPipelines |= PIP_ZPREPASS;
                if (pipelines & PIP_RTT) depthPipelines |= PIP_ZPREPASS_RTT;
            }
            // the prepass writes the depth the color pass will test, so it culls like it
            if (!depthRender.endLoad(depthPipelines, depthFaceCulling, true, depthCullingMode, mesh.windingOrder, faceCulling)){
                return false;
            }
        }
        //----------End depth shader---------------

        //----------Start G-buffer shader---------------
        if (scene->isSSREnabled()){
            ObjectRender& gbufferRender = mesh.submeshes[i].gbufferRender;

            gbufferRender.beginLoad(mesh.submeshes[i].primitiveType);

            gbufferRender.setShader(mesh.submeshes[i].gbufferShader.get());
            ShaderData& gbufferShaderData = mesh.submeshes[i].gbufferShader.get()->shaderData;

            mesh.submeshes[i].slotVSGBufferParams = gbufferShaderData.getUniformBlockIndex(UniformBlockType::GBUFFER_VS_PARAMS);
            gbufferShaderData.getUniformBlockMembers("u_vs_gbufferParams", mesh.submeshes[i].sizeVSGBufferParams);
            mesh.submeshes[i].slotFSGBufferMaterial = gbufferShaderData.getUniformBlockIndex(UniformBlockType::GBUFFER_FS_MATERIAL);
            mesh.submeshes[i].slotVSGBufferSprite = gbufferShaderData.getUniformBlockIndex(UniformBlockType::SPRITE_VS_PARAMS);
            mesh.submeshes[i].gbufferParamsVS.resolve(gbufferShaderData, "u_vs_params", ShaderStageType::VERTEX);
            mesh.submeshes[i].gbufferParamsFS.resolve(gbufferShaderData, "u_fs_params", ShaderStageType::FRAGMENT);
            mesh.submeshes[i].gbufferParamsVS.writeObject(mesh.submeshes[i].material.shaderUniforms, inheritedUniforms);
            mesh.submeshes[i].gbufferParamsFS.writeObject(mesh.submeshes[i].material.shaderUniforms, inheritedUniforms);

            if (mesh.submeshes[i].hasSkinning){
                mesh.submeshes[i].slotVSGBufferSkinning = gbufferShaderData.getUniformBlockIndex(UniformBlockType::DEPTH_VS_SKINNING);
                if (!bindSkinningResource(gbufferRender, gbufferShaderData, *skin))
                    return false;
            }
            if (mesh.submeshes[i].hasMorphTarget){
                mesh.submeshes[i].slotVSGBufferMorphTarget = gbufferShaderData.getUniformBlockIndex(UniformBlockType::DEPTH_VS_MORPHTARGET);
            }

            if (!loadGBufferTextures(mesh.submeshes[i].material, gbufferShaderData, gbufferRender, terrain != NULL)){
                return false;
            }
            if (!loadShaderTextures(mesh.submeshes[i].material.shaderTextures, gbufferShaderData, gbufferRender)){
                return false;
            }

            if (terrain){
                mesh.submeshes[i].slotVSGBufferTerrain = gbufferShaderData.getUniformBlockIndex(UniformBlockType::DEPTH_TERRAIN_VS_PARAMS);

                // The painted G-buffer variant samples the layers too, so it binds the
                // same blend maps and detail array the color pass does
                if (sh.terrainSurface && mesh.submeshes[i].hasNormal){
                    mesh.submeshes[i].slotFSGBufferTerrainLayers = gbufferShaderData.getUniformBlockIndex(UniformBlockType::FS_TERRAIN_LAYERS);
                    if (!loadTerrainTextures(entity, *terrain, gbufferRender, gbufferShaderData)){
                        return false;
                    }
                }else if (!loadTerrainHeightTexture(*terrain, gbufferRender, gbufferShaderData)){
                    return false;
                }

                for (auto const &attr : terrain->views[0].nodesbuffer[i].getAttributes()) {
                    gbufferRender.addAttribute(gbufferShaderData.getAttrIndex(attr.first), terrain->views[0].nodesbuffer[i].getRender(), attr.second.getElements(), attr.second.getDataType(), terrain->views[0].nodesbuffer[i].getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                }
            }

            unsigned int gbufferIndexCount = 0;
            for (auto const& buf : buffers){
                if (buf.second->isRenderAttributes()) {
                    if (buf.second->getType() == BufferType::INDEX_BUFFER){
                        gbufferIndexCount = buf.second->getCount();
                        Attribute indexattr = buf.second->getAttributes()[AttributeType::INDEX];
                        gbufferRender.setIndex(buf.second->getRender(), indexattr.getDataType(), indexattr.getOffset());
                    }else{
                        for (auto const &attr : buf.second->getAttributes()){
                            if (attr.first == AttributeType::POSITION || attr.first == AttributeType::TEXCOORD1 || attr.first == AttributeType::NORMAL ||
                                    attr.first == AttributeType::TEXCOORD2 || attr.first == AttributeType::TANGENT || attr.first == AttributeType::COLOR){
                                gbufferRender.addAttribute(gbufferShaderData.getAttrIndex(attr.first), buf.second->getRender(), attr.second.getElements(), attr.second.getDataType(), buf.second->getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                            }
                            if (mesh.submeshes[i].hasSkinning){
                                if (attr.first == AttributeType::BONEIDS || attr.first == AttributeType::BONEWEIGHTS){
                                    gbufferRender.addAttribute(gbufferShaderData.getAttrIndex(attr.first), buf.second->getRender(), attr.second.getElements(), attr.second.getDataType(), buf.second->getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                                }
                            }
                            if (mesh.submeshes[i].hasMorphTarget){
                                if (attr.first == AttributeType::MORPHTARGET0 || attr.first == AttributeType::MORPHTARGET1 ||
                                    attr.first == AttributeType::MORPHTARGET2 || attr.first == AttributeType::MORPHTARGET3 ||
                                    attr.first == AttributeType::MORPHTARGET4 || attr.first == AttributeType::MORPHTARGET5 ||
                                    attr.first == AttributeType::MORPHTARGET6 || attr.first == AttributeType::MORPHTARGET7 ||
                                    attr.first == AttributeType::MORPHNORMAL0 || attr.first == AttributeType::MORPHNORMAL1 ||
                                    attr.first == AttributeType::MORPHNORMAL2 || attr.first == AttributeType::MORPHNORMAL3 ||
                                    attr.first == AttributeType::MORPHTANGENT0 || attr.first == AttributeType::MORPHTANGENT1){
                                    gbufferRender.addAttribute(gbufferShaderData.getAttrIndex(attr.first), buf.second->getRender(), attr.second.getElements(), attr.second.getDataType(), buf.second->getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                                }
                            }
                        }
                    }
                }
            }

            for (auto const& attr : mesh.submeshes[i].attributes){
                if (bufferNameToRender.count(attr.second.getBufferName())){
                    if (attr.first == AttributeType::INDEX){
                        gbufferRender.setIndex(bufferNameToRender[attr.second.getBufferName()], attr.second.getDataType(), attr.second.getOffset());
                    }else if (attr.first == AttributeType::POSITION || attr.first == AttributeType::TEXCOORD1 || attr.first == AttributeType::NORMAL ||
                            attr.first == AttributeType::TEXCOORD2 || attr.first == AttributeType::TANGENT || attr.first == AttributeType::COLOR){
                        gbufferRender.addAttribute(gbufferShaderData.getAttrIndex(attr.first), bufferNameToRender[attr.second.getBufferName()], attr.second.getElements(), attr.second.getDataType(), bufferStride[attr.second.getBufferName()], attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                    }
                    if (mesh.submeshes[i].hasSkinning){
                        if (attr.first == AttributeType::BONEIDS || attr.first == AttributeType::BONEWEIGHTS){
                            gbufferRender.addAttribute(gbufferShaderData.getAttrIndex(attr.first), bufferNameToRender[attr.second.getBufferName()], attr.second.getElements(), attr.second.getDataType(), bufferStride[attr.second.getBufferName()], attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                        }
                    }
                    if (mesh.submeshes[i].hasMorphTarget){
                        if (attr.first == AttributeType::MORPHTARGET0 || attr.first == AttributeType::MORPHTARGET1 ||
                            attr.first == AttributeType::MORPHTARGET2 || attr.first == AttributeType::MORPHTARGET3 ||
                            attr.first == AttributeType::MORPHTARGET4 || attr.first == AttributeType::MORPHTARGET5 ||
                            attr.first == AttributeType::MORPHTARGET6 || attr.first == AttributeType::MORPHTARGET7 ||
                            attr.first == AttributeType::MORPHNORMAL0 || attr.first == AttributeType::MORPHNORMAL1 ||
                            attr.first == AttributeType::MORPHNORMAL2 || attr.first == AttributeType::MORPHNORMAL3 ||
                            attr.first == AttributeType::MORPHTANGENT0 || attr.first == AttributeType::MORPHTANGENT1){
                            gbufferRender.addAttribute(gbufferShaderData.getAttrIndex(attr.first), bufferNameToRender[attr.second.getBufferName()], attr.second.getElements(), attr.second.getDataType(), bufferStride[attr.second.getBufferName()], attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                        }
                    }
                }
            }

            if (instmesh){
                for (auto const &attr : instmesh->buffer.getAttributes()) {
                    gbufferRender.addAttribute(gbufferShaderData.getAttrIndex(attr.first), instmesh->buffer.getRender(), attr.second.getElements(), attr.second.getDataType(), instmesh->buffer.getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
                }
            }

            CullingMode gbufferCullingMode = mesh.cullingMode;
            bool gbufferFaceCulling = (mesh.submeshes[i].textureShadow)? false : mesh.submeshes[i].faceCulling;

            if (!gbufferRender.endLoad(PIP_GBUFFER, gbufferFaceCulling, true, gbufferCullingMode, mesh.windingOrder)){
                return false;
            }
        }
        //----------End G-buffer shader---------------
    }

    // a load still waiting keeps the flag it had
    if (mesh.autoTransparency){
        mesh.transparent = transparent;
    }

    mesh.needReload = false;
    updateShaderValuesKey(mesh);
    mesh.needUpdateShaderUniforms = false;
    mesh.needUpdateAABB = true;
    mesh.loadCalled = true;

    mesh.readsSceneColor = false;
    mesh.readsSceneDepth = false;
    for (int i = 0; i < mesh.numSubmeshes; i++){
        mesh.readsSceneColor = mesh.readsSceneColor || mesh.submeshes[i].slotSceneColor.first != -1;
        mesh.readsSceneDepth = mesh.readsSceneDepth || mesh.submeshes[i].slotSceneDepth.first != -1;
    }
    if (mesh.readsSceneColor) sceneColorReaders.insert(entity); else sceneColorReaders.erase(entity);
    if (mesh.readsSceneDepth) sceneDepthReaders.insert(entity); else sceneDepthReaders.erase(entity);

    // A reload recreates the terrain's per-view CDLOD node buffers empty; force a
    // re-selection next frame (the main-camera cut at view 0 is otherwise only
    // re-run on camera/transform movement), so the terrain doesn't vanish until
    // the camera moves after a settings change such as toggling GTAO.
    if (terrain){
        if (Transform* terrainTransform = scene->findComponent<Transform>(entity)){
            terrainTransform->needUpdate = true;
        }
    }

    updateMeshLods(entity, mesh, true);
    if (instmesh){
        instanceViewsDirty = true;
    }

    SystemRender::addQueueCommand(&changeLoaded, new check_load_t{scene, entity});

    return true;
}

// Levels come from MeshLodPool asynchronously; a load rehashes the geometry so a mesh
// that changed never draws stale levels. A mesh that should not have levels drops them
void RenderSystem::updateMeshLods(Entity entity, MeshComponent& mesh, bool rehash){
    if (!scene->isMeshLodEnabled() || !mesh.lodEnabled || scene->findComponent<TerrainComponent>(entity) || scene->findComponent<TilemapComponent>(entity)){
        releaseMeshLods(mesh);
        return;
    }

    std::map<std::string, Buffer*> buffers;
    if (mesh.buffer.getSize() > 0)
        buffers["vertices"] = &mesh.buffer;
    if (mesh.indices.getSize() > 0)
        buffers["indices"] = &mesh.indices;
    for (int i = 0; i < mesh.numExternalBuffers; i++)
        buffers[mesh.eBuffers[i].getName()] = &mesh.eBuffers[i];

    for (unsigned int i = 0; i < mesh.numSubmeshes; i++){
        Submesh& submesh = mesh.submeshes[i];

        if (!rehash && submesh.lodKey != 0){
            pollMeshLod(mesh, submesh);
            continue;
        }

        LodAttributes attributes;
        if (!findLodAttributes(submesh, buffers, attributes)){
            if (releaseSubmeshLod(submesh))
                updateMeshLodErrors(mesh);
            continue;
        }

        // every simplifier input takes part in the key, and the index type the levels are packed in
        const uint32_t layout[3] = {(uint32_t)attributes.index.attribute->getDataType(), attributes.index.attribute->getCount(), attributes.position.attribute->getCount()};
        uint64_t key = MeshLodPool::hash(0, layout, sizeof(layout));
        key = attributeHash(key, attributes.index);
        key = attributeHash(key, attributes.position);
        key = attributeHash(key, attributes.normal);
        key = attributeHash(key, attributes.uv);
        if (key == submesh.lodKey){
            pollMeshLod(mesh, submesh);
            continue;
        }

        submesh.lodKey = key;
        submesh.lodData.reset();
        submesh.lodIndices.getRender()->destroyBuffer();

        if (!MeshLodPool::has(key)){
            MeshLodSource source;
            if (readLodSource(attributes, source)){
                MeshLodPool::build(key, std::move(source));
            }
        }
        pollMeshLod(mesh, submesh);
    }
}

RenderSystem::LodAttribute RenderSystem::findSubmeshAttribute(Submesh& submesh, std::map<std::string, Buffer*>& buffers, AttributeType type){
    auto it = submesh.attributes.find(type);
    if (it != submesh.attributes.end()){
        auto buf = buffers.find(it->second.getBufferName());
        if (buf == buffers.end())
            return {};
        return {buf->second, &it->second};
    }
    for (auto const& buf : buffers){
        if (buf.second->isRenderAttributes() && buf.second->getAttribute(type)){
            return {buf.second, buf.second->getAttribute(type)};
        }
    }
    return {};
}

// the position and index attributes a level can be built over, with the normal and uv
// attributes that guide the collapses when present
bool RenderSystem::findLodAttributes(Submesh& submesh, std::map<std::string, Buffer*>& buffers, LodAttributes& attributes){
    if (submesh.primitiveType != PrimitiveType::TRIANGLES)
        return false;

    attributes.position = findSubmeshAttribute(submesh, buffers, AttributeType::POSITION);
    attributes.index = findSubmeshAttribute(submesh, buffers, AttributeType::INDEX);
    if (!attributes.position.attribute || !attributes.index.attribute)
        return false;
    if (attributes.position.attribute->getDataType() != AttributeDataType::FLOAT || attributes.position.attribute->getElements() != 3)
        return false;
    AttributeDataType indexType = attributes.index.attribute->getDataType();
    if (indexType != AttributeDataType::UNSIGNED_SHORT && indexType != AttributeDataType::UNSIGNED_INT)
        return false;
    if (attributes.index.attribute->getCount() % 3 != 0)
        return false;

    unsigned int vertexCount = attributes.position.attribute->getCount();
    attributes.normal = findSubmeshAttribute(submesh, buffers, AttributeType::NORMAL);
    attributes.uv = findSubmeshAttribute(submesh, buffers, AttributeType::TEXCOORD1);
    for (LodAttribute* optional : {&attributes.normal, &attributes.uv}){
        if (optional->attribute && (optional->attribute->getDataType() != AttributeDataType::FLOAT || optional->attribute->getCount() != vertexCount))
            *optional = {};
    }
    return true;
}

uint64_t RenderSystem::attributeHash(uint64_t seed, const LodAttribute& attribute){
    if (!attribute.attribute)
        return MeshLodPool::hash(seed, "", 1);
    size_t stride = std::max(attribute.buffer->getStride(), 1u);
    size_t begin = std::min((size_t)attribute.attribute->getOffset(), attribute.buffer->getSize());
    size_t end = std::min(begin + (size_t)attribute.attribute->getCount() * stride, attribute.buffer->getSize());
    return MeshLodPool::hash(seed, attribute.buffer->getData() + begin, end - begin);
}

bool RenderSystem::readLodSource(const LodAttributes& attributes, MeshLodSource& source){
    unsigned int vertexCount = attributes.position.attribute->getCount();
    unsigned int indexCount = attributes.index.attribute->getCount();
    bool normal = attributes.normal.attribute != nullptr;
    bool uv = attributes.uv.attribute != nullptr;

    source.indexType = attributes.index.attribute->getDataType();
    source.indices.reserve(indexCount);
    for (unsigned int k = 0; k < indexCount; k++){
        uint32_t value = (source.indexType == AttributeDataType::UNSIGNED_INT)
            ? attributes.index.buffer->getUInt32(attributes.index.attribute, k)
            : attributes.index.buffer->getUInt16(attributes.index.attribute, k);
        if (value >= vertexCount)
            return false;
        source.indices.push_back(value);
    }

    source.positions.reserve(vertexCount * 3);
    source.attributeCount = (normal ? 3 : 0) + (uv ? 2 : 0);
    source.attributes.reserve(vertexCount * source.attributeCount);
    for (unsigned int v = 0; v < vertexCount; v++){
        Vector3 p = attributes.position.buffer->getVector3(attributes.position.attribute, v);
        source.positions.insert(source.positions.end(), {p.x, p.y, p.z});
        if (normal){
            Vector3 n = attributes.normal.buffer->getVector3(attributes.normal.attribute, v);
            source.attributes.insert(source.attributes.end(), {n.x, n.y, n.z});
        }
        if (uv){
            Vector2 t = attributes.uv.buffer->getVector2(attributes.uv.attribute, v);
            source.attributes.insert(source.attributes.end(), {t.x, t.y});
        }
    }

    return true;
}

void RenderSystem::pollMeshLod(MeshComponent& mesh, Submesh& submesh){
    if (!submesh.lodData){
        submesh.lodData = MeshLodPool::get(submesh.lodKey);
        if (!submesh.lodData)
            return;
        submesh.lodIndices.setData(submesh.lodData->indices.data(), submesh.lodData->indices.size());
        submesh.lodIndices.setType(BufferType::INDEX_BUFFER);
        submesh.lodIndices.setUsage(BufferUsage::IMMUTABLE);
        updateMeshLodErrors(mesh);
    }

    if (submesh.lodData->numLevels > 1 && !submesh.lodIndices.getRender()->isCreated()){
        submesh.lodIndices.getRender()->createBuffer(submesh.lodIndices.getSize(), submesh.lodIndices.getData(), BufferType::INDEX_BUFFER, BufferUsage::IMMUTABLE);
    }
}

// true when the submesh had levels; builds already started still finish, and the pool
// keeps its copy until pools are cleared
bool RenderSystem::releaseSubmeshLod(Submesh& submesh){
    if (submesh.lodKey == 0 && !submesh.lodData && !submesh.lodIndices.getRender()->isCreated())
        return false;
    submesh.lodIndices.getRender()->destroyBuffer();
    submesh.lodIndices.clearAll();
    submesh.lodData.reset();
    submesh.lodKey = 0;
    return true;
}

void RenderSystem::releaseMeshLods(MeshComponent& mesh){
    bool hadLods = false;
    for (unsigned int i = 0; i < mesh.numSubmeshes; i++)
        hadLods |= releaseSubmeshLod(mesh.submeshes[i]);
    if (hadLods)
        updateMeshLodErrors(mesh);
}

bool RenderSystem::hasPendingMeshLods() const{
    auto meshes = scene->getComponentArray<MeshComponent>();
    for (int i = 0; i < meshes->size(); i++){
        MeshComponent& mesh = meshes->getComponentFromIndex(i);
        for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
            if (isMeshLodPending(mesh.submeshes[s]))
                return true;
        }
    }
    return false;
}

// a submesh still waiting for its levels, or for their GPU buffer
bool RenderSystem::isMeshLodPending(Submesh& submesh){
    if (submesh.lodKey == 0)
        return false;
    if (!submesh.lodData)
        return true;
    return submesh.lodData->numLevels > 1 && !submesh.lodIndices.getRender()->isCreated();
}

// a level is only as good as its worst submesh
void RenderSystem::updateMeshLodErrors(MeshComponent& mesh){
    mesh.numLods = 1;
    for (unsigned int l = 0; l < MAX_MESH_LODS; l++)
        mesh.lodError[l] = 0;
    for (unsigned int i = 0; i < mesh.numSubmeshes; i++){
        const MeshLodData* data = mesh.submeshes[i].lodData.get();
        if (!data)
            continue;
        mesh.numLods = std::max(mesh.numLods, data->numLevels);
        for (unsigned int l = 1; l < data->numLevels; l++)
            mesh.lodError[l] = std::max(mesh.lodError[l], data->levels[l].error);
    }
    instanceViewsDirty = true;
}

// world units one pixel of the main view spans; a change rebuilds the instance views
void RenderSystem::updateMainLodView(CameraComponent& camera, Transform& cameraTransform){
    float viewHeight = Engine::getViewRect().getHeight();
    if (isFixedResolutionActive())
        viewHeight = (float)(fixedResHeight - 2 * fixedResBorder);
    viewHeight = std::max(viewHeight, 1.0f);

    LodView view;
    view.enabled = scene->isMeshLodEnabled();
    view.threshold = scene->getMeshLodThreshold();
    view.origin = cameraTransform.worldPosition;
    if (camera.type == CameraType::CAMERA_PERSPECTIVE){
        view.perUnit = 2.0f * std::tan(camera.yfov * 0.5f) / viewHeight;
    }else{
        view.constant = std::abs(camera.topClip - camera.bottomClip) / viewHeight;
    }

    if (view.enabled != mainLodView.enabled || view.threshold != mainLodView.threshold ||
        view.origin != mainLodView.origin || view.perUnit != mainLodView.perUnit || view.constant != mainLodView.constant){
        instanceViewsDirty = true;
    }
    mainLodView = view;
}

unsigned int RenderSystem::selectMeshLod(const MeshComponent& mesh, const LodView* view, float distance, float worldScale) const{
    if (!view || !view->enabled || !mesh.lodEnabled || mesh.numLods < 2)
        return 0;

    float allowed = view->threshold * (view->perUnit * std::max(distance, 0.0f) + view->constant) / std::max(mesh.lodBias, 0.001f);
    unsigned int level = 0;
    for (unsigned int l = 1; l < mesh.numLods; l++){
        if (mesh.lodError[l] * worldScale > allowed)
            break;
        level = l;
    }
    return level;
}

RenderSystem::LodView RenderSystem::shadowLodView(const LightComponent& light, int cameraIndex, int slot) const{
    LodView view;
    view.enabled = scene->isMeshLodEnabled();
    view.threshold = SHADOW_LOD_TEXELS * scene->getMeshLodThreshold();

    const Matrix4& projection = light.cameras[cameraIndex].lightProjectionMatrix;
    float texel = 2.0f / (std::abs(projection[1][1]) * std::max(getShadowAtlasSlotRect(slot).getHeight(), 1.0f));
    if (light.type == LightType::DIRECTIONAL){
        view.constant = texel;
    }else{
        view.origin = light.cameras[cameraIndex].lightViewMatrix.inverse() * Vector3(0, 0, 0);
        view.perUnit = texel;
    }
    return view;
}

// projective atlas slots the shadow pass draws this frame
std::vector<RenderSystem::ShadowSlot> RenderSystem::collectShadowSlots(){
    std::vector<ShadowSlot> slots;
    if (!hasShadows || !hasShadowAtlas)
        return slots;

    auto lights = scene->getComponentArray<LightComponent>();
    for (size_t l = 0; l < lights->size(); l++){
        LightComponent& light = lights->getComponentFromIndex(l);
        if (light.type == LightType::POINT || light.intensity <= 0 || !light.shadows || light.shadowMapIndex < 0)
            continue;
        int numShadowCameras = (light.type == LightType::DIRECTIONAL) ? (int)getShadowCascades(light) : 1;
        for (int c = 0; c < numShadowCameras; c++){
            int slot = light.shadowMapIndex + c;
            if (slot >= 0 && slot < shadowAtlasUsedSlots)
                slots.push_back({slot, &light, c});
        }
    }
    return slots;
}

struct RenderSystem::InstanceComputeBuffers {
    struct Command {
        uint32_t elements, instances, first, baseVertex, baseInstance;
    };
    struct Slice {
        unsigned int command = 0, levels = 0;
    };
    static constexpr unsigned int maxDraws = 128u * 1024u * 1024u / sizeof(InstanceRenderData);
    static constexpr unsigned int maxCommands = (1 + MAX_SHADOW_ATLAS_SLOTS) * MAX_MESH_LODS;
    struct Cull {
        Matrix4 model;
        Vector4 planes[24], eyeLimit, originScale, lod, errors, batch;
    } mainCull;
    static_assert(sizeof(Cull) == 33 * sizeof(Vector4));
    static bool grow(BufferRender& buffer, unsigned int& capacity, unsigned int needed,
                     unsigned int limit, unsigned int stride, BufferType type, BufferUsage usage){
        if (needed > limit) return false;
        if (capacity >= needed && buffer.isCreated()) return true;
        buffer.destroyBuffer();
        capacity = std::min(limit, (needed + needed / 2 + 3u) & ~3u);
        return buffer.createBuffer(capacity * stride, nullptr, type, usage) && buffer.isCreated();
    }

    struct Color {
        BufferRender vertices, commands;
        unsigned int capacity = 0;
        bool failed = false;
        bool reserve(unsigned int draws, unsigned int limit){
            failed = !grow(vertices, capacity, draws, limit, sizeof(InstanceRenderData),
                           BufferType::VERTEX_STORAGE_BUFFER, BufferUsage::IMMUTABLE) ||
                (!commands.isCreated() && (!commands.createBuffer(MAX_MESH_LODS * sizeof(Command), nullptr,
                    BufferType::INDIRECT_STORAGE_BUFFER, BufferUsage::IMMUTABLE) || !commands.isCreated()));
            return !failed;
        }
        ~Color(){
            vertices.destroyBuffer();
            commands.destroyBuffer();
        }
    };
    std::unique_ptr<Color> color;
    Command args[MAX_MESH_LODS] = {};
    bool occluded = false;
    BufferRender source, inputs, vertices, commands;
    unsigned int sourceCapacity = 0, inputBytes = 0, drawCapacity = 0;
    Slice slices[1 + MAX_SHADOW_ATLAS_SLOTS] = {};
    bool indirect = false;

    bool reserve(unsigned int count, unsigned int bytes, unsigned int draws){
        return grow(source, sourceCapacity, count, 1000000, sizeof(InstanceRenderData),
                    BufferType::VERTEX_STORAGE_BUFFER, BufferUsage::STREAM) &&
               grow(inputs, inputBytes, bytes, 1000000 * sizeof(InstanceBounds), 1,
                    BufferType::STORAGE_BUFFER, BufferUsage::STREAM) &&
               grow(vertices, drawCapacity, draws, maxDraws, sizeof(InstanceRenderData),
                    BufferType::VERTEX_STORAGE_BUFFER, BufferUsage::IMMUTABLE);
    }

    ~InstanceComputeBuffers(){
        source.destroyBuffer();
        inputs.destroyBuffer();
        vertices.destroyBuffer();
        commands.destroyBuffer();
    }
};

bool RenderSystem::isGPUCullingActive(Entity entity) const{
    auto it = instanceComputes.find(entity);
    if (it == instanceComputes.end() || !it->second->indirect) return false;
    auto* instances = scene->findComponent<InstancedMeshComponent>(entity);
    return instances && instances->gpuInstanceSource == entity;
}

bool RenderSystem::isOcclusionCullingActive(Entity entity) const{
    auto it = instanceComputes.find(entity);
    return it != instanceComputes.end() && it->second->occluded && isGPUCullingActive(entity);
}

void RenderSystem::cullOccludedInstances(CameraComponent& camera, TextureRender* depth, unsigned int width, unsigned int height){
    if (!depth || !width || !height || !camera.depthTest || camera.snapVerticesToPixel ||
        snapsTransforms(camera) || hiZFailed || instanceComputes.empty() || !camera.viewProjectionMatrix.isValid()) return;

    const unsigned int groupsX = (width + 31) / 32, groupsY = (height + 31) / 32;
    struct Occlusion {
        Matrix4 vp;
        Vector4 rowLengths, viewport;
    } params;
    params.vp = camera.viewProjectionMatrix;
    Vector4 viewLengths;
    for (int i = 0; i < 4; ++i)
        viewLengths[i] = Vector3(params.vp[0][i], params.vp[1][i], params.vp[2][i]).length();
    params.viewport = Vector4(float(width), float(height), Engine::isOpenGL() ? 1.f : -1.f, float(groupsY * 8));

    auto load = [&](ComputeRender& program, bool& ready, ShaderType type){
        if (ready) return true;
        auto result = requestCompute(type);
        if (result.state == ResourceLoadState::Finished) ready = program.create(result.data);
        hiZFailed = !ready && result.state != ResourceLoadState::Loading && result.state != ResourceLoadState::NotStarted;
        return ready;
    };

    bool built = false;
    for (auto& entry : instanceComputes){
        const Entity entity = entry.first;
        auto& buffers = *entry.second;
        if (!buffers.indirect) continue;
        auto* instances = scene->findComponent<InstancedMeshComponent>(entity);
        if (!instances || !instances->occlusionCulling || !instances->gpuCulling || instances->gpuInstanceSource != entity) continue;
        const auto* transform = scene->findComponent<Transform>(entity);
        const auto* mesh = scene->findComponent<MeshComponent>(entity);
        if (!transform || !isVisibleTo(*transform, camera) || transform->billboard ||
            !mesh || !mesh->loaded || mesh->needReload || mesh->transparent || mesh->numSubmeshes != 1 ||
            mesh->verticesAABB.isNull() || mesh->verticesAABB.isInfinite() ||
            instances->distanceFade || !instances->cullInstances || !instances->numVisible) continue;
        const auto& sub = mesh->submeshes[0];
        if (sub.hasSkinning || sub.hasMorphTarget || sub.shaderFileId || sub.primitiveType != PrimitiveType::TRIANGLES)
            continue;
        const unsigned int count = instances->numVisible;
        const unsigned int levels = buffers.slices[0].levels;
        const unsigned int draws = count * levels;
        const float scale = buffers.mainCull.originScale.w;
        if (!levels || !(scale > 0) || buffers.drawCapacity + draws > InstanceComputeBuffers::maxDraws) continue;
        if (buffers.color && buffers.color->failed) continue;
        if (!built){
            if (!TextureRender::supportsStorageImage(ColorFormat::R32F) ||
                !load(hiZProgram, hiZReady, ShaderType::HIZ) ||
                !load(occlusionProgram, occlusionReady, ShaderType::MESH_OCCLUSION)) return;
            if (hiZWidth != groupsX || hiZHeight != groupsY){
                hiZTexture.destroyTexture();
                hiZWidth = groupsX;
                hiZHeight = groupsY;
            }
            if ((!hiZTexture.isCreated() && !hiZTexture.createStorageImage("Hi-Z", groupsX * 8, groupsY * 9, ColorFormat::R32F)) ||
                !hiZProgram.dispatch(groupsX, groupsY, 1, {}, {}, {{"hierarchy", &hiZTexture}}, {{"u_depth", depth}})){
                hiZFailed = true;
                return;
            }
            built = true;
        }

        // Keep the original commands and vertices intact for depth, shadows
        // and the next frame, even when the frustum itself does not change.
        if (!buffers.color) buffers.color = std::make_unique<InstanceComputeBuffers::Color>();
        auto& color = *buffers.color;
        if (!color.reserve(draws, InstanceComputeBuffers::maxDraws - buffers.drawCapacity)) continue;
        // Rotated children of non-uniformly scaled parents can be sheared.
        // Bound their actual linear transform as well as any world-space offset.
        const Matrix4 mvp = params.vp * buffers.mainCull.model;
        for (int i = 0; i < 4; ++i)
            params.rowLengths[i] = std::max(viewLengths[i], Vector3(mvp[0][i], mvp[1][i], mvp[2][i]).length() / scale);
        color.commands.updateBuffer(levels * sizeof(buffers.args[0]), buffers.args);
        buffers.occluded = occlusionProgram.dispatch((count + 63) / 64, 1, 1,
            {{"Particles", &buffers.source}, {"Bounds", &buffers.inputs},
             {"Instances", &color.vertices}, {"Commands", &color.commands}},
            {{"Cull", &buffers.mainCull, sizeof(buffers.mainCull)}, {"Occlusion", &params, sizeof(params)}},
            {}, {{"u_hierarchy", &hiZTexture}});
        color.failed = !buffers.occluded;
    }
}

bool RenderSystem::cullInstancesGPU(Entity entity, InstancedMeshComponent& instances, MeshComponent& mesh,
        Transform& transform, CameraComponent& camera, const Vector3& eye, const std::vector<ShadowSlot>& shadows){
    using Buffers = InstanceComputeBuffers;
    static_assert(sizeof(InstanceBounds) == 5 * sizeof(float));
    static_assert(sizeof(Buffers::Command) == 5 * sizeof(uint32_t));
    const unsigned int count = instances.numVisible;
    if (instances.gpuCullingFailed || meshCullFailed || !count || count > 1000000 || instances.renderInstances.size() != count ||
        instances.renderBounds.size() < count || mesh.numSubmeshes != 1 || mesh.numLods > 4 ||
        scene->findComponent<TerrainComponent>(entity) || scene->findComponent<TilemapComponent>(entity))
        return false;
    auto& sub = mesh.submeshes[0];
    if (!sub.render.supportsIndirectDraw()) return false;

    const auto* lod = sub.lodData.get();
    const unsigned int levels = mesh.lodEnabled && lod && sub.lodIndices.getRender()->isCreated()
        ? std::min(mesh.numLods, lod->numLevels) : 1u;
    const unsigned int views = 1 + (mesh.castShadows ? shadows.size() : 0);
    if (!levels || levels * views > Buffers::maxCommands || count > Buffers::maxDraws / (levels * views))
        return false;

    if (!meshCullReady){
        auto result = requestCompute(ShaderType::MESH_PARTICLES, 1);
        if (result.state == ResourceLoadState::Finished)
            meshCullReady = meshCullProgram.create(result.data);
        if (!meshCullReady){
            meshCullFailed = result.state != ResourceLoadState::Loading && result.state != ResourceLoadState::NotStarted;
            if (!meshCullFailed) instances.needUpdateInstances = true;
            return false;
        }
    }

    // Only latch allocation and dispatch failures. A temporary draw budget
    // overflow or a shader still loading can recover on the next view build.
    instances.gpuCullingFailed = true;
    auto& state = instanceComputes[entity];
    if (!state) state = std::make_shared<Buffers>();
    auto& buffers = *state;
    const unsigned int bytes = count * sizeof(InstanceBounds);
    // The input buffers persist between frames. Moving a camera or the entity
    // only changes the view uniforms. Gather uses the bounds buffer for indices.
    const bool upload = !buffers.indirect || instances.needUpdateBuffer ||
        !buffers.source.isCreated() || !buffers.inputs.isCreated() ||
        buffers.sourceCapacity < count || buffers.inputBytes < bytes;
    buffers.indirect = false;
    if (!buffers.reserve(count, bytes, count * views * levels)) return false;
    if (!buffers.commands.isCreated() && (!buffers.commands.createBuffer(Buffers::maxCommands * sizeof(Buffers::Command),
            nullptr, BufferType::INDIRECT_STORAGE_BUFFER, BufferUsage::IMMUTABLE) || !buffers.commands.isCreated()))
        return false;

    if (buffers.color && buffers.drawCapacity + buffers.color->capacity > Buffers::maxDraws)
        buffers.color.reset();
    // Reset every counter before dispatch. The other fields are shared by all views.
    Buffers::Command args[Buffers::maxCommands] = {};
    for (unsigned int i = 0; i < views * levels; ++i){
        const unsigned int level = i % levels;
        args[i].elements = level ? lod->levels[level].indexCount : sub.vertexCount;
        args[i].first = level ? lod->levels[level].indexBase : 0;
    }
    std::copy_n(args, levels, buffers.args);
    buffers.commands.updateBuffer(views * levels * sizeof(args[0]), args);
    if (upload){
        buffers.source.updateBuffer(count * sizeof(InstanceRenderData), instances.renderInstances.data());
        buffers.inputs.updateBuffer(bytes, instances.renderBounds.data());
    }

    Buffers::Cull params;
    params.model = transform.modelMatrix;
    params.eyeLimit = Vector4(eye, std::isfinite(instances.cullDistance) ? instances.cullDistance : 0);
    const auto& scale = transform.worldScale;
    const float worldScale = std::max({std::abs(scale.x), std::abs(scale.y), std::abs(scale.z)});
    params.errors = Vector4(0.0f);
    for (unsigned int i = 1; i < levels; ++i) params.errors[i] = mesh.lodError[i];
    for (auto& slice : buffers.slices) slice = {};
    unsigned int command = 0;
    auto dispatch = [&](unsigned int index, float farClip, const Plane* planes, const ShadowReceivers* receivers, const LodView& view){
        for (int p = 0; p < 6; ++p)
            params.planes[p] = p == FRUSTUM_PLANE_FAR && farClip == 0
                ? Vector4(0.0f) : Vector4(planes[p].normal, planes[p].d);
        const int extra = receivers ? receivers->count : 0;
        for (int p = 0; p < extra; ++p)
            params.planes[6 + p] = Vector4(receivers->planes[p].normal, receivers->planes[p].d);
        params.originScale = Vector4(view.origin, worldScale);
        params.lod = Vector4(view.threshold / std::max(mesh.lodBias, 0.001f), view.perUnit, view.constant, instances.viewSettings.offsetReach);
        const unsigned int active = view.enabled ? levels : 1;
        params.batch = Vector4(float(count), float(active), float(command), instances.cullInstances ? float(6 + extra) : 0.f);
        if (index == 0) buffers.mainCull = params;
        buffers.slices[index] = {command, active};
        command += levels;
        return meshCullProgram.dispatch((count + 63) / 64, 1, 1,
            {{"Particles", &buffers.source}, {"Bounds", &buffers.inputs},
             {"Instances", &buffers.vertices}, {"Commands", &buffers.commands}},
            {{"Cull", &params, sizeof(params)}});
    };
    if (!dispatch(0, camera.farClip, camera.frustumPlanes, nullptr, mainLodView)) return false;
    if (mesh.castShadows){
        for (const auto& shadow : shadows){
            const auto& light = shadow.light->cameras[shadow.cameraIndex];
            const ShadowReceivers* receivers = transform.billboard ? nullptr : &shadowReceivers[shadow.slot];
            if (!dispatch(1 + shadow.slot, light.nearFar.y, light.frustumPlanes, receivers,
                    shadowLodView(*shadow.light, shadow.cameraIndex, shadow.slot))) return false;
        }
    }
    for (auto& range : instances.views) range = {};
    instances.gpuCullingFailed = false;
    buffers.indirect = true;
    return true;
}

bool RenderSystem::submitMeshParticles(Entity entity, InstancedMeshComponent& instmesh){
    static_assert(sizeof(InstanceRenderData) == 6 * sizeof(Vector4));
    const unsigned int count = (unsigned int)instmesh.renderInstances.size();
    const unsigned int draws = (unsigned int)meshParticleDraws.size();
    // Only the main and shadow slices need output space. A wider view
    // can exceed this budget temporarily, without disabling future draws.
    if (!count || count > 1000000 || !draws || draws > InstanceComputeBuffers::maxDraws) return false;
    if (!meshParticleReady && !meshParticleFailed){
        if (!ComputeRender::isSupported()){
            meshParticleFailed = true;
        }else{
            auto result = requestCompute(ShaderType::MESH_PARTICLES);
            if (result.state == ResourceLoadState::Finished)
                meshParticleReady = meshParticleProgram.create(result.data);
            meshParticleFailed = !meshParticleReady && result.state != ResourceLoadState::Loading &&
                result.state != ResourceLoadState::NotStarted;
        }
    }
    if (!meshParticleReady){
        instmesh.motionFailed = meshParticleFailed;
        if (!meshParticleFailed) instmesh.needUpdateInstances = true; // retry on the next update
        return false;
    }

    // Allocation and dispatch failures select CPU rendering until restart.
    instmesh.motionFailed = true;
    auto& state = instanceComputes[entity];
    if (!state) state = std::make_shared<InstanceComputeBuffers>();
    auto& buffers = *state;
    buffers.indirect = false;
    if (!buffers.reserve(count, draws * sizeof(unsigned int), draws)) return false;
    buffers.source.updateBuffer(count * sizeof(InstanceRenderData), instmesh.renderInstances.data());
    buffers.inputs.updateBuffer(draws * sizeof(unsigned int), meshParticleDraws.data());
    const Vector4 params(float(draws), 0, 0, 0);
    instmesh.motionFailed = !meshParticleProgram.dispatch((draws + 63) / 64, 1, 1,
        {{"Particles", &buffers.source}, {"Indices", &buffers.inputs}, {"Instances", &buffers.vertices}},
        {{"Draw", &params, sizeof(params)}});
    return !instmesh.motionFailed;
}

// culled slice of every instanced mesh for the main camera and each shadow slot;
// runs when a list or a camera changed, so a still frame uploads nothing
void RenderSystem::buildInstanceViews(CameraComponent& mainCamera, Transform& mainCameraTransform){
    if (!instanceViewsDirty)
        return;
    instanceViewsDirty = false;

    std::vector<ShadowSlot> shadowSlots = collectShadowSlots();
    for (InstanceView& view : instanceViews){
        view.data.clear();
    }

    // hidden entities are built too: the passes skip them, but their slices must stay valid
    auto instmeshes = scene->getComponentArray<InstancedMeshComponent>();
    for (int i = 0; i < instmeshes->size(); i++){
        InstancedMeshComponent& instmesh = instmeshes->getComponentFromIndex(i);
        MeshComponent* mesh = scene->findComponent<MeshComponent>(instmeshes->getEntity(i));
        Transform* transform = scene->findComponent<Transform>(instmeshes->getEntity(i));
        if (!mesh || !transform || !mesh->loaded){
            for (InstanceViewRange& range : instmesh.views)
                range = InstanceViewRange();
            continue;
        }

        const Entity entity = instmeshes->getEntity(i);
        const bool particleCompute = instmesh.motionOwner != NULL_ENTITY && !instmesh.motionFailed && instmesh.numVisible > 0;
        const bool wasActive = instmesh.gpuInstanceSource == entity;
        instmesh.gpuInstanceSource = NULL_ENTITY;
        meshParticleDraws.clear();
        auto* indices = particleCompute ? &meshParticleDraws : nullptr;

        // the main camera keeps the order where it is the layering: blended batches and 2D
        bool keepOrder = mesh->transparent || !sortsByDistance(mainCamera);
        const Vector3& eye = mainCameraTransform.worldPosition;
        const bool gpuCull = particleCompute || (instmesh.gpuCulling && instmesh.cullInstances && instmesh.numVisible > 0);
        if (gpuCull && !keepOrder && cullInstancesGPU(entity, instmesh, *mesh, *transform, mainCamera, eye, shadowSlots)){
            instmesh.gpuInstanceSource = entity;
            instmesh.needUpdateBuffer = false;
            continue;
        }
        buildInstanceView(0, instmesh, *mesh, *transform, mainCamera.farClip, mainCamera.frustumPlanes, mainLodView,
            nullptr, eye, eye, Vector3::ZERO, keepOrder, indices);

        for (const ShadowSlot& shadow : shadowSlots){
            if (!mesh->castShadows){
                instmesh.views[1 + shadow.slot] = InstanceViewRange();
                continue;
            }
            const LightCamera& lightCamera = shadow.light->cameras[shadow.cameraIndex];
            LodView lodView = shadowLodView(*shadow.light, shadow.cameraIndex, shadow.slot);
            Vector3 direction = (shadow.light->type == LightType::DIRECTIONAL) ? shadow.light->worldDirection : Vector3::ZERO;
            const ShadowReceivers* receivers = transform->billboard ? nullptr : &shadowReceivers[shadow.slot];
            buildInstanceView(1 + shadow.slot, instmesh, *mesh, *transform, lightCamera.nearFar.y, lightCamera.frustumPlanes, lodView,
                receivers, eye, lodView.origin, direction, false, indices);
        }

        if (particleCompute && submitMeshParticles(entity, instmesh)){
            instmesh.gpuInstanceSource = entity;
            instmesh.needUpdateBuffer = false;
            continue;
        }

        if (wasActive) instmesh.needUpdateBuffer = true;
        if ((!particleCompute || instmesh.motionFailed) && !instanceComputes.empty())
            instanceComputes.erase(entity);
        if (particleCompute){
            // Reuse the visibility and LOD decisions even on a CPU frame.
            auto appendSlice = [&](unsigned int viewIndex){
                auto& range = instmesh.views[viewIndex];
                auto& data = instanceViews[viewIndex].data;
                const unsigned int start = range.offset;
                range.offset = (unsigned int)data.size();
                const unsigned int end = start + range.count();
                for (unsigned int j = start; j < end; ++j)
                    data.push_back(instmesh.renderInstances[meshParticleDraws[j]]);
            };
            appendSlice(0);
            for (const ShadowSlot& shadow : shadowSlots) appendSlice(1 + shadow.slot);
        }
    }

    for (InstanceView& view : instanceViews){
        view.needUpload = !view.data.empty();
    }
}

// instances inside the frustum and the cull distance from the eye, and that shadow the
// receivers when given, nearest first (along direction when given), grouped by level
void RenderSystem::buildInstanceView(int viewIndex, InstancedMeshComponent& instmesh, MeshComponent& mesh, Transform& transform, const float cameraFar, const Plane frustumPlanes[6], const LodView& lodView, const ShadowReceivers* receivers, const Vector3& eye, const Vector3& origin, const Vector3& direction, bool keepOrder, std::vector<unsigned int>* drawIndices){
    struct Candidate{
        unsigned int index;
        unsigned int lod;
        float key;
    };
    static std::vector<Candidate> candidates;
    candidates.clear();

    InstanceViewRange& range = instmesh.views[viewIndex];
    range = InstanceViewRange();
    if (instmesh.renderBounds.size() < instmesh.numVisible)
        return;

    const Vector3& worldScale = transform.worldScale;
    const float entityScale = std::max(std::abs(worldScale.x), std::max(std::abs(worldScale.y), std::abs(worldScale.z)));
    const bool limitDistance = std::isfinite(instmesh.cullDistance) && instmesh.cullDistance > 0.0f;

    for (unsigned int i = 0; i < instmesh.numVisible; i++){
        const InstanceBounds& bounds = instmesh.renderBounds[i];
        const Vector3 center = transform.modelMatrix * bounds.center;
        const float radius = bounds.radius * entityScale;
        if (instmesh.cullInstances){
            const float reach = radius + instmesh.viewSettings.offsetReach;
            if (!isInsideCamera(cameraFar, frustumPlanes, center, reach))
                continue;
            if (receivers && !isInsidePlanes(receivers->planes, receivers->count, center, reach))
                continue;
            if (limitDistance && (center - eye).length() - radius > instmesh.cullDistance)
                continue;
        }

        Candidate candidate;
        candidate.index = i;
        candidate.lod = 0;
        candidate.key = (float)i;
        if (!keepOrder){
            float distance = (center - lodView.origin).length() - radius;
            candidate.lod = selectMeshLod(mesh, &lodView, distance, bounds.scale * entityScale);
            candidate.key = (direction == Vector3::ZERO) ? (center - origin).squaredLength() : center.dotProduct(direction);
        }
        candidates.push_back(candidate);
    }

    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b){
        return a.lod != b.lod ? a.lod < b.lod : a.key < b.key;
    });

    InstanceView& view = instanceViews[viewIndex];
    range.offset = drawIndices ? (unsigned int)drawIndices->size() : (unsigned int)view.data.size();
    for (const Candidate& candidate : candidates){
        if (drawIndices)
            drawIndices->push_back(candidate.index);
        else
            view.data.push_back(instmesh.renderInstances[candidate.index]);
        range.lodCount[candidate.lod]++;
    }
}

// instances and detail level a pass draws a mesh with; false when there is nothing to draw
bool RenderSystem::selectMeshDraw(MeshComponent& mesh, Transform& transform, InstancedMeshComponent* instmesh, bool ownLod, int instanceView, const LodView* lodView, MeshDraw& draw){
    if (instmesh){
        const InstanceViewRange* range = (instanceView >= 0) ? &instmesh->views[instanceView] : nullptr;
        if (range && instmesh->gpuInstanceSource != NULL_ENTITY){
            auto& buffers = *instanceComputes.at(instmesh->gpuInstanceSource);
            if (buffers.indirect)
                return buffers.slices[instanceView].levels != 0;
        }
        draw.instanceCount = range ? range->count() : instmesh->numVisible;
        draw.instanceFirst = range ? range->offset : 0;
        // unpainted foliage chunks make this common
        if (draw.instanceCount == 0)
            return false;
    }

    if (!ownLod && lodView){
        float worldScale = std::max(std::abs(transform.worldScale.x), std::max(std::abs(transform.worldScale.y), std::abs(transform.worldScale.z)));
        float distance = mesh.worldAABB.isNull() ? 0.0f : mesh.worldAABB.distance(lodView->origin);
        draw.lod = selectMeshLod(mesh, lodView, distance, worldScale);
    }

    return true;
}

// the slice of a view buffer, or the whole component buffer, starting at instance first
void RenderSystem::bindInstances(ObjectRender& render, InstancedMeshComponent& instmesh, int instanceView, unsigned int first){
    BufferRender* buffer = (instanceView >= 0) ? instanceViews[instanceView].buffer.getRender() : instmesh.buffer.getRender();
    if (instmesh.gpuInstanceSource != NULL_ENTITY){
        auto& state = *instanceComputes.at(instmesh.gpuInstanceSource);
        buffer = instanceView >= 0 ? &state.vertices : &state.source;
    }
    render.replaceVertexBuffer(instmesh.buffer.getRender(), buffer, (size_t)first * instmesh.buffer.getStride());
}

// a culled view draws each level bucket of its slice; anything else draws every instance at one level
void RenderSystem::drawSubmeshGeometry(ObjectRender& render, MeshComponent& mesh, unsigned int submeshIndex, InstancedMeshComponent* instmesh, int instanceView, unsigned int lod, unsigned int instanceCount){
    Submesh& submesh = mesh.submeshes[submeshIndex];
    const MeshLodData* lodData = submesh.lodData.get();
    bool lodReady = lodData && lodData->numLevels > 1 && submesh.lodIndices.getRender()->isCreated();

    if (instmesh && instanceView >= 0 && instmesh->gpuInstanceSource != NULL_ENTITY){
        auto& buffers = *instanceComputes.at(instmesh->gpuInstanceSource);
        if (buffers.indirect){
            const auto& slice = buffers.slices[instanceView];
            const bool useColor = buffers.occluded && instanceView == 0 && &render == &submesh.render;
            for (unsigned int level = 0; level < slice.levels; ++level){
                const unsigned int command = slice.command + level;
                if (useColor)
                    render.replaceVertexBuffer(instmesh->buffer.getRender(), &buffers.color->vertices,
                        size_t(command) * instmesh->numVisible * instmesh->buffer.getStride());
                else
                    bindInstances(render, *instmesh, instanceView, command * instmesh->numVisible);
                if (level) render.setIndexBuffer(submesh.lodIndices.getRender());
                render.drawIndirect(useColor ? buffers.color->commands : buffers.commands, command * sizeof(InstanceComputeBuffers::Command));
                if (level) render.resetIndexBuffer();
            }
            return;
        }
    }

    auto drawLevel = [&](unsigned int level, unsigned int instances, unsigned int first){
        if (instances == 0)
            return;
        if (instmesh)
            bindInstances(render, *instmesh, instanceView, first);
        level = lodReady ? std::min(level, lodData->numLevels - 1) : 0;
        if (level > 0){
            render.setIndexBuffer(submesh.lodIndices.getRender());
            render.draw(lodData->levels[level].indexBase, lodData->levels[level].indexCount, instances);
            render.resetIndexBuffer();
        }else{
            render.draw(0, submesh.vertexCount, instances);
        }
    };

    if (instmesh && instanceView >= 0){
        const InstanceViewRange& range = instmesh->views[instanceView];
        unsigned int first = range.offset;
        for (unsigned int l = 0; l < MAX_MESH_LODS; l++){
            drawLevel(l, range.lodCount[l], first);
            first += range.lodCount[l];
        }
    }else{
        drawLevel(lod, instanceCount, 0);
    }
}

// Persistent uploads use staging copies, which must precede the render pass.
void RenderSystem::updateGeometryBuffers(int terrainView, CameraComponent* camera, Transform* eye){
    auto terrains = scene->getComponentArray<TerrainComponent>();
    for (size_t i = 0; i < terrains->size(); ++i){
        auto& terrain = terrains->getComponentFromIndex(i);
        const Entity entity = terrains->getEntity(i);
        auto* mesh = scene->findComponent<MeshComponent>(entity);
        if (!mesh || !mesh->loaded) continue;
        if (terrainView){
            auto* transform = scene->findComponent<Transform>(entity);
            if (!transform) continue;
            if (terrainView == TERRAIN_SHADOW_VIEW ? !mesh->castShadows : !isVisibleTo(*transform, *camera)) continue;
            updateTerrain(terrain, *mesh, *transform, *camera, *eye, terrainView);
        }
        updateTerrainNodesBuffer(terrain, terrainView);
    }
    if (terrainView) return;

    auto meshes = scene->getComponentArray<MeshComponent>();
    for (size_t i = 0; i < meshes->size(); ++i){
        // a sprite settles with its buffers sent
        if (isSpriteSettled(meshes->getEntity(i))) continue;
        auto& mesh = meshes->getComponentFromIndex(i);
        if (mesh.needUpdateBuffer && mesh.loaded) updateMeshBuffers(mesh);
    }

    auto uiArray = scene->getComponentArray<UIComponent>();
    for (size_t i = 0; i < uiArray->size(); ++i){
        auto& ui = uiArray->getComponentFromIndex(i);
        if (!ui.loaded) continue;
        if (ui.needUpdateBuffer){
            ui.buffer.getRender()->updateBuffer(ui.buffer.getSize(), ui.buffer.getData());

            if (ui.indices.getCount() > 0){
                ui.indices.getRender()->updateBuffer(ui.indices.getSize(), ui.indices.getData());
                ui.vertexCount = ui.indices.getCount();
            }else{
                ui.vertexCount = ui.buffer.getCount();
            }

            ui.needUpdateBuffer = false;
        }
    }
    auto pointsArray = scene->getComponentArray<PointsComponent>();
    for (size_t i = 0; i < pointsArray->size(); ++i){
        auto& points = pointsArray->getComponentFromIndex(i);
        if (!points.loaded) continue;
        if (points.needUpdateBuffer){
            // setData here because component can change order and lose reference
            points.buffer.setData((unsigned char*)points.renderPoints.data(), sizeof(PointRenderData)*points.numVisible);
            points.buffer.getRender()->updateBuffer(points.buffer.getSize(), points.buffer.getData());
            points.needUpdateBuffer = false;
        }
    }
    auto linesArray = scene->getComponentArray<LinesComponent>();
    for (size_t i = 0; i < linesArray->size(); ++i){
        auto& lines = linesArray->getComponentFromIndex(i);
        if (!lines.loaded) continue;
        const size_t linesSize = std::min<size_t>(lines.lines.size(), lines.maxLines);
        if (lines.needUpdateBuffer){
            // setData here because component can change order and lose reference
            lines.buffer.setData((unsigned char*)lines.lines.data(), sizeof(LineData)*linesSize);
            lines.buffer.getRender()->updateBuffer(lines.buffer.getSize(), lines.buffer.getData());
            lines.needUpdateBuffer = false;
        }
    }
}

// Uploads the dirty CPU-side buffers of a mesh, before the first pass of the frame
// that draws it. Every pass needs this, not only the color one that comes last: a
// rebuilt tilemap reorders its indices, so a shadow or G-buffer pass drawing chunk
// ranges would slice the previous upload with the new offsets.
void RenderSystem::updateMeshBuffers(MeshComponent& mesh){
    if (mesh.buffer.getUsage() != BufferUsage::IMMUTABLE)
        mesh.buffer.getRender()->updateBuffer(mesh.buffer.getSize(), mesh.buffer.getData());
    if (mesh.indices.getUsage() != BufferUsage::IMMUTABLE)
        mesh.indices.getRender()->updateBuffer(mesh.indices.getSize(), mesh.indices.getData());
    for (int i = 0; i < mesh.numExternalBuffers; i++){
        if (mesh.eBuffers[i].getUsage() != BufferUsage::IMMUTABLE)
            mesh.eBuffers[i].getRender()->updateBuffer(mesh.eBuffers[i].getSize(), mesh.eBuffers[i].getData());
    }

    mesh.needUpdateBuffer = false;
}

// Once per frame, before any pass: the depth passes take their instance count from here.
void RenderSystem::updateInstanceBuffers(){
    auto instmeshes = scene->getComponentArray<InstancedMeshComponent>();

    for (int i = 0; i < instmeshes->size(); i++){
        InstancedMeshComponent& instmesh = instmeshes->getComponentFromIndex(i);

        if (!instmesh.needUpdateBuffer)
            continue;

        // This CPU upload consumes the dirty flag even without a render camera.
        // The next indirect draw must refresh both transforms and bounds.
        auto it = instanceComputes.find(instmeshes->getEntity(i));
        if (it != instanceComputes.end())
            it->second->indirect = false;
        instmesh.gpuInstanceSource = NULL_ENTITY;

        // setData here because component can change order and lose reference
        if (instmesh.numVisible > 0 && !instmesh.renderInstances.empty()){
            instmesh.buffer.setData((unsigned char*)(&instmesh.renderInstances[0]), sizeof(InstanceRenderData)*instmesh.numVisible);
            instmesh.buffer.getRender()->updateBuffer(instmesh.buffer.getSize(), instmesh.buffer.getData());
        }

        instmesh.needUpdateBuffer = false;
    }

    for (InstanceView& view : instanceViews){
        if (!view.needUpload)
            continue;
        view.needUpload = false;

        const size_t size = view.data.size() * sizeof(InstanceRenderData);
        BufferRender* render = view.buffer.getRender();
        // grows with headroom and never shrinks
        if (render->isCreated() && view.capacity < size)
            render->destroyBuffer();
        if (!render->isCreated()){
            view.capacity = size + size / 2;
            render->createBuffer(view.capacity, nullptr, BufferType::VERTEX_BUFFER, BufferUsage::STREAM);
        }
        view.buffer.setData((unsigned char*)view.data.data(), size);
        render->updateBuffer(size, view.buffer.getData());
    }
}

struct RenderSystem::SkinCache {
    struct Part {
        std::vector<unsigned> submeshes;
        BufferRender bindPose, deformed;
        unsigned int count = 0, streams = 0;
        bool failed = false;

        ~Part(){
            bindPose.destroyBuffer();
            deformed.destroyBuffer();
        }

        bool prepare(MeshComponent& mesh, Submesh& sub, size_t paletteSize){
            struct Input {
                Buffer* buffer = nullptr;
                Attribute* attr = nullptr;
                float scale = 1;
            };
            auto input = [&](AttributeType type, float scale = 1.0f){
                Input result;
                auto it = sub.attributes.find(type);
                if (it != sub.attributes.end()){
                    result.attr = &it->second;
                    const auto& name = result.attr->getBufferName();
                    if (name == "vertices") result.buffer = &mesh.buffer;
                    for (unsigned i = 0; i < mesh.numExternalBuffers; ++i)
                        if (mesh.eBuffers[i].getName() == name) result.buffer = &mesh.eBuffers[i];
                }else{
                    result.buffer = &mesh.buffer;
                    result.attr = mesh.buffer.getAttribute(type);
                }
                if (!result.buffer || !result.buffer->getData() || result.buffer->getUsage() != BufferUsage::IMMUTABLE ||
                    !result.attr || result.attr->getPerInstance()) return Input{};
                // Reproduce the normalized vertex fetch before the shader's adjustment.
                auto format = result.attr->getDataType();
                if (type != AttributeType::BONEIDS && type != AttributeType::BONEWEIGHTS)
                    return format == AttributeDataType::FLOAT && result.attr->getElements() >= 3 ? result : Input{};
                if (result.attr->getElements() != 4) return Input{};
                if (format == AttributeDataType::UNSIGNED_SHORT) scale /= 65535.f;
                else if (format == AttributeDataType::UNSIGNED_BYTE && result.attr->getNormalized()) scale /= 255.f;
                else if (format != AttributeDataType::FLOAT) return Input{};
                result.scale = scale;
                return result;
            };
            auto ids = input(AttributeType::BONEIDS, sub.hasSkinningNormalization ? sub.normAdjustJoint : mesh.normAdjustJoint);
            auto weights = input(AttributeType::BONEWEIGHTS, sub.hasSkinningNormalization ? sub.normAdjustWeight : mesh.normAdjustWeight);
            if (!ids.attr || !weights.attr) return false;
            count = ids.attr->getCount();
            if (!count || count > 1000000 || count != weights.attr->getCount()) return false;

            Input attributes[] = { input(AttributeType::POSITION), input(AttributeType::NORMAL), input(AttributeType::TANGENT) };
            streams = 1 + sub.hasNormal + sub.hasTangent;
            for (unsigned k = 0; k < streams; ++k)
                if (!attributes[k].attr || attributes[k].attr->getCount() != count) return false;

            // The first two streams are the indices and weights. The remaining
            // streams have the same layout as the compute output.
            std::vector<Vector4> data((2 + streams) * count);
            for (unsigned i = 0; i < count; ++i){
                for (unsigned j = 0; j < 4; ++j){
                    float index, weight;
                    if (!MeshSystem::readAttributeElement(ids.buffer, *ids.attr, i, j, index) ||
                        !MeshSystem::readAttributeElement(weights.buffer, *weights.attr, i, j, weight)) return false;
                    index *= ids.scale;
                    if (!(index >= 0 && index < paletteSize)) return false;
                    data[i][j] = index;
                    data[count + i][j] = weight * weights.scale;
                }
                for (unsigned k = 0; k < streams; ++k){
                    auto& attribute = attributes[k];
                    auto& value = data[(2 + k) * count + i];
                    for (unsigned j = 0; j < 3; ++j)
                        if (!MeshSystem::readAttributeElement(attribute.buffer, *attribute.attr, i, j, value[j])) return false;
                    value.w = k == 0 ? 1.f : 0.f;
                }
            }
            return bindPose.createBuffer(data.size() * sizeof(Vector4), data.data(), BufferType::STORAGE_BUFFER, BufferUsage::IMMUTABLE)
                && bindPose.isCreated()
                && deformed.createBuffer(count * streams * sizeof(Vector4), nullptr, BufferType::STORAGE_BUFFER, BufferUsage::IMMUTABLE)
                && deformed.isCreated();
        }
    };

    // Material and index ranges can differ while the vertex streams are identical.
    static bool sameSource(const Submesh& a, const Submesh& b){
        if (a.hasNormal != b.hasNormal || a.hasTangent != b.hasTangent ||
            a.hasSkinningNormalization != b.hasSkinningNormalization) return false;
        if (a.hasSkinningNormalization &&
            (a.normAdjustJoint != b.normAdjustJoint || a.normAdjustWeight != b.normAdjustWeight)) return false;
        for (auto type : {AttributeType::POSITION, AttributeType::NORMAL, AttributeType::TANGENT,
                          AttributeType::BONEIDS, AttributeType::BONEWEIGHTS}){
            auto ai = a.attributes.find(type), bi = b.attributes.find(type);
            if (ai == a.attributes.end() && bi == b.attributes.end()) continue; // both use mesh.buffer
            if (ai == a.attributes.end() || bi == b.attributes.end()) return false;
            const auto& x = ai->second;
            const auto& y = bi->second;
            if (x.getBufferName() != y.getBufferName() || x.getOffset() != y.getOffset() ||
                x.getCount() != y.getCount() || x.getElements() != y.getElements() ||
                x.getDataType() != y.getDataType() || x.getNormalized() != y.getNormalized() ||
                x.getPerInstance() != y.getPerInstance()) return false;
        }
        return true;
    }

    std::vector<Part> parts;
    bool dirty = true;

    explicit SkinCache(const MeshComponent& mesh){
        for (unsigned s = 0; s < mesh.numSubmeshes; ++s){
            const auto& sub = mesh.submeshes[s];
            // Morph targets can change independently of the bone palette.
            if (!sub.hasSkinning || sub.hasMorphTarget || sub.hasMorphNormal || sub.hasMorphTangent ||
                (sub.hasTangent && !sub.hasNormal)) continue;
            auto it = std::find_if(parts.begin(), parts.end(), [&](const Part& part){
                return sameSource(mesh.submeshes[part.submeshes.front()], sub);
            });
            if (it == parts.end()) parts.emplace_back().submeshes.push_back(s);
            else it->submeshes.push_back(s);
        }
    }
};

// The deformed vertex streams and the original palette share a vertex-stage slot.
static void bindSkinData(Submesh& sub, BufferRender& buffer, unsigned int cachedCount){
    auto bind = [&](ObjectRender& render, const std::shared_ptr<ShaderRender>& shader){
        if (shader){
            int slot = shader->shaderData.getStorageBufferIndex(StorageBufferType::VS_SKINNING);
            if (slot >= 0) render.addStorageBuffer(slot, ShaderStageType::VERTEX, &buffer);
        }
    };
    bind(sub.render, sub.shader);
    bind(sub.depthRender, sub.depthShader);
    bind(sub.gbufferRender, sub.gbufferShader);
    sub.cachedSkinVertices = cachedCount;
}

void RenderSystem::updateSkinBuffers(){
    auto skins = scene->getComponentArray<SkinComponent>();
    const bool enabled = scene->isComputeSkinning() && !skinningFailed && ComputeRender::isSupported();
    bool requested = false;
    const Entity mainCamera = scene->getRenderCamera();
    auto needsSkin = [&](Entity entity, const MeshComponent& mesh){
        const auto* transform = scene->findComponent<Transform>(entity);
        if (!transform || !transform->visibleInHierarchy) return false;
        const bool cull = cullsBatch(mesh, scene->findComponent<InstancedMeshComponent>(entity));
        auto cameras = scene->getComponentArray<CameraComponent>();
        for (size_t c = 0; c < cameras->size(); ++c){
            auto& camera = cameras->getComponentFromIndex(c);
            if (!camera.renderToTexture && cameras->getEntity(c) != mainCamera) continue;
            if (isVisibleTo(*transform, camera) && (!cull || isInsideCamera(camera, mesh.worldAABB)))
                return true;
        }

        // Off-screen objects may still cast shadows into a camera's view.
        if (!mesh.castShadows || !(transform->layersInHierarchy & DEFAULT_CULL_MASK)) return false;
        return isInsideShadowMaps(cull ? &mesh.worldAABB : nullptr);
    };

    for (int i = 0; i < skins->size(); i++){
        SkinComponent& skin = skins->getComponentFromIndex(i);
        const bool changed = skin.needUpdateBones;
        if (changed){
            const unsigned int size = static_cast<unsigned int>(skin.bonesMatrix.size() * sizeof(Matrix4));
            const Matrix4* bones = std::as_const(skin.bonesMatrix).data();
            if (skin.bonesBuffer.isCreated()) skin.bonesBuffer.updateBuffer(size, bones);
            if (skin.bonesTexture.isCreated()) skin.bonesTexture.updateTexture(bones, size);
            skin.needUpdateBones = false;
        }

        if (!skin.bonesBuffer.isCreated()) continue;
        const Entity entity = skins->getEntity(i);
        if (!enabled && skinCaches.empty()) continue;
        auto* mesh = scene->findComponent<MeshComponent>(entity);
        if (!mesh || !mesh->loaded || mesh->needReload) continue;
        auto existing = skinCaches.find(entity);
        if (enabled && existing != skinCaches.end() && !changed && !existing->second->dirty) continue;
        if (!enabled || !needsSkin(entity, *mesh)){
            if (existing == skinCaches.end()) continue;
            // Leave the current palette bound for any other pass (e.g. a probe).
            // A pose changed while culled must catch up even if animation stops.
            auto& cache = *existing->second;
            if (!cache.dirty){
                for (unsigned s = 0; s < mesh->numSubmeshes; ++s)
                    if (mesh->submeshes[s].cachedSkinVertices) bindSkinData(mesh->submeshes[s], skin.bonesBuffer, 0);
                cache.dirty = true;
            }
            if (!enabled) skinCaches.erase(existing);
            continue;
        }

        if (!skinningReady && !requested){
            requested = true;
            auto result = requestCompute(ShaderType::SKINNING_COMPUTE);
            if (result.state == ResourceLoadState::Finished)
                skinningReady = skinningProgram.create(result.data);
            skinningFailed = !skinningReady && result.state != ResourceLoadState::Loading &&
                result.state != ResourceLoadState::NotStarted;
        }
        if (!skinningReady) continue;
        auto& cache = skinCaches[entity];
        if (!cache) cache = std::make_shared<SkinCache>(*mesh);
        cache->dirty = false;
        for (auto& part : cache->parts){
            auto& sub = mesh->submeshes[part.submeshes.front()];
            if (part.failed) continue;
            if (!part.count && !part.prepare(*mesh, sub, skin.bonesMatrix.size())){
                part.failed = true;
            }else{
                Vector4 params(float(part.count), float(part.streams), 0, 0);
                part.failed = !skinningProgram.dispatch((part.count + 63) / 64, 1, 1,
                    {{"BindPose", &part.bindPose}, {"Bones", &skin.bonesBuffer}, {"Deformed", &part.deformed}},
                    {{"Skin", &params, sizeof(params)}});
            }
            for (auto index : part.submeshes){
                auto& target = mesh->submeshes[index];
                if (part.failed && target.cachedSkinVertices) bindSkinData(target, skin.bonesBuffer, 0);
                if (!part.failed && !target.cachedSkinVertices) bindSkinData(target, part.deformed, part.count);
            }
            if (part.failed){
                part.bindPose.destroyBuffer();
                part.deformed.destroyBuffer();
            }
        }
    }
}


// Uploads a terrain view's CDLOD node selection, before the first pass of the frame
// that draws it — the same rule as updateMeshBuffers. The depth and G-buffer passes
// draw the main camera's selection and take their instance count from the CPU-side
// buffer, so without this they would draw this frame's node count out of the previous
// frame's node data.
void RenderSystem::updateTerrainNodesBuffer(TerrainComponent& terrain, int viewIndex){
    if (!terrain.views[viewIndex].needUpdateNodesBuffer)
        return;

    for (int s = 0; s < 2; s++){
        terrain.views[viewIndex].nodesbuffer[s].getRender()->updateBuffer(terrain.views[viewIndex].nodesbuffer[s].getSize(), terrain.views[viewIndex].nodesbuffer[s].getData());
    }

    terrain.views[viewIndex].needUpdateNodesBuffer = false;
}

// unlit quads with vertex colors, nothing else per object
bool RenderSystem::canBatchSprite(const MeshComponent& mesh) const{
    constexpr uint64_t required = (1u << 0) | (1u << 10);
    constexpr uint64_t allowed = required | (1u << 1) | (1u << 5) | (1u << 11) | (1u << 12) | (1u << 24) | (1u << 25) | (1u << 29) | (1u << 30);

    // shader properties first, they rule out lit meshes
    const Submesh& submesh = mesh.submeshes[0];
    return (submesh.shaderProperties & required) == required && !(submesh.shaderProperties & ~allowed) &&
        mesh.loaded && !mesh.needReload && mesh.numSubmeshes == 1 && mesh.numExternalBuffers == 0 &&
        mesh.buffer.getCount() <= 4 && mesh.buffer.getData() && mesh.indices.getData() &&
        !submesh.needUpdateTexture && !submesh.lodData && batchesShader(submesh) && !samplesTarget(currentTarget, submesh);
}

// false when the mesh needs its own draw; culled sprites count as batched
bool RenderSystem::batchSprite(Entity entity, MeshComponent& mesh, Transform& transform, CameraComponent& camera, InstancedMeshComponent* instmesh, TerrainComponent* terrain, TilemapComponent* tilemap){
    // an opaque mesh in the depth prepass keeps its own transform, or its depth would not match
    if (instmesh || terrain || tilemap || !canBatchSprite(mesh) || (!mesh.transparent && spriteBatch.depthPrepass))
        return false;

    Submesh& submesh = mesh.submeshes[0];
    if ((transform.billboard && transform.fakeBillboard) || !hasAffineModel(transform))
        return false;

    // batched sprites skip drawMesh, so update values here
    writeParameters(mesh, scene);

    // an equal pipeline means the same shader, layout and blending
    const bool alphaMask = submesh.shaderProperties & (1u << 24);
    auto sharesState = [&](const MeshComponent& other){
        const Submesh& otherSubmesh = other.submeshes[0];
        return otherSubmesh.render.sharesState(submesh.render, spriteBatch.pipType) &&
            (!alphaMask || otherSubmesh.material.alphaCutoff == submesh.material.alphaCutoff) && sharesShaderValues(other, mesh);
    };

    if (!spriteBatch.items.empty()){
        // nothing to draw, and no reason to split the batch around it
        if (cullsBatch(mesh, nullptr) && !isInsideCamera(camera, mesh.worldAABB))
            return true;

        MeshComponent& first = *spriteBatch.items[0].mesh;
        const size_t batchVertices = (spriteBatch.items.size() == 1) ? first.buffer.getCount() : spriteBatch.vertices.size() / spriteBatch.layout.stride;
        if (!sharesState(first) || batchVertices + mesh.buffer.getCount() > std::numeric_limits<uint16_t>::max()){
            flushSpriteItems();
        }
    }

    // a sprite unlike the one drawn before it is drawn right away, so a batch starts on
    // the second sprite of a run and changing textures never wait for one
    if (spriteBatch.items.empty()){
        MeshComponent* previous = spriteBatch.previous;
        spriteBatch.previous = &mesh;
        if (!previous || !sharesState(*previous))
            return false;
        if (cullsBatch(mesh, nullptr) && !isInsideCamera(camera, mesh.worldAABB))
            return true;
        if (!getSpriteLayout(mesh, spriteBatch.layout))
            return false;
    }

    spriteBatch.items.push_back({entity, &mesh, &transform});
    if (spriteBatch.items.size() == 2){
        appendSpriteGeometry(spriteBatch.items[0]);
    }
    if (spriteBatch.items.size() >= 2){
        appendSpriteGeometry(spriteBatch.items.back());
    }

    return true;
}

// checks what an equal pipeline does not tell, and finds the attributes the batch rewrites
bool RenderSystem::getSpriteLayout(MeshComponent& mesh, SpriteLayout& layout) const{
    const Submesh& submesh = mesh.submeshes[0];
    if (submesh.primitiveType != PrimitiveType::TRIANGLES || !submesh.attributes.empty() || submesh.vertexCount == 0 ||
            submesh.material.baseColorTexture.isFramebuffer())
        return false;

    const Attribute* position = mesh.buffer.getAttribute(AttributeType::POSITION);
    const Attribute* texcoord = mesh.buffer.getAttribute(AttributeType::TEXCOORD1);
    const Attribute* color = mesh.buffer.getAttribute(AttributeType::COLOR);
    const Attribute* index = mesh.indices.getAttribute(AttributeType::INDEX);
    if (!position || !color || !index ||
            position->getDataType() != AttributeDataType::FLOAT || position->getElements() != 3 ||
            color->getDataType() != AttributeDataType::FLOAT || color->getElements() != 4 ||
            (texcoord && (texcoord->getDataType() != AttributeDataType::FLOAT || texcoord->getElements() != 2)) ||
            ((submesh.shaderProperties & (1u << 1)) && !texcoord) ||
            index->getDataType() != AttributeDataType::UNSIGNED_SHORT || index->getOffset() != 0 ||
            index->getCount() < submesh.vertexCount)
        return false;

    layout.stride = mesh.buffer.getStride();
    layout.positionOffset = position->getOffset();
    layout.colorOffset = color->getOffset();
    layout.texcoordOffset = texcoord ? (int)texcoord->getOffset() : -1;
    return true;
}

// the texture rect and material color become vertex data, the batch draws with neutral uniforms
void RenderSystem::bakeSpriteVertices(unsigned char* vertices, unsigned int count, const SpriteLayout& layout, const Submesh& submesh) const{
    const Rect& rect = submesh.textureRect;
    const Vector4& tint = submesh.material.baseColorFactor;

    for (unsigned int v = 0; v < count; v++, vertices += layout.stride){
        if (layout.texcoordOffset >= 0 && submesh.hasTextureRect){
            float uv[2];
            std::memcpy(uv, vertices + layout.texcoordOffset, sizeof(uv));
            uv[0] = uv[0] * rect.getWidth() + rect.getX();
            uv[1] = uv[1] * rect.getHeight() + rect.getY();
            std::memcpy(vertices + layout.texcoordOffset, uv, sizeof(uv));
        }

        float color[4];
        std::memcpy(color, vertices + layout.colorOffset, sizeof(color));
        color[0] *= tint.x;
        color[1] *= tint.y;
        color[2] *= tint.z;
        color[3] *= tint.w;
        std::memcpy(vertices + layout.colorOffset, color, sizeof(color));
    }
}

void RenderSystem::appendSpriteGeometry(const SpriteBatchItem& item){
    const MeshComponent& mesh = *item.mesh;
    const Submesh& submesh = mesh.submeshes[0];
    const Matrix4 model = getSnappedModel(item.entity, *item.transform, *spriteBatch.camera);
    const SpriteLayout& layout = spriteBatch.layout;

    const unsigned int count = mesh.buffer.getCount();
    const size_t start = spriteBatch.vertices.size();
    const uint16_t base = (uint16_t)(start / layout.stride);
    spriteBatch.vertices.resize(start + (size_t)count * layout.stride);
    unsigned char* vertices = spriteBatch.vertices.data() + start;
    std::memcpy(vertices, mesh.buffer.getData(), (size_t)count * layout.stride);
    bakeSpriteVertices(vertices, count, layout, submesh);

    for (unsigned int v = 0; v < count; v++){
        unsigned char* vertex = vertices + (size_t)v * layout.stride + layout.positionOffset;
        Vector3 position;
        std::memcpy(&position, vertex, sizeof(float) * 3);
        position = model * position;
        std::memcpy(vertex, &position, sizeof(float) * 3);
    }

    const uint16_t* indices = reinterpret_cast<const uint16_t*>(mesh.indices.getData());
    for (unsigned int i = 0; i < submesh.vertexCount; i++){
        spriteBatch.indices.push_back(base + indices[i]);
    }
}

// color and world space are already in the vertices
void RenderSystem::applySpriteBatchUniforms(ObjectRender& render, MeshComponent& mesh){
    Submesh& submesh = mesh.submeshes[0];
    if (hasFog){
        render.applyUniformBlock(submesh.slotFSFog, sizeof(fs_fog_t), &fs_fog);
        if (submesh.slotFSVolume >= 0){
            render.applyUniformBlock(submesh.slotFSVolume, sizeof(fs_volume), &fs_volume);
        }
    }

    if (submesh.hasTextureRect){
        Rect fullRect(0, 0, 1, 1);
        render.applyUniformBlock(submesh.slotVSSprite, sizeof(float) * 4, &fullRect);
    }

    float materialParams[8] = {
        1.0f, 1.0f, 1.0f, 1.0f,
        submesh.material.metallicFactor,
        submesh.material.roughnessFactor,
        submesh.material.alphaCutoff,
        0.0f
    };
    const bool alphaMask = submesh.shaderProperties & (1u << 24);
    applyMaterialParameters(render, submesh, materialParams, sizeof(float) * (alphaMask ? 8 : 4), effectView, passResolution);
    ShaderParameterBlock& paramsVS = submesh.paramsVS;
    if (paramsVS.slot != -1){
        paramsVS.writeVertexContext(effectView, Matrix4(), mesh.vertexOffsetMax);
        applyParameters(render, paramsVS, effectView, passResolution);
    }

    vs_pbr_t vsParams = {Matrix4(), Matrix4(), spriteBatch.camera->viewProjectionMatrix, pixelSnap};
    if (isRenderingFlipped(*spriteBatch.camera)){
        vsParams.mvpMatrix = Matrix4::scaleMatrix(Vector3(1, -1, 1)) * vsParams.mvpMatrix;
    }
    render.applyUniformBlock(submesh.slotVSParams, sizeof(vs_pbr_t), &vsParams);
}

bool RenderSystem::drawSpriteBatch(){
    const size_t vertexBytes = spriteBatch.vertices.size();
    const size_t indexBytes = spriteBatch.indices.size() * sizeof(uint16_t);
    auto vertexBuffer = BufferRender::transient(BufferType::VERTEX_BUFFER, vertexBytes, spriteBatch.vertices.data());
    auto indexBuffer = BufferRender::transient(BufferType::INDEX_BUFFER, indexBytes, spriteBatch.indices.data());
    if (!vertexBuffer.isCreated() || !indexBuffer.isCreated())
        return false;

    MeshComponent& mesh = *spriteBatch.items[0].mesh;
    ObjectRender& render = mesh.submeshes[0].render;
    if (!render.beginDraw(spriteBatch.pipType))
        return false;

    writeParameters(mesh, scene);
    applySpriteBatchUniforms(render, mesh);
    addFogSky(render, mesh.submeshes[0]);

    render.replaceVertexBuffer(mesh.buffer.getRender(), &vertexBuffer, 0);
    render.setIndexBuffer(&indexBuffer, 0);
    render.draw(0, (unsigned int)spriteBatch.indices.size(), 1);
    render.replaceVertexBuffer(mesh.buffer.getRender(), mesh.buffer.getRender());
    render.resetIndexBuffer();

    return true;
}

void RenderSystem::flushSpriteItems(){
    if (spriteBatch.items.empty())
        return;

    if (spriteBatch.items.size() == 1 || !drawSpriteBatch()){
        const bool active = spriteBatch.active;
        spriteBatch.active = false;
        for (const SpriteBatchItem& item : spriteBatch.items){
            drawMesh(item.entity, *item.mesh, *item.transform, *spriteBatch.camera, *spriteBatch.cameraTransform, spriteBatch.pipType, nullptr, nullptr, nullptr);
        }
        spriteBatch.active = active;
    }

    spriteBatch.items.clear();
    spriteBatch.vertices.clear();
    spriteBatch.indices.clear();
}

// draws everything batched so far, before any other draw
void RenderSystem::flushSpriteBatch(){
    flushSpriteItems();
    flushSpriteSegment();
}

void RenderSystem::updateSpriteBatch(Entity entity){
    if (!isSpriteSettled(entity))
        return;

    // one written every few frames keeps the per-frame batch for a while instead
    SettleWait& wait = settleWaits[entity];
    if (spriteUpdates - settledSprites[settledIndex(entity)].settledAt < SPRITE_SETTLE_HOLD){
        wait.length = std::min(std::max(wait.length * 2, SPRITE_SETTLE_WAIT), SPRITE_SETTLE_WAIT_MAX);
    }else{
        wait.length = 0;
    }
    wait.until = spriteUpdates + wait.length;
    unsettleSprite(entity);
}

// Frames draw a settled sprite from its copy until SpriteComponent::needUpdateBatch or a component
// change drops it; only the transform is followed
void RenderSystem::settleSprite(Entity entity, Signature signature, MeshComponent& mesh, const Transform& transform){
    if (isSpriteSettled(entity) || !signature.test(scene->getComponentId<SpriteComponent>()) ||
            (signature & spriteLoopComponents).any() || transform.billboard || !hasAffineModel(transform))
        return;
    if (!settleWaits.empty()){
        auto wait = settleWaits.find(entity);
        if (wait != settleWaits.end() && spriteUpdates < wait->second.until)
            return;
    }
    // shader file sprites batch without settling
    if (mesh.submeshes[0].customShaderId != 0 || mesh.needUpdateBuffer || !canBatchSprite(mesh))
        return;

    const Submesh& submesh = mesh.submeshes[0];
    const unsigned int vertexCount = mesh.buffer.getCount();
    SpriteLayout layout;
    if (!getSpriteLayout(mesh, layout) || layout.stride * 4 > sizeof(SettledSprite::vertices) ||
            submesh.vertexCount > sizeof(SettledSprite::indices) / sizeof(uint16_t))
        return;

    SettledSprite sprite;
    sprite.entity = entity;
    sprite.settledAt = spriteUpdates;
    sprite.vertexCount = vertexCount;
    sprite.indexCount = submesh.vertexCount;
    SettledBounds bounds;
    bounds.culls = mesh.worldAABB != AABB::ZERO;
    std::memcpy(sprite.vertices, mesh.buffer.getData(), (size_t)vertexCount * layout.stride);
    bakeSpriteVertices(sprite.vertices, vertexCount, layout, submesh);
    std::memcpy(sprite.indices, mesh.indices.getData(), sizeof(uint16_t) * submesh.vertexCount);
    for (unsigned int v = 0; v < vertexCount; v++){
        std::memcpy(sprite.positions[v], sprite.vertices + (size_t)v * layout.stride + layout.positionOffset, sizeof(sprite.positions[v]));
    }

    // sprites with equal keys draw the same way, so a run of them is one batch
    const bool alphaMask = submesh.shaderProperties & (1u << 24);
    const float cutoff = alphaMask ? submesh.material.alphaCutoff : 0.0f;
    uint32_t cutoffBits;
    std::memcpy(&cutoffBits, &cutoff, sizeof(cutoffBits));
    std::vector<uint32_t> key;
    key.reserve(96); // the pipelines, views, samplers and offsets getStateKey adds
    key.insert(key.end(), {cutoffBits, layout.stride, (uint32_t)layout.positionOffset,
        (uint32_t)layout.colorOffset, (uint32_t)(layout.texcoordOffset + 1)});
    submesh.render.getStateKey(key);

    auto it = spriteStateOf.find(key);
    if (it == spriteStateOf.end()){
        uint32_t state = (uint32_t)spriteStates.size();
        if (!freeSpriteStates.empty()){
            state = freeSpriteStates.back();
            freeSpriteStates.pop_back();
        }else{
            spriteStates.emplace_back();
        }
        spriteStates[state].key = key;
        spriteStates[state].layout = layout;
        it = spriteStateOf.emplace(std::move(key), state).first;
    }
    sprite.state = it->second;
    spriteStates[sprite.state].sprites++;
    placeSettledSprite(sprite, bounds, transform);

    setSettledIndex(entity, (int)settledSprites.size());
    settledSprites.push_back(sprite);
    settledBounds.push_back(bounds);
    settledSnaps.emplace_back();
}

void RenderSystem::unsettleSprite(Entity entity){
    if (!isSpriteSettled(entity))
        return;

    const int index = settledIndex(entity);
    const uint32_t stateIndex = settledSprites[index].state;
    SpriteState& state = spriteStates[stateIndex];
    if (--state.sprites == 0){
        spriteStateOf.erase(state.key);
        state.key.clear();
        freeSpriteStates.push_back(stateIndex);
    }

    if (index != (int)settledSprites.size() - 1){
        settledSprites[index] = settledSprites.back();
        settledBounds[index] = settledBounds.back();
        settledSnaps[index] = settledSnaps.back();
        setSettledIndex(settledSprites[index].entity, index);
    }
    settledSprites.pop_back();
    settledBounds.pop_back();
    settledSnaps.pop_back();
    setSettledIndex(entity, -1);

    // a draw of its own needs the MVP the batch did without. A billboard that turns gets it from
    // the update loop, which has the index updateMVP walks its children from
    const Entity cameraEntity = scene->getRenderCamera();
    CameraComponent* camera = scene->findComponent<CameraComponent>(cameraEntity);
    Transform* cameraTransform = scene->findComponent<Transform>(cameraEntity);
    Transform* transform = scene->findComponent<Transform>(entity);
    if (transform && transform->billboard && !transform->fakeBillboard){
        transform->needUpdate = true;
    }else if (camera && cameraTransform && transform){
        updateMVP(scene->getComponentArray<Transform>()->getIndex(entity), *transform, *camera, *cameraTransform);
    }
}

void RenderSystem::unsettleSprites(){
    while (!settledSprites.empty()){
        unsettleSprite(settledSprites.back().entity);
    }
    spriteStates.clear();
    freeSpriteStates.clear();
}

void RenderSystem::setSettledIndex(Entity entity, int index){
    if (index >= 0){
        settledIndices.set(entity, (size_t)index);
    }else{
        settledIndices.erase(entity);
    }
}

// world positions and bounds, redone when the transform changes; a settled sprite has an
// affine model matrix, so w is 1
void RenderSystem::placeSettledSprite(SettledSprite& sprite, SettledBounds& bounds, const Transform& transform){
    const SpriteLayout& layout = spriteStates[sprite.state].layout;
    // copied, so the vertex writes need no reload of it
    float model[16];
    std::memcpy(model, (const float*)transform.modelMatrix, sizeof(model));
    float lo[3] = {FLT_MAX, FLT_MAX, FLT_MAX};
    float hi[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
    unsigned char* vertex = sprite.vertices + layout.positionOffset;
    for (unsigned int v = 0; v < sprite.vertexCount; v++, vertex += layout.stride){
        const float* local = sprite.positions[v];
        const float world[3] = {
            local[0] * model[0] + local[1] * model[4] + local[2] * model[8] + model[12],
            local[0] * model[1] + local[1] * model[5] + local[2] * model[9] + model[13],
            local[0] * model[2] + local[1] * model[6] + local[2] * model[10] + model[14]};
        std::memcpy(vertex, world, sizeof(world));
        for (int a = 0; a < 3; a++){
            lo[a] = std::min(lo[a], world[a]);
            hi[a] = std::max(hi[a], world[a]);
        }
    }
    std::memcpy(bounds.lo, lo, sizeof(lo));
    std::memcpy(bounds.hi, hi, sizeof(hi));
    bounds.cullFrustum = 0;
    bounds.snapped = false;
}

// a 2D camera has its planes along the axes
void RenderSystem::updateAxisPlanes(const CameraComponent& camera){
    spriteBatch.hasAxisPlanes = false;
    if (camera.farClip == 0)
        return;
    for (int p = 0; p < 6; p++){
        const Plane& plane = camera.frustumPlanes[p];
        const float n[3] = {plane.normal.x, plane.normal.y, plane.normal.z};
        if ((n[0] != 0.0f) + (n[1] != 0.0f) + (n[2] != 0.0f) != 1)
            return;
        const int axis = (n[0] != 0.0f) ? 0 : (n[1] != 0.0f) ? 1 : 2;
        spriteBatch.axisPlanes[p] = {axis, n[axis], plane.d};
    }
    spriteBatch.hasAxisPlanes = true;
}

// copies the sprite into the segment drawn at the next flush
void RenderSystem::drawSettledSprite(int settled, size_t index, const Transform& transform){
    // sprites batched from their meshes come first, and the next one starts its own run
    flushSpriteItems();
    spriteBatch.previous = nullptr;

    SettledBounds& bounds = settledBounds[settled];
    if (bounds.culls){
        if (bounds.cullFrustum != spriteBatch.frustum){
            if (spriteBatch.hasAxisPlanes){
                // isInsideFrustum with the zero terms left out, same result
                bool outside = false;
                for (const AxisPlane& plane : spriteBatch.axisPlanes){
                    const int a = plane.axis;
                    const float distance = plane.normal * ((bounds.hi[a] + bounds.lo[a]) * 0.5f) + plane.d;
                    outside |= distance < -fabsf(plane.normal * ((bounds.hi[a] - bounds.lo[a]) * 0.5f));
                }
                bounds.inside = !outside;
            }else{
                bounds.inside = isInsideFrustum(*spriteBatch.camera, bounds.lo, bounds.hi);
            }
            bounds.cullFrustum = spriteBatch.frustum;
        }
        if (!bounds.inside)
            return;
    }

    const SettledSprite& sprite = settledSprites[settled];
    // a run draws one state from at most 65536 vertices
    const SpriteLayout& layout = spriteStates[sprite.state].layout;
    const size_t start = spriteSegment.vertices.size();
    if (spriteSegment.runs.empty() || spriteSegment.runs.back().state != sprite.state ||
            (start - spriteSegment.runs.back().vertexStart) / layout.stride + sprite.vertexCount > 65536){
        spriteSegment.runs.push_back({sprite.entity, sprite.state, start, spriteSegment.indices.size(), 0});
    }
    SpriteRun& run = spriteSegment.runs.back();
    spriteSegment.vertices.insert(spriteSegment.vertices.end(), sprite.vertices, sprite.vertices + (size_t)sprite.vertexCount * layout.stride);

    // whole pixels for this camera, the copy stays exact
    const CameraComponent& camera = *spriteBatch.camera;
    if (snapsTransforms(camera)){
        const Vector2 pixel = snapPixel(camera);
        SettledSnap& snap = settledSnaps[settled];
        if (!bounds.snapped || snap.pixel != pixel || snap.right != camera.worldRight || snap.up != camera.worldUp){
            snap = {getSnapOffset(sprite.entity, transform, camera), pixel, camera.worldRight, camera.worldUp};
            bounds.snapped = true;
        }
        const Vector3& offset = snap.offset;
        unsigned char* vertex = spriteSegment.vertices.data() + start + layout.positionOffset;
        for (unsigned int v = 0; v < sprite.vertexCount; v++, vertex += layout.stride){
            float position[3];
            std::memcpy(position, vertex, sizeof(position));
            position[0] += offset.x;
            position[1] += offset.y;
            position[2] += offset.z;
            std::memcpy(vertex, position, sizeof(position));
        }
    }

    const uint16_t base = (uint16_t)((start - run.vertexStart) / layout.stride);
    const size_t first = spriteSegment.indices.size();
    spriteSegment.indices.insert(spriteSegment.indices.end(), sprite.indices, sprite.indices + sprite.indexCount);
    for (size_t i = first; i < spriteSegment.indices.size(); i++){
        spriteSegment.indices[i] += base;
    }
    run.indexCount += sprite.indexCount;
    spriteSegment.sprites.push_back({index, sprite.entity});
}

// One upload for the settled sprites drawn since the last other draw. A run that keeps the
// pipeline of the one before only rebinds, so a texture change costs a draw and nothing more.
void RenderSystem::flushSpriteSegment(){
    if (spriteSegment.runs.empty())
        return;

    const size_t vertexBytes = spriteSegment.vertices.size();
    const size_t indexBytes = spriteSegment.indices.size() * sizeof(uint16_t);
    auto vertexBuffer = BufferRender::transient(BufferType::VERTEX_BUFFER, vertexBytes, spriteSegment.vertices.data());
    auto indexBuffer = BufferRender::transient(BufferType::INDEX_BUFFER, indexBytes, spriteSegment.indices.data());
    if (!vertexBuffer.isCreated() || !indexBuffer.isCreated()){
        auto transforms = scene->getComponentArray<Transform>();
        const bool active = spriteBatch.active;
        spriteBatch.active = false;
        for (const auto& [index, entity] : spriteSegment.sprites){
            Transform& transform = transforms->getComponentFromIndex(index);
            updateMVP(index, transform, *spriteBatch.camera, *spriteBatch.cameraTransform);
            drawMesh(entity, scene->getComponent<MeshComponent>(entity), transform, *spriteBatch.camera, *spriteBatch.cameraTransform, spriteBatch.pipType, nullptr, nullptr, nullptr);
        }
        spriteBatch.active = active;
    }else{
        const ObjectRender* previous = nullptr;
        uint32_t previousCutoff = 0;
        for (const SpriteRun& run : spriteSegment.runs){
            MeshComponent& mesh = scene->getComponent<MeshComponent>(run.entity);
            ObjectRender& render = mesh.submeshes[0].render;
            const uint32_t cutoff = spriteStates[run.state].key[0];

            // uniforms stay applied while the pipeline does
            if (!previous || !render.sharesPipeline(*previous, spriteBatch.pipType) || cutoff != previousCutoff){
                previous = nullptr;
                if (!render.beginDraw(spriteBatch.pipType))
                    continue;
                applySpriteBatchUniforms(render, mesh);
            }
            previous = &render;
            previousCutoff = cutoff;
            // textures are each sprite's own, whatever pipeline it shares
            addFogSky(render, mesh.submeshes[0]);

            render.replaceVertexBuffer(mesh.buffer.getRender(), &vertexBuffer, run.vertexStart);
            render.setIndexBuffer(&indexBuffer, run.indexStart * sizeof(uint16_t));
            render.draw(0, run.indexCount, 1);
            render.replaceVertexBuffer(mesh.buffer.getRender(), mesh.buffer.getRender());
            render.resetIndexBuffer();
        }
    }

    spriteSegment.vertices.clear();
    spriteSegment.indices.clear();
    spriteSegment.runs.clear();
    spriteSegment.sprites.clear();
}

bool RenderSystem::drawMesh(Entity entity, MeshComponent& mesh, Transform& transform, CameraComponent& camera, Transform& camTransform, PipelineType pipType, InstancedMeshComponent* instmesh, TerrainComponent* terrain, TilemapComponent* tilemap, int terrainView, int instanceView, const LodView* lodView){
    if (spriteBatch.active){
        flushSpriteSegment();
        if (batchSprite(entity, mesh, transform, camera, instmesh, terrain, tilemap))
            return true;
        flushSpriteBatch();
    }

    if (mesh.loaded && !mesh.needReload){

        if (terrain && terrain->needUpdateTexture){
            return false;
        }

        if (cullsBatch(mesh, instmesh) && !isInsideCamera(camera, mesh.worldAABB)) {
            return false;
        }

        // Buffers already uploaded this frame by updateInstanceBuffers().
        MeshDraw draw;
        if (!selectMeshDraw(mesh, transform, instmesh, terrain || tilemap, instanceView, lodView, draw)){
            return false;
        }
        unsigned int instanceCount = draw.instanceCount;

        writeParameters(mesh, scene);


        for (int i = 0; i < mesh.numSubmeshes; i++){
            // an indexed submesh without indices has nothing to draw (a tilemap rect
            // with no tile placed on it). Its texture state is cleared here because
            // gaining indices always reloads the mesh, which reloads the textures.
            if (mesh.submeshes[i].vertexCount == 0){
                mesh.submeshes[i].needUpdateTexture = false;
                continue;
            }

            // per-chunk culling: skip the submesh entirely when no chunk is visible
            if (tilemap && !selectTilemapChunks(*tilemap, i, camera.farClip, camera.frustumPlanes))
                continue;

            ObjectRender& render = mesh.submeshes[i].render;

            if (terrain){
                instanceCount = terrain->views[terrainView].nodesbuffer[i].getCount();
                // swap in this view's node instance buffer (no-op for view 0)
                render.replaceVertexBuffer(terrain->views[0].nodesbuffer[i].getRender(), terrain->views[terrainView].nodesbuffer[i].getRender());
            }

            bool needUpdateFramebuffer = checkPBRFrabebufferUpdate(mesh.submeshes[i].material);

            if (mesh.submeshes[i].needUpdateTexture && changesVariant(mesh, i, terrain)){
                mesh.needReload = true;
                return false;
            }

            if (mesh.submeshes[i].needUpdateTexture || needUpdateFramebuffer){
                updateMaterialTextures(mesh, mesh.submeshes[i], terrain != NULL);
            }

            if (mesh.submeshes[i].hideUntilTexture)
                continue;

            if (samplesTarget(currentTarget, mesh.submeshes[i]))
                continue;

            if (!render.beginDraw(pipType)){
                mesh.needReload = true;
                return false;
            }

            if (mesh.submeshes[i].hasIBL){
                TextureRender* probeTexture = &emptyCubeBlack;
                // Probe assignment is per renderable. Its bounds center is a
                // better representative point than the entity origin for meshes
                // whose geometry is offset in local space.
                Vector3 probeSamplePosition = meshBoundsCenter(mesh, transform);
                selectReflectionProbe(probeSamplePosition, fs_reflection_probe, probeTexture);
                ShaderData& probeShaderData = mesh.submeshes[i].shader.get()->shaderData;
                addSkyEnvironment(render, probeShaderData);
                render.addTexture(probeShaderData.getTextureIndex(TextureShaderType::REFLECTIONPROBE), ShaderStageType::FRAGMENT, probeTexture);
                if (mesh.submeshes[i].slotFSReflectionProbe != -1){
                    render.applyUniformBlock(mesh.submeshes[i].slotFSReflectionProbe, sizeof(fs_reflection_probe_t), &fs_reflection_probe);
                }
            }

            if (hasFog){
                if (!mesh.submeshes[i].hasIBL)
                    addFogSky(render, mesh.submeshes[i]);
                render.applyUniformBlock(mesh.submeshes[i].slotFSFog, sizeof(fs_fog_t), &fs_fog);
                if (mesh.submeshes[i].slotFSVolume >= 0){
                    render.applyUniformBlock(mesh.submeshes[i].slotFSVolume, sizeof(fs_volume), &fs_volume);
                }
            }

            if (mesh.submeshes[i].slotFSMirror != -1){
                render.applyUniformBlock(mesh.submeshes[i].slotFSMirror, sizeof(float) * 16, &mesh.mirrorViewProjection);
            }

            // a submesh is lit (uses the lighting block + full PBR params) unless it
            // was compiled as MATERIAL_UNLIT (property bit 0, or an unlit shader file)
            bool submeshLit = !(mesh.submeshes[i].shaderProperties & (1u << 0)) &&
                !(mesh.submeshes[i].shader->shaderData.flags & ShaderFlag_Unlit);

            if (submeshLit){
                ShaderData& lightingShaderData = mesh.submeshes[i].shader.get()->shaderData;
                loadSpotMaskTexture(lightingShaderData, render);
                render.applyUniformBlock(mesh.submeshes[i].slotFSLighting, sizeof(fs_lighting_t), &fs_lighting);
                if (mesh.submeshes[i].slotFSClusters >= 0){
                    render.addTexture(mesh.submeshes[i].clusterTextureSlot, ShaderStageType::FRAGMENT,
                                      clusterLights.params.w > 0 ? &clusterMask : &emptyWhite);
                    render.addTexture(mesh.submeshes[i].clusterDataSlot, ShaderStageType::FRAGMENT,
                                      clusterLights.params.w > 0 ? &clusterData : &emptyWhite);
                    render.applyUniformBlock(mesh.submeshes[i].slotFSClusters, offsetof(ClusterLights, table), &clusterLights);
                }
                if (hasShadows && (mesh.submeshes[i].shaderProperties & (1u << 4))){
                    render.applyUniformBlock(mesh.submeshes[i].slotFSShadows, mesh.submeshes[i].sizeFSShadows, &fs_shadows);
                }
                // USE_GTAO (property bit 21): bind the screen-space AO texture for
                // this view (blurred AO for the main camera, empty white otherwise)
                if (mesh.submeshes[i].shaderProperties & (1u << 21)){
                    ShaderData& gtaoShaderData = mesh.submeshes[i].shader.get()->shaderData;
                    render.addTexture(gtaoShaderData.getTextureIndex(TextureShaderType::GTAOTEXTURE), ShaderStageType::FRAGMENT,
                                      currentGTAOTexture ? currentGTAOTexture : &emptyWhite);
                }
            }
            // the scene behind it, neutral where this camera has none
            if (mesh.submeshes[i].slotSceneColor.first != -1)
                render.addTexture(mesh.submeshes[i].slotSceneColor, ShaderStageType::FRAGMENT, currentSceneCopy ? currentSceneCopy : &emptyBlack);
            if (mesh.submeshes[i].slotSceneDepth.first != -1)
                render.addTexture(mesh.submeshes[i].slotSceneDepth, ShaderStageType::FRAGMENT, currentSceneDepthTexture ? currentSceneDepthTexture : &emptyWhite);

            // USE_LIGHT2D (property bit 22): dedicated 2D light path; composes with
            // both unlit (sprites) and lit submeshes, so it is applied independently
            if (mesh.submeshes[i].shaderProperties & (1u << 22)){
                render.applyUniformBlock(mesh.submeshes[i].slotFSLighting2D, sizeof(fs_lighting2d_t), &fs_lighting2d);
            }

            if (mesh.submeshes[i].hasTextureRect){
                render.applyUniformBlock(mesh.submeshes[i].slotVSSprite, sizeof(float) * 4, drawnRect(mesh.submeshes[i], mesh.submeshes[i].needUpdateTexture));
            }

            if (mesh.submeshes[i].hasSkinning){
                applySkinningUniform(render, mesh.submeshes[i].slotVSSkinning, mesh, mesh.submeshes[i]);
            }

            if (mesh.submeshes[i].hasMorphTarget){
                if (!mesh.submeshes[i].hasMorphNormal && !mesh.submeshes[i].hasMorphTangent){
                    render.applyUniformBlock(mesh.submeshes[i].slotVSMorphTarget, sizeof(float) * MAX_MORPHTARGETS, &mesh.morphWeights);
                }else{
                    render.applyUniformBlock(mesh.submeshes[i].slotVSMorphTarget, sizeof(float) * MAX_MORPHTARGETS / 2, &mesh.morphWeights);
                }
            }

            // Unlit alpha-mask variants include the metallic/roughness padding
            // and alphaCutoff from the shared CPU material prefix.
            const unsigned int paramsSize = sizeof(float) * (submeshLit ? 12 : ((mesh.submeshes[i].shaderProperties & (1u << 24)) ? 8 : 4));
            applyMaterialParameters(render, mesh.submeshes[i], &mesh.submeshes[i].material, paramsSize, effectView, passResolution);

            if (mesh.submeshes[i].slotVSFade != -1 && instmesh){
                applyInstanceFadeUniform(render, mesh.submeshes[i].slotVSFade, *instmesh);
            }

            applyVertexParameters(render, mesh.submeshes[i].paramsVS, mesh, transform, effectView, passResolution);

            if (mesh.submeshes[i].slotFSTexCoordSets != -1){
                // per-texture UV set selector (0 = a_texcoord1, 1 = a_texcoord2):
                // set0 = baseColor, metallicRoughness, occlusion, emissive; set1.x = normal
                const Material& mat = mesh.submeshes[i].material;
                int32_t texCoordSets[8] = {
                    mat.baseColorTexCoord, mat.metallicRoughnessTexCoord, mat.occlusionTexCoord, mat.emissiveTexCoord,
                    mat.normalTexCoord, 0, 0, 0
                };
                render.applyUniformBlock(mesh.submeshes[i].slotFSTexCoordSets, sizeof(texCoordSets), &texCoordSets);
            }

            if (terrain){
                // morph from this view's eye position (paired with its node selection)
                terrain->eyePos = terrain->views[terrainView].nodesEyePos;
                render.applyUniformBlock(mesh.submeshes[i].slotVSTerrain, sizeof(float) * 8, &(terrain->eyePos));
                applyTerrainLayersUniform(render, mesh.submeshes[i].slotFSTerrainLayers, entity, *terrain);
            }

            //model, normal and mvp matrix
            vs_pbr_t vsParams = {transform.modelMatrix, transform.normalMatrix, transform.modelViewProjectionMatrix, pixelSnap};
            render.applyUniformBlock(mesh.submeshes[i].slotVSParams, sizeof(vs_pbr_t), &vsParams);

            // after the textures of this pass
            if (mesh.submeshes[i].needUpdateTexture && !keepsTexture(render, currentTarget))
                continue;

            if (tilemap && !tilemapDrawRanges.empty()){
                if (instmesh){
                    bindInstances(render, *instmesh, instanceView, draw.instanceFirst);
                }
                for (const TilemapDrawRange& range : tilemapDrawRanges){
                    render.draw(range.offset, range.count, instanceCount);
                }
            }else{
                drawSubmeshGeometry(render, mesh, i, instmesh, instanceView, draw.lod, instanceCount);
            }
        }
    }

    return true;
}

bool RenderSystem::drawMeshDepth(MeshComponent& mesh, Transform& transform, const float cameraFar, const Plane frustumPlanes[6], vs_depth_t vsDepthParams, InstancedMeshComponent* instmesh, TerrainComponent* terrain, TilemapComponent* tilemap, bool forDepthPrePass, PipelineType pipelineType, int instanceView, const LodView* lodView){
    // shadow passes only draw casters; the depth pre-pass draws every opaque mesh
    if (mesh.loaded && !mesh.needReload && (mesh.castShadows || forDepthPrePass)){

        if (terrain && terrain->needUpdateTexture){
            return false;
        }

        if (cullsBatch(mesh, instmesh) && !isInsideCamera(cameraFar, frustumPlanes, mesh.worldAABB)) {
            return false;
        }

        MeshDraw draw;
        if (!selectMeshDraw(mesh, transform, instmesh, terrain || tilemap, instanceView, lodView, draw)){
            return false;
        }
        unsigned int instanceCount = draw.instanceCount;

        writeParameters(mesh, scene);


        for (int i = 0; i < mesh.numSubmeshes; i++){
            if (mesh.submeshes[i].vertexCount == 0){
                mesh.submeshes[i].needUpdateDepthTexture = false;
                continue;
            }

            if (tilemap && !selectTilemapChunks(*tilemap, i, cameraFar, frustumPlanes))
                continue;

            ObjectRender& depthRender = mesh.submeshes[i].depthRender;

            if (mesh.submeshes[i].needUpdateDepthTexture && !waitsTextures(mesh.submeshes[i])){
                ShaderData& depthShaderData = mesh.submeshes[i].depthShader.get()->shaderData;
                const bool depthTexture = mesh.submeshes[i].depthShaderProperties & (1u << 0);
                if ((!depthTexture || loadDepthTexture(mesh.submeshes[i].material, depthShaderData, mesh.submeshes[i].depthRender, terrain != NULL)) &&
                        loadShaderTextures(mesh.submeshes[i].material.shaderTextures, depthShaderData, mesh.submeshes[i].depthRender)){
                    mesh.submeshes[i].needUpdateDepthTexture = false;
                }
            }

            if (mesh.submeshes[i].hideUntilTexture || (mesh.submeshes[i].needUpdateDepthTexture && !keepsTexture(depthRender, currentTarget)))
                continue;

            // the prepass draws into the color target, and only what the color pass draws
            if ((pipelineType == PIP_ZPREPASS || pipelineType == PIP_ZPREPASS_RTT) &&
                    (samplesTarget(currentTarget, mesh.submeshes[i]) || samplesTarget(currentTarget, mesh.submeshes[i], true)))
                continue;

            if (!depthRender.beginDraw(pipelineType)){
                mesh.needReload = true;
                return false;
            }

            const int terrainView = forDepthPrePass ? 0 : TERRAIN_SHADOW_VIEW;
            if (terrain){
                instanceCount = terrain->views[terrainView].nodesbuffer[i].getCount();
                depthRender.replaceVertexBuffer(terrain->views[0].nodesbuffer[i].getRender(), terrain->views[terrainView].nodesbuffer[i].getRender());
            }

            //model, mvp matrix
            depthRender.applyUniformBlock(mesh.submeshes[i].slotVSDepthParams, std::min((unsigned int)sizeof(vs_depth_t), mesh.submeshes[i].sizeVSDepthParams), &vsDepthParams);

            if (mesh.submeshes[i].slotVSDepthFade != -1 && instmesh){
                applyInstanceFadeUniform(depthRender, mesh.submeshes[i].slotVSDepthFade, *instmesh);
            }
            depthRender.applyUniformBlock(mesh.submeshes[i].slotVSDepthSprite, sizeof(float) * 4, drawnRect(mesh.submeshes[i], mesh.submeshes[i].needUpdateDepthTexture));

            if (mesh.submeshes[i].depthParamsVS.slot != -1 || mesh.submeshes[i].depthParamsFS.slot != -1){
                ShaderEffectView passView = effectView;
                passView.pass = forDepthPrePass ? ShaderPass::DEPTH : ShaderPass::SHADOW;
                // depth offsets move what the camera sees, not the shadows
                if (!forDepthPrePass)
                    passView.depthProjection = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
                // only the prepass draws with the color pass's matrix
                if (pipelineType != PIP_ZPREPASS && pipelineType != PIP_ZPREPASS_RTT)
                    passView.flipY = false;

                applyVertexParameters(depthRender, mesh.submeshes[i].depthParamsVS, mesh, transform, passView, passResolution);
                // shadow maps keep the whole silhouette unless the shader asks
                const bool coverageShadows = mesh.submeshes[i].depthShader->shaderData.flags & ShaderFlag_CoverageShadows;
                applyFragmentParameters(depthRender, mesh.submeshes[i].depthParamsFS, passView, passResolution, forDepthPrePass || coverageShadows);
            }

            if (mesh.submeshes[i].slotFSDepthMaterial != -1){
                const Material& material = mesh.submeshes[i].material;
                // factors for a surface hook, none when unlit
                const bool unlit = drawsUnlit(mesh.submeshes[i]);
                Vector4 depthMaterial[4] = {Vector4(material.baseColorFactor.w, material.alphaCutoff, 0.0f, 0.0f), material.baseColorFactor,
                    unlit ? Vector4(0.0f, 1.0f, 1.0f, 0.0f) : Vector4(material.metallicFactor, material.roughnessFactor, 0.0f, 0.0f),
                    unlit ? Vector4(0.0f, 0.0f, 0.0f, 0.0f) : Vector4(material.emissiveFactor.x, material.emissiveFactor.y, material.emissiveFactor.z, 0.0f)};
                depthRender.applyUniformBlock(mesh.submeshes[i].slotFSDepthMaterial, std::min((unsigned int)sizeof(depthMaterial), mesh.submeshes[i].sizeFSDepthMaterial), depthMaterial);
            }

            if (mesh.submeshes[i].hasSkinning){
                applySkinningUniform(depthRender, mesh.submeshes[i].slotVSDepthSkinning, mesh, mesh.submeshes[i]);
            }
            if (mesh.submeshes[i].hasMorphTarget){
                if (!mesh.submeshes[i].hasMorphNormal && !mesh.submeshes[i].hasMorphTangent){
                    depthRender.applyUniformBlock(mesh.submeshes[i].slotVSDepthMorphTarget, sizeof(float) * MAX_MORPHTARGETS, &mesh.morphWeights);
                }else{
                    depthRender.applyUniformBlock(mesh.submeshes[i].slotVSDepthMorphTarget, sizeof(float) * MAX_MORPHTARGETS / 2, &mesh.morphWeights);
                }
            }

            if (terrain){
                terrain->eyePos = terrain->views[terrainView].nodesEyePos;
                depthRender.applyUniformBlock(mesh.submeshes[i].slotVSDepthTerrain, sizeof(float) * 8, &(terrain->eyePos));
            }

            if (tilemap && !tilemapDrawRanges.empty()){
                if (instmesh){
                    bindInstances(depthRender, *instmesh, instanceView, draw.instanceFirst);
                }
                for (const TilemapDrawRange& range : tilemapDrawRanges){
                    depthRender.draw(range.offset, range.count, instanceCount);
                }
            }else{
                drawSubmeshGeometry(depthRender, mesh, i, instmesh, instanceView, draw.lod, instanceCount);
            }
        }
    }

    return true;
}

void RenderSystem::loadGTAO(){
    if (gtaoLoaded)
        return;

    // the GTAO fullscreen shaders may still be building (async in the editor)
    gtaoShader = requestShader(ShaderType::GTAO, 0);
    gtaoBlurShader = requestShader(ShaderType::GTAO_BLUR, 0);
    if (!gtaoShader || !gtaoShader->isCreated() || !gtaoBlurShader || !gtaoBlurShader->isCreated())
        return;

    // fullscreen GTAO pass (vertexless: no attributes added)
    gtaoRender.beginLoad(PrimitiveType::TRIANGLES);
    gtaoRender.setShader(gtaoShader.get());
    gtaoSlotParams = gtaoShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::GTAO_FS_PARAMS);
    if (!gtaoRender.endLoad(PIP_RTT_NOBLEND, false, true, CullingMode::BACK, WindingOrder::CCW))
        return;

    // fullscreen blur pass
    gtaoBlurRender.beginLoad(PrimitiveType::TRIANGLES);
    gtaoBlurRender.setShader(gtaoBlurShader.get());
    gtaoBlurSlotParams = gtaoBlurShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::GTAO_BLUR_FS_PARAMS);
    if (!gtaoBlurRender.endLoad(PIP_RTT_NOBLEND, false, true, CullingMode::BACK, WindingOrder::CCW))
        return;

    gtaoLoaded = true;
}

void RenderSystem::destroyGTAO(){
    if (gtaoLoaded){
        gtaoRender.destroy();
        gtaoBlurRender.destroy();
    }
    if (gtaoShader){
        gtaoShader.reset();
        ShaderPool::remove(ShaderType::GTAO, 0);
    }
    if (gtaoBlurShader){
        gtaoBlurShader.reset();
        ShaderPool::remove(ShaderType::GTAO_BLUR, 0);
    }

    gtaoBlurCompute.destroy();
    gtaoComputeReady = gtaoComputeFailed = false;
    gtaoBlurImage.destroyTexture();
    depthPrePassFramebuffer.destroy();
    gtaoFramebuffer.destroy();
    gtaoBlurFramebuffer.destroy();

    gtaoWidth = 0;
    gtaoHeight = 0;
    gtaoSlotParams = -1;
    gtaoBlurSlotParams = -1;
    gtaoLoaded = false;
    currentGTAOTexture = NULL;
}

// depth pre-pass target, for GTAO and scene depth without SSR
bool RenderSystem::ensureDepthPrePassFramebuffer(unsigned int width, unsigned int height){
    if (width == 0 || height == 0)
        return false;

    if (depthPrePassFramebuffer.isCreated() && depthPrePassFramebuffer.getWidth() == width && depthPrePassFramebuffer.getHeight() == height)
        return true;

    depthPrePassFramebuffer.destroy();

    // depth pre-pass target: packed depth in color, sampled point-exact
    depthPrePassFramebuffer.setWidth(width);
    depthPrePassFramebuffer.setHeight(height);
    depthPrePassFramebuffer.setMinFilter(TextureFilter::NEAREST);
    depthPrePassFramebuffer.setMagFilter(TextureFilter::NEAREST);
    depthPrePassFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    depthPrePassFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    depthPrePassFramebuffer.create();

    return depthPrePassFramebuffer.isCreated();
}

bool RenderSystem::ensureGTAOFramebuffers(unsigned int width, unsigned int height){
    if (width == 0 || height == 0)
        return false;

    // AO only, depth stays full size
    if (scene->isGTAOHalfResolution()){
        width = std::max(width / 2, 1u);
        height = std::max(height / 2, 1u);
    }

    if (gtaoFramebuffer.isCreated() && gtaoWidth == width && gtaoHeight == height)
        return true;

    gtaoFramebuffer.destroy();
    gtaoBlurFramebuffer.destroy();
    gtaoBlurImage.destroyTexture();

    gtaoFramebuffer.setWidth(width);
    gtaoFramebuffer.setHeight(height);
    gtaoFramebuffer.setMinFilter(TextureFilter::NEAREST);
    gtaoFramebuffer.setMagFilter(TextureFilter::NEAREST);
    gtaoFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    gtaoFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    gtaoFramebuffer.create();

    // blurred AO is sampled bilinearly by the lit meshes
    gtaoBlurFramebuffer.setWidth(width);
    gtaoBlurFramebuffer.setHeight(height);
    gtaoBlurFramebuffer.setMinFilter(TextureFilter::LINEAR);
    gtaoBlurFramebuffer.setMagFilter(TextureFilter::LINEAR);
    gtaoBlurFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    gtaoBlurFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);

    gtaoWidth = width;
    gtaoHeight = height;

    return gtaoFramebuffer.isCreated();
}

bool RenderSystem::computeGTAOBlur(TextureRender* depthTexture){
    if (gtaoComputeFailed) return false;
    if (!gtaoComputeReady){
        if (!TextureRender::supportsStorageImage(ColorFormat::RGBA)){
            gtaoComputeFailed = true;
            return false;
        }
        const auto result = requestCompute(ShaderType::GTAO_BLUR_COMPUTE);
        if (result.state == ResourceLoadState::Loading || result.state == ResourceLoadState::NotStarted)
            return false;
        if (result.state != ResourceLoadState::Finished || !gtaoBlurCompute.create(result.data)){
            gtaoComputeFailed = true;
            return false;
        }
        gtaoComputeReady = true;
    }

    if ((gtaoBlurImage.isCreated() || gtaoBlurImage.createStorageImage("GTAO blur", gtaoWidth, gtaoHeight, ColorFormat::RGBA)) &&
        gtaoBlurCompute.dispatch((gtaoWidth + 7) / 8, (gtaoHeight + 7) / 8, 1, {},
            {{"u_fs_gtaoBlurParams", &fs_gtao_blur, sizeof(fs_gtao_blur)}},
            {{"blurredAO", &gtaoBlurImage}},
            {{"u_gtaoTexture", &gtaoFramebuffer.getRender().getColorTexture()}, {"u_depthTexture", depthTexture}})){
        // The fragment path may have run while the compute shader was building.
        if (gtaoBlurFramebuffer.isCreated()) gtaoBlurFramebuffer.destroy();
        currentGTAOTexture = &gtaoBlurImage;
        return true;
    }

    Log::warn("GTAO compute blur failed, using fragment blur");
    gtaoBlurImage.destroyTexture();
    gtaoBlurCompute.destroy();
    gtaoComputeReady = false;
    gtaoComputeFailed = true;
    return false;
}

void RenderSystem::renderGTAO(CameraComponent& camera, TextureRender* sharedDepth){
    loadGTAO();
    if (!gtaoLoaded)
        return;

    unsigned int w = (unsigned int)Engine::getViewRect().getWidth();
    unsigned int h = (unsigned int)Engine::getViewRect().getHeight();
    if (camera.renderToTexture && camera.framebuffer){
        w = camera.framebuffer->getWidth();
        h = camera.framebuffer->getHeight();
    }else if (isFixedResolutionActive()){
        // the main color pass renders into the fixed-resolution target, so the
        // AO buffer must match it (meshes convert gl_FragCoord with these sizes)
        w = fixedResWidth;
        h = fixedResHeight;
    }
    if (!ensureGTAOFramebuffers(w, h))
        return;

    Matrix4 renderProj = camera.projectionMatrix;

    // --- 1. depth + normal source: reuse the SSR G-buffer (packed depth in color[0],
    // view-space normal in color[1]) when available, otherwise run the depth
    // pre-pass and reconstruct the normal from the depth gradient in the shader ---
    bool useGBufferNormal = (sharedDepth != nullptr);
    TextureRender* depthTexture = sharedDepth;
    TextureRender* normalTexture; // G-buffer normal when shared, else an unused placeholder
    if (!depthTexture){
        if (!ensureDepthPrePassFramebuffer(w, h))
            return;
        renderDepthPrePass(camera);
        depthTexture = &depthPrePassFramebuffer.getRender().getColorTexture();
        normalTexture = depthTexture; // placeholder binding; not sampled (flags.x = 0)
    }else{
        normalTexture = &gbufferFramebuffer.getRender().getColorAttachmentTexture(1);
    }

    // --- 2. GTAO pass ---
    Matrix4 invProj = renderProj.inverse();
    bool ortho = (renderProj[2][3] == 0.0f);
    Vector2 ndcOffset = ortho ? Vector2(-renderProj[3][0], -renderProj[3][1]) : Vector2(renderProj[2][0], renderProj[2][1]);
    fs_gtao.params = Vector4(std::max(scene->getGTAORadius(), 0.0f), std::max(scene->getGTAOThinOccluders(), 0.0f), renderProj[0][0] * (float)w * 0.5f,
                             (renderProj[0][0] * (float)w) / (renderProj[1][1] * (float)h));
    fs_gtao.screen = Vector4(1.0f / (float)w, 1.0f / (float)h, (float)w / (float)gtaoWidth, (float)h / (float)gtaoHeight);
    fs_gtao.ndcToView = Vector4(1.0f / renderProj[0][0], 1.0f / renderProj[1][1], ndcOffset.x / renderProj[0][0], ndcOffset.y / renderProj[1][1]);
    fs_gtao.depthParams = Vector4(invProj[2][2], invProj[3][2], invProj[2][3], invProj[3][3]);
    fs_gtao.flags = Vector4(useGBufferNormal ? 1.0f : 0.0f, ortho ? 1.0f : 0.0f, 0.0f, 0.0f);

    prePassRender.setClearColor(Vector4(1.0, 1.0, 1.0, 1.0));
    prePassRender.startRenderPass(&gtaoFramebuffer.getRender());
    if (gtaoRender.beginDraw(PIP_RTT_NOBLEND)){
        ShaderData& sd = gtaoShader.get()->shaderData;
        gtaoRender.addTexture(sd.getTextureIndex(TextureShaderType::DEPTHTEXTURE), ShaderStageType::FRAGMENT, depthTexture);
        gtaoRender.addTexture(sd.getTextureIndex(TextureShaderType::GBUFFERTEXTURE), ShaderStageType::FRAGMENT, normalTexture);
        gtaoRender.applyUniformBlock(gtaoSlotParams, sizeof(fs_gtao_t), &fs_gtao);
        gtaoRender.draw(0, 3, 1);
    }
    prePassRender.endRenderPass();

    // --- 3. blur pass, kept to each surface by depth ---
    fs_gtao_blur.texelSize = Vector4(1.0f / (float)gtaoWidth, 1.0f / (float)gtaoHeight, std::max(scene->getGTAOIntensity(), 0.0f), 0.0f);
    fs_gtao_blur.depthParams = fs_gtao.depthParams;
    fs_gtao_blur.screen = fs_gtao.screen;
    const FilterPath path = scene->getGTAOFilterPath();
    if ((path == FilterPath::COMPUTE || (path == FilterPath::AUTO && !SystemRender::preferFragmentBloomAndGTAO())) &&
        computeGTAOBlur(depthTexture)) return;
    if (gtaoBlurImage.isCreated()) gtaoBlurImage.destroyTexture();
    if (!gtaoBlurFramebuffer.isCreated()){
        gtaoBlurFramebuffer.create();
        if (!gtaoBlurFramebuffer.isCreated()) return;
    }

    prePassRender.setClearColor(Vector4(1.0, 1.0, 1.0, 1.0));
    prePassRender.startRenderPass(&gtaoBlurFramebuffer.getRender());
    if (gtaoBlurRender.beginDraw(PIP_RTT_NOBLEND)){
        ShaderData& bd = gtaoBlurShader.get()->shaderData;
        gtaoBlurRender.addTexture(bd.getTextureIndex(TextureShaderType::GTAOTEXTURE), ShaderStageType::FRAGMENT, &gtaoFramebuffer.getRender().getColorTexture());
        gtaoBlurRender.addTexture(bd.getTextureIndex(TextureShaderType::DEPTHTEXTURE), ShaderStageType::FRAGMENT, depthTexture);
        gtaoBlurRender.applyUniformBlock(gtaoBlurSlotParams, sizeof(fs_gtao_blur_t), &fs_gtao_blur);
        gtaoBlurRender.draw(0, 3, 1);
    }
    prePassRender.endRenderPass();

    currentGTAOTexture = &gtaoBlurFramebuffer.getRender().getColorTexture();
}

void RenderSystem::renderDepthPrePass(CameraComponent& camera){
    // Logical (un-flipped) matrices: flipY reverses winding but PIP_DEPTH does not
    // compensate (only PIP_RTT reverses winding on GL). The depth buffer therefore
    // stays in logical orientation; GTAO/SSR consumers flip Y on GL when sampling.
    Matrix4 renderVP = camera.viewProjectionMatrix;
    const Vector4 logicalSnap(pixelSnap.x, pixelSnap.y, pixelSnap.z, 0.0f);

    prePassRender.setClearColor(Vector4(1.0, 1.0, 1.0, 1.0)); // background -> depth ~1.0
    prePassRender.startRenderPass(&depthPrePassFramebuffer.getRender());
    passResolution = Vector2((float)depthPrePassFramebuffer.getWidth(), (float)depthPrePassFramebuffer.getHeight());

    auto transforms = scene->getComponentArray<Transform>();
    for (int i = 0; i < transforms->size(); i++){
        Transform& transform = transforms->getComponentFromIndex(i);
        Entity entity = transforms->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (!signature.test(scene->getComponentId<MeshComponent>()))
            continue;

        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        if (!isVisibleTo(transform, camera) || mesh.transparent || mesh.readsSceneColor || mesh.readsSceneDepth)
            continue;

        InstancedMeshComponent* instmesh = scene->findComponent<InstancedMeshComponent>(entity);
        TerrainComponent* terrain = scene->findComponent<TerrainComponent>(entity);
        TilemapComponent* tilemap = scene->findComponent<TilemapComponent>(entity);

        vs_depth_t params = {transform.modelMatrix, renderVP, renderVP * getSnappedModel(entity, transform, camera), logicalSnap, Vector4(), transform.normalMatrix};
        drawMeshDepth(mesh, transform, camera.farClip, camera.frustumPlanes, params, instmesh, terrain, tilemap, true, PIP_DEPTH, 0, &mainLodView);
    }
    prePassRender.endRenderPass();

    depthPrePassRendered = true;
}

bool RenderSystem::ensureGBufferFramebuffer(unsigned int width, unsigned int height){
    if (width == 0 || height == 0)
        return false;

    if (gbufferFramebuffer.isCreated() && gbufferFramebuffer.getWidth() == width && gbufferFramebuffer.getHeight() == height)
        return true;

    gbufferFramebuffer.destroy();

    // MRT: color[0] = packed depth (point-sampled like the depth pre-pass),
    //      color[1] = view-space normal (oct .rg) + roughness (.b) + metallic (.a),
    //      color[2] = linear base color (.rgb) + IBL source code (.a),
    //      color[3] = material occlusion (.r)
    ColorFormat formats[4] = { ColorFormat::RGBA, ColorFormat::RGBA, ColorFormat::RGBA, ColorFormat::RED };
    gbufferFramebuffer.setColorAttachments(4, formats);
    gbufferFramebuffer.setWidth(width);
    gbufferFramebuffer.setHeight(height);
    gbufferFramebuffer.setMinFilter(TextureFilter::NEAREST);
    gbufferFramebuffer.setMagFilter(TextureFilter::NEAREST);
    gbufferFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    gbufferFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    gbufferFramebuffer.create();

    return gbufferFramebuffer.isCreated();
}

bool RenderSystem::drawMeshGBuffer(Entity entity, MeshComponent& mesh, Transform& transform, const float cameraFar, const Plane frustumPlanes[6], vs_gbuffer_t vsGBufferParams, int iblCode, InstancedMeshComponent* instmesh, TerrainComponent* terrain, TilemapComponent* tilemap, int instanceView, const LodView* lodView){
    if (!mesh.loaded || mesh.needReload)
        return true;


    if (terrain && terrain->needUpdateTexture){
        return false;
    }

    if (cullsBatch(mesh, instmesh) && !isInsideCamera(cameraFar, frustumPlanes, mesh.worldAABB)) {
        return false;
    }

    MeshDraw draw;
    if (!selectMeshDraw(mesh, transform, instmesh, terrain || tilemap, instanceView, lodView, draw)){
        return false;
    }
    unsigned int instanceCount = draw.instanceCount;

    writeParameters(mesh, scene);


    for (int i = 0; i < mesh.numSubmeshes; i++){
        // the G-buffer shader/render only exist when SSR was enabled at load time; a
        // mesh loaded before SSR was toggled on is skipped until it reloads
        if (!mesh.submeshes[i].gbufferShader)
            continue;

        if (mesh.submeshes[i].vertexCount == 0){
            mesh.submeshes[i].needUpdateGBufferTexture = false;
            continue;
        }

        if (tilemap && !selectTilemapChunks(*tilemap, i, cameraFar, frustumPlanes))
            continue;

        ObjectRender& gbufferRender = mesh.submeshes[i].gbufferRender;

        if (mesh.submeshes[i].needUpdateGBufferTexture && !waitsTextures(mesh.submeshes[i])){
            ShaderData& gbufferShaderData = mesh.submeshes[i].gbufferShader.get()->shaderData;
            if (loadGBufferTextures(mesh.submeshes[i].material, gbufferShaderData, mesh.submeshes[i].gbufferRender, terrain != NULL) &&
                    loadShaderTextures(mesh.submeshes[i].material.shaderTextures, gbufferShaderData, mesh.submeshes[i].gbufferRender)){
                mesh.submeshes[i].needUpdateGBufferTexture = false;
            }
        }

        if (mesh.submeshes[i].hideUntilTexture || (mesh.submeshes[i].needUpdateGBufferTexture && !keepsTexture(gbufferRender, currentTarget)))
            continue;

        if (!gbufferRender.beginDraw(PIP_GBUFFER)){
            mesh.needReload = true;
            return false;
        }

        gbufferRender.applyUniformBlock(mesh.submeshes[i].slotVSGBufferParams, std::min((unsigned int)sizeof(vs_gbuffer_t), mesh.submeshes[i].sizeVSGBufferParams), &vsGBufferParams);

        fs_gbuffer_material_t mat;
        // IBL source code of the object (renderGBufferPass), 0 for submeshes without IBL
        float iblSource = mesh.submeshes[i].hasIBL ? (float)iblCode / 255.0f : 0.0f;
        const Material& material = mesh.submeshes[i].material;
        const float alphaCutoff = usesAlphaMask(material, mesh.submeshes[i].textureShadow)
            ? material.alphaCutoff
            : -1.0f;
        mat.params = Vector4(material.roughnessFactor, material.metallicFactor, iblSource, alphaCutoff);
        mat.baseColorFactor = mesh.submeshes[i].material.baseColorFactor;
        // unlit: no emissive, flagged in w
        const bool unlit = drawsUnlit(mesh.submeshes[i]);
        mat.emissiveFactor = unlit ? Vector4(0.0f, 0.0f, 0.0f, 1.0f) : Vector4(material.emissiveFactor.x, material.emissiveFactor.y, material.emissiveFactor.z, 0.0f);
        gbufferRender.applyUniformBlock(mesh.submeshes[i].slotFSGBufferMaterial, sizeof(fs_gbuffer_material_t), &mat);
        gbufferRender.applyUniformBlock(mesh.submeshes[i].slotVSGBufferSprite, sizeof(float) * 4, drawnRect(mesh.submeshes[i], mesh.submeshes[i].needUpdateGBufferTexture));

        if (mesh.submeshes[i].hasSkinning){
            applySkinningUniform(gbufferRender, mesh.submeshes[i].slotVSGBufferSkinning, mesh, mesh.submeshes[i]);
        }
        if (mesh.submeshes[i].hasMorphTarget){
            if (!mesh.submeshes[i].hasMorphNormal && !mesh.submeshes[i].hasMorphTangent){
                gbufferRender.applyUniformBlock(mesh.submeshes[i].slotVSGBufferMorphTarget, sizeof(float) * MAX_MORPHTARGETS, &mesh.morphWeights);
            }else{
                gbufferRender.applyUniformBlock(mesh.submeshes[i].slotVSGBufferMorphTarget, sizeof(float) * MAX_MORPHTARGETS / 2, &mesh.morphWeights);
            }
        }
        if (mesh.submeshes[i].gbufferParamsVS.slot != -1 || mesh.submeshes[i].gbufferParamsFS.slot != -1){
            ShaderEffectView passView = effectView;
            passView.pass = ShaderPass::GBUFFER;
            passView.flipY = false;
            applyVertexParameters(gbufferRender, mesh.submeshes[i].gbufferParamsVS, mesh, transform, passView, passResolution);
            applyFragmentParameters(gbufferRender, mesh.submeshes[i].gbufferParamsFS, passView, passResolution, true);
        }

        if (terrain){
            terrain->eyePos = terrain->views[0].nodesEyePos;
            gbufferRender.applyUniformBlock(mesh.submeshes[i].slotVSGBufferTerrain, sizeof(float) * 8, &(terrain->eyePos));
            applyTerrainLayersUniform(gbufferRender, mesh.submeshes[i].slotFSGBufferTerrainLayers, entity, *terrain);
            instanceCount = terrain->views[0].nodesbuffer[i].getCount();
            gbufferRender.replaceVertexBuffer(terrain->views[0].nodesbuffer[i].getRender(), terrain->views[0].nodesbuffer[i].getRender());
        }

        if (tilemap && !tilemapDrawRanges.empty()){
            if (instmesh){
                bindInstances(gbufferRender, *instmesh, instanceView, draw.instanceFirst);
            }
            for (const TilemapDrawRange& range : tilemapDrawRanges){
                gbufferRender.draw(range.offset, range.count, instanceCount);
            }
        }else{
            drawSubmeshGeometry(gbufferRender, mesh, i, instmesh, instanceView, draw.lod, instanceCount);
        }
    }

    return true;
}

void RenderSystem::renderGBufferPass(CameraComponent& camera){
    // Same logical orientation as renderDepthPrePass: PIP_GBUFFER (like PIP_DEPTH)
    // does not reverse winding on GL, so color[0] depth matches the depth pre-pass
    // and SSR's existing Y-flip logic applies unchanged. color[1] carries the
    // view-space normal (octahedral) + roughness + metallic at the same texel layout.
    Matrix4 renderVP = camera.viewProjectionMatrix;
    Matrix4 viewMatrix = camera.viewMatrix;
    const Vector4 logicalSnap(pixelSnap.x, pixelSnap.y, pixelSnap.z, 0.0f);

    gbufferPassRender.setClearColor(Vector4(1.0, 1.0, 1.0, 1.0)); // color[0] background -> depth ~1.0
    gbufferPassRender.startRenderPass(&gbufferFramebuffer.getRender());
    passResolution = Vector2((float)gbufferFramebuffer.getWidth(), (float)gbufferFramebuffer.getHeight());

    // composite probe slots, given in first-use order
    ssrProbeCount = 0;

    auto transforms = scene->getComponentArray<Transform>();
    for (int i = 0; i < transforms->size(); i++){
        Transform& transform = transforms->getComponentFromIndex(i);
        Entity entity = transforms->getEntity(i);
        Signature signature = scene->getSignature(entity);

        if (!signature.test(scene->getComponentId<MeshComponent>()))
            continue;

        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        if (!isVisibleTo(transform, camera) || mesh.transparent || mesh.readsSceneColor || mesh.readsSceneDepth)
            continue;

        InstancedMeshComponent* instmesh = scene->findComponent<InstancedMeshComponent>(entity);
        TerrainComponent* terrain = scene->findComponent<TerrainComponent>(entity);
        TilemapComponent* tilemap = scene->findComponent<TilemapComponent>(entity);

        // objects that do not draw take no probe slot
        if (!mesh.loaded || mesh.needReload || (terrain && terrain->needUpdateTexture))
            continue;
        if (cullsBatch(mesh, instmesh) && !isInsideCamera(camera.farClip, camera.frustumPlanes, mesh.worldAABB))
            continue;

        // nor those without IBL
        bool meshIBL = false;
        for (int s = 0; s < mesh.numSubmeshes && !meshIBL; s++){
            meshIBL = mesh.submeshes[s].hasIBL && mesh.submeshes[s].gbufferShader && mesh.submeshes[s].vertexCount > 0;
        }

        // the IBL source the composite reads back, coded as in composite.frag
        fs_reflection_probe_t probeParams;
        TextureRender* probeTexture = nullptr;
        Vector3 probeSamplePosition = meshBoundsCenter(mesh, transform);
        int iblCode = 1;
        if (meshIBL && selectReflectionProbe(probeSamplePosition, probeParams, probeTexture) && probeParams.position_weight.w > 0.001f){
            // probes can share an authored cubemap, so a slot matches all it holds
            const Vector4 probePosition(probeParams.position_weight.x, probeParams.position_weight.y, probeParams.position_weight.z, 0.0f);
            int slot = 0;
            while (slot < ssrProbeCount && (ssrProbeTextures[slot] != probeTexture || fs_composite.probePosition[slot] != probePosition ||
                    fs_composite.probeBoxMin[slot] != probeParams.boxMin_intensity || fs_composite.probeBoxMax[slot] != probeParams.boxMax_lod))
                slot++;
            if (slot == ssrProbeCount && ssrProbeCount < SSR_PROBE_SLOTS){
                ssrProbeTextures[slot] = probeTexture;
                fs_composite.probePosition[slot] = probePosition;
                fs_composite.probeBoxMin[slot] = probeParams.boxMin_intensity;
                fs_composite.probeBoxMax[slot] = probeParams.boxMax_lod;
                ssrProbeCount++;
            }
            if (slot < ssrProbeCount){
                const int q = std::max((int)std::lround(std::min(probeParams.position_weight.w, 1.0f) * 63.0f), 1);
                iblCode = 3 + slot * 63 + (q - 1);
            }else{
                iblCode = 2;
            }
        }

        // view-space normal matrix = transpose(inverse(view * model))
        Matrix4 viewModel = viewMatrix * transform.modelMatrix;
        Matrix4 normalMatrix = viewModel.inverse().transpose();

        // snapped in the view, world positions match the color pass
        Matrix4 objectVP = renderVP;
        if (snapsTransforms(camera)){
            objectVP = renderVP * Matrix4::translateMatrix(getSnapOffset(entity, transform, camera));
        }
        vs_gbuffer_t params = {transform.modelMatrix, objectVP, normalMatrix, logicalSnap, transform.normalMatrix};
        drawMeshGBuffer(entity, mesh, transform, camera.farClip, camera.frustumPlanes, params, iblCode, instmesh, terrain, tilemap, 0, &mainLodView);
    }
    gbufferPassRender.endRenderPass();
}

void RenderSystem::loadSSR(){
    if (ssrLoaded)
        return;

    // fullscreen SSR shaders may still be building (async in the editor)
    ssrShader = requestShader(ShaderType::SSR, 0);
    ssrBlurShader = requestShader(ShaderType::SSR_BLUR, 0);
    compositeShader = requestShader(ShaderType::COMPOSITE, 0);
    if (!ssrShader || !ssrShader->isCreated() || !ssrBlurShader || !ssrBlurShader->isCreated() || !compositeShader || !compositeShader->isCreated())
        return;

    // fullscreen ssr pass (vertexless: no attributes added)
    ssrRender.beginLoad(PrimitiveType::TRIANGLES);
    ssrRender.setShader(ssrShader.get());
    ssrSlotParams = ssrShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::SSR_FS_PARAMS);
    if (!ssrRender.endLoad(PIP_RTT, false, true, CullingMode::BACK, WindingOrder::CCW))
        return;

    // fullscreen glossy blur pass
    ssrBlurRender.beginLoad(PrimitiveType::TRIANGLES);
    ssrBlurRender.setShader(ssrBlurShader.get());
    ssrBlurSlotParams = ssrBlurShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::SSR_BLUR_FS_PARAMS);
    if (!ssrBlurRender.endLoad(PIP_RTT, false, true, CullingMode::BACK, WindingOrder::CCW))
        return;

    // composite targets either an offscreen framebuffer (PIP_RTT) or the swapchain
    // (PIP_DEFAULT), so build both pipeline variants.
    compositeRender.beginLoad(PrimitiveType::TRIANGLES);
    compositeRender.setShader(compositeShader.get());
    compositeSlotParams = compositeShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::COMPOSITE_FS_PARAMS);
    for (int s = 0; s < SSR_PROBE_SLOTS; s++){
        compositeProbeSlots[s] = compositeShader.get()->shaderData.getTextureIndexByName("u_probeTexture" + std::to_string(s));
    }
    compositeOcclusionSlot = compositeShader.get()->shaderData.getTextureIndexByName("u_occlusionGBufferTexture");
    if (!compositeRender.endLoad(PIP_RTT | PIP_DEFAULT, false, true, CullingMode::BACK, WindingOrder::CCW))
        return;

    ssrLoaded = true;
}

void RenderSystem::destroySSR(){
    if (ssrLoaded){
        ssrRender.destroy();
        ssrBlurRender.destroy();
        compositeRender.destroy();
    }
    if (ssrShader){
        ssrShader.reset();
        ShaderPool::remove(ShaderType::SSR, 0);
    }
    if (ssrBlurShader){
        ssrBlurShader.reset();
        ShaderPool::remove(ShaderType::SSR_BLUR, 0);
    }
    if (compositeShader){
        compositeShader.reset();
        ShaderPool::remove(ShaderType::COMPOSITE, 0);
    }

    gbufferFramebuffer.destroy();
    sceneColorFramebuffer.destroy();
    ssrFramebuffer.destroy();
    ssrBlurFramebuffer.destroy();
    for (TextureRender& image : ssrBlurImages) image.destroyTexture();
    ssrBlurCompute.destroy();
    ssrComputeReady = ssrComputeFailed = false;

    ssrWidth = 0;
    ssrHeight = 0;
    ssrSlotParams = -1;
    ssrBlurSlotParams = -1;
    compositeSlotParams = -1;
    for (int s = 0; s < SSR_PROBE_SLOTS; s++){
        compositeProbeSlots[s] = std::pair<int, int>(-1, -1);
    }
    compositeOcclusionSlot = std::pair<int, int>(-1, -1);
    ssrProbeCount = 0;
    ssrLoaded = false;
}

// the redirected color pass target, of SSR or of a water copying the scene
bool RenderSystem::ensureSceneColorFramebuffer(unsigned int width, unsigned int height){
    if (width == 0 || height == 0)
        return false;

    const ColorFormat format = getSceneColorFormat();
    if (sceneColorFramebuffer.isCreated() && sceneColorFramebuffer.getWidth() == width && sceneColorFramebuffer.getHeight() == height &&
            sceneColorFramebuffer.getColorFormat() == format)
        return true;

    sceneColorFramebuffer.destroy();
    sceneColorFramebuffer.setColorAttachments(1, &format);

    // offscreen opaque scene color (sampled bilinearly by ssr.frag); has a depth
    // attachment so the redirected main color pass can depth-test normally.
    sceneColorFramebuffer.setWidth(width);
    sceneColorFramebuffer.setHeight(height);
    sceneColorFramebuffer.setMinFilter(TextureFilter::LINEAR);
    sceneColorFramebuffer.setMagFilter(TextureFilter::LINEAR);
    sceneColorFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    sceneColorFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    sceneColorFramebuffer.create();

    return sceneColorFramebuffer.isCreated();
}

bool RenderSystem::ensureSSRFramebuffers(unsigned int width, unsigned int height){
    if (!ensureSceneColorFramebuffer(width, height))
        return false;

    // float with HDR, so bright reflections reach the tone curve
    const ColorFormat format = getSceneColorFormat();
    if (ssrFramebuffer.isCreated() && ssrWidth == width && ssrHeight == height &&
            ssrFramebuffer.getColorFormat() == format)
        return true;

    if (ssrFramebuffer.getColorFormat() != format){
        ssrBlurCompute.destroy();
        ssrComputeReady = ssrComputeFailed = false;
    }
    ssrFramebuffer.destroy();
    ssrBlurFramebuffer.destroy();
    for (TextureRender& image : ssrBlurImages) image.destroyTexture();

    // reflection color + mask
    ssrFramebuffer.setColorAttachments(1, &format);
    ssrFramebuffer.setWidth(width);
    ssrFramebuffer.setHeight(height);
    ssrFramebuffer.setMinFilter(TextureFilter::LINEAR);
    ssrFramebuffer.setMagFilter(TextureFilter::LINEAR);
    ssrFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    ssrFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    ssrFramebuffer.create();

    // the reflection blurred across, on its way back to ssrFramebuffer
    ssrBlurFramebuffer.setColorAttachments(1, &format);
    ssrBlurFramebuffer.setWidth(width);
    ssrBlurFramebuffer.setHeight(height);
    ssrBlurFramebuffer.setMinFilter(TextureFilter::LINEAR);
    ssrBlurFramebuffer.setMagFilter(TextureFilter::LINEAR);
    ssrBlurFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    ssrBlurFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);

    ssrWidth = width;
    ssrHeight = height;

    return ssrFramebuffer.isCreated();
}

bool RenderSystem::computeSSRBlur(){
    // Bound the tile search even if a script sets a blur outside the editor range.
    if (ssrComputeFailed || scene->getSSRBlur() > 1.0f) return false;
    const ColorFormat format = ssrFramebuffer.getColorFormat();
    if (!ssrComputeReady){
        if (!TextureRender::supportsStorageImage(format)){
            ssrComputeFailed = true;
            return false;
        }
        const auto result = requestCompute(ShaderType::SSR_BLUR_COMPUTE, format == ColorFormat::RGBA16F ? 1 : 0);
        if (result.state == ResourceLoadState::Loading || result.state == ResourceLoadState::NotStarted)
            return false;
        if (result.state != ResourceLoadState::Finished || !ssrBlurCompute.create(result.data)){
            ssrComputeFailed = true;
            return false;
        }
        ssrComputeReady = true;
    }

    auto blur = [&](int pass, TextureRender& source){
        TextureRender& image = ssrBlurImages[pass];
        return (image.isCreated() || image.createStorageImage("SSR blur", ssrWidth, ssrHeight, format)) &&
            ssrBlurCompute.dispatch((ssrWidth + 15) / 16, (ssrHeight + 7) / 8, 1, {},
                {{"u_fs_ssrBlurParams", &fs_ssr_blur[pass], sizeof(fs_ssr_blur_t)}},
                {{"blurredSSR", &image}},
                {{"u_ssrTexture", &source},
                 {"u_gbufferTexture", &gbufferFramebuffer.getRender().getColorAttachmentTexture(1)}});
    };
    if (blur(0, ssrFramebuffer.getRender().getColorTexture()) && blur(1, ssrBlurImages[0])){
        if (ssrBlurFramebuffer.isCreated()) ssrBlurFramebuffer.destroy();
        return true;
    }

    Log::warn("SSR compute blur failed, using fragment blur");
    for (TextureRender& image : ssrBlurImages) image.destroyTexture();
    ssrBlurCompute.destroy();
    ssrComputeReady = false;
    ssrComputeFailed = true;
    return false;
}

void RenderSystem::renderSSR(CameraComponent& camera, FramebufferRender* destination){
    unsigned int w = ssrWidth;
    unsigned int h = ssrHeight;
    if (w == 0 || h == 0)
        return;

    // The depth buffer is in logical orientation; the offscreen scene color was
    // rendered with the flip an offscreen target uses, so on GL the two differ by a
    // Y flip (isRenderingFlipped, always true on GL here).
    float flipGL = isRenderingFlipped(camera) ? 1.0f : 0.0f;
    Matrix4 renderProj = camera.projectionMatrix;

    // --- 1. ssr pass: march the depth buffer, sample offscreen scene color ---
    fs_ssr.projection = renderProj;
    fs_ssr.invProjection = renderProj.inverse();
    fs_ssr.params = Vector4(scene->getSSRMaxDistance(), scene->getSSRThickness(), scene->getSSRIntensity(), (float)scene->getSSRMaxSteps());
    // misc.w = glossy-blur amount, used only to scale the march jitter
    fs_ssr.misc = Vector4(1.0f / (float)w, 1.0f / (float)h, flipGL, scene->getSSRBlur());

    ssrPassRender.setClearColor(Vector4(0.0, 0.0, 0.0, 0.0));
    ssrPassRender.startRenderPass(&ssrFramebuffer.getRender());
    if (ssrRender.beginDraw(PIP_RTT)){
        ShaderData& sd = ssrShader.get()->shaderData;
        ssrRender.addTexture(sd.getTextureIndex(TextureShaderType::DEPTHTEXTURE), ShaderStageType::FRAGMENT, &gbufferFramebuffer.getRender().getColorAttachmentTexture(0));
        ssrRender.addTexture(sd.getTextureIndex(TextureShaderType::GBUFFERTEXTURE), ShaderStageType::FRAGMENT, &gbufferFramebuffer.getRender().getColorAttachmentTexture(1));
        ssrRender.addTexture(sd.getTextureIndex(TextureShaderType::SCENECOLORTEXTURE), ShaderStageType::FRAGMENT, &sceneColorFramebuffer.getRender().getColorTexture());
        ssrRender.applyUniformBlock(ssrSlotParams, sizeof(fs_ssr_t), &fs_ssr);
        ssrRender.draw(0, 3, 1);
    }
    ssrPassRender.endRenderPass();

    // --- 2. glossy blur, a pass across and one down (premultiplied) ---
    // The shader takes the radius from the G-buffer roughness of each pixel, so mirrors
    // stay sharp. It ramps smoothly (the tap offsets scale with it), without a hard step.
    TextureRender* reflectionTexture = &ssrFramebuffer.getRender().getColorTexture();
    if (scene->getSSRDebugMode() == 0){
        // w = flip (gbuffer is in depth space)
        fs_ssr_blur[0].params = Vector4(1.0f / (float)w, 0.0f, scene->getSSRBlur(), flipGL);
        fs_ssr_blur[1].params = Vector4(0.0f, 1.0f / (float)h, scene->getSSRBlur(), flipGL);

        if (computeSSRBlur()){
            reflectionTexture = &ssrBlurImages[1];
        }else{
            if (!ssrBlurFramebuffer.isCreated()) ssrBlurFramebuffer.create();
            if (ssrBlurFramebuffer.isCreated()){
                FramebufferRender* targets[2] = {&ssrBlurFramebuffer.getRender(), &ssrFramebuffer.getRender()};
                for (int pass = 0; pass < 2; pass++){
                    ssrPassRender.setClearColor(Vector4(0.0, 0.0, 0.0, 0.0));
                    ssrPassRender.startRenderPass(targets[pass]);
                    if (ssrBlurRender.beginDraw(PIP_RTT)){
                        ShaderData& bd = ssrBlurShader.get()->shaderData;
                        ssrBlurRender.addTexture(bd.getTextureIndex(TextureShaderType::SSRTEXTURE), ShaderStageType::FRAGMENT, &targets[1 - pass]->getColorTexture());
                        ssrBlurRender.addTexture(bd.getTextureIndex(TextureShaderType::GBUFFERTEXTURE), ShaderStageType::FRAGMENT, &gbufferFramebuffer.getRender().getColorAttachmentTexture(1));
                        ssrBlurRender.applyUniformBlock(ssrBlurSlotParams, sizeof(fs_ssr_blur_t), &fs_ssr_blur[pass]);
                        ssrBlurRender.draw(0, 3, 1);
                    }
                    ssrPassRender.endRenderPass();
                }
            }
        }
    }else{
        for (TextureRender& image : ssrBlurImages){
            if (image.isCreated()) image.destroyTexture();
        }
        if (ssrBlurFramebuffer.isCreated()) ssrBlurFramebuffer.destroy();
    }

    // --- 3. composite pass: energy-conserving SSR-over-IBL -> real destination ---
    // The composite recomputes the environment specular per pixel (the sky, or the
    // local probe the G-buffer pass recorded for the object) and replaces it with the
    // SSR reflection, so the reflection already in the scene is not double-counted.
    fs_composite.invProjection = renderProj.inverse();
    fs_composite.invView = camera.viewMatrix.inverse();

    // the GL swapchain keeps row 0 at the bottom while the offscreen sources do not,
    // so a swapchain destination samples them flipped (renderBlit does the same)
    float flipDest = (!destination && Engine::isOpenGL()) ? 1.0f : 0.0f;
    fs_composite.params = Vector4(scene->getSSRIntensity(), flipGL, (float)scene->getSSRDebugMode(), flipDest);
    // fs_composite.probe* were filled by renderGBufferPass for slots below ssrProbeCount

    // environment color/rotation, matching mesh.frag's lighting.envColor; the prefiltered
    // GGX map comes from the sky (fall back to a black cube when there is no IBL sky)
    fs_composite.envColor = Vector4(0.0, 0.0, 0.0, 0.0);
    TextureRender* prefilteredTexture = &emptyCubeBlack;
    {
        auto skys = scene->getComponentArray<SkyComponent>();
        if (skys->size() > 0){
            SkyComponent& sky = skys->getComponentFromIndex(0);
            if (sky.prefilteredMap){
                prefilteredTexture = sky.prefilteredMap.get();
                fs_composite.envColor = getSkyLighting(sky);
            }
        }
    }

    ssrPassRender.setClearColor(scene->getBackgroundColor());
    PipelineType compositePip;
    if (destination){
        startFullscreenPass(ssrPassRender, destination);
        compositePip = PIP_RTT;
    }else{
        ssrPassRender.startRenderPass();
        ssrPassRender.applyViewport(Engine::getViewRect());
        compositePip = PIP_DEFAULT;
    }
    if (compositeRender.beginDraw(compositePip)){
        ShaderData& cd = compositeShader.get()->shaderData;
        compositeRender.addTexture(cd.getTextureIndex(TextureShaderType::SCENECOLORTEXTURE), ShaderStageType::FRAGMENT, &sceneColorFramebuffer.getRender().getColorTexture());
        compositeRender.addTexture(cd.getTextureIndex(TextureShaderType::SSRTEXTURE), ShaderStageType::FRAGMENT, reflectionTexture);
        compositeRender.addTexture(cd.getTextureIndex(TextureShaderType::DEPTHTEXTURE), ShaderStageType::FRAGMENT, &gbufferFramebuffer.getRender().getColorAttachmentTexture(0));
        compositeRender.addTexture(cd.getTextureIndex(TextureShaderType::GBUFFERTEXTURE), ShaderStageType::FRAGMENT, &gbufferFramebuffer.getRender().getColorAttachmentTexture(1));
        compositeRender.addTexture(cd.getTextureIndex(TextureShaderType::GBUFFERALBEDOTEXTURE), ShaderStageType::FRAGMENT, &gbufferFramebuffer.getRender().getColorAttachmentTexture(2));
        compositeRender.addTexture(compositeOcclusionSlot, ShaderStageType::FRAGMENT, &gbufferFramebuffer.getRender().getColorAttachmentTexture(3));
        compositeRender.addTexture(cd.getTextureIndex(TextureShaderType::PREFILTEREDMAP), ShaderStageType::FRAGMENT, prefilteredTexture);
        compositeRender.addTexture(cd.getTextureIndex(TextureShaderType::GTAOTEXTURE), ShaderStageType::FRAGMENT,
                                   currentGTAOTexture ? currentGTAOTexture : &emptyWhite);
        for (int s = 0; s < SSR_PROBE_SLOTS; s++){
            compositeRender.addTexture(compositeProbeSlots[s], ShaderStageType::FRAGMENT,
                                       s < ssrProbeCount ? ssrProbeTextures[s] : &emptyCubeBlack);
        }
        compositeRender.applyUniformBlock(compositeSlotParams, sizeof(fs_composite_t), &fs_composite);
        compositeRender.draw(0, 3, 1);
    }
    ssrPassRender.endRenderPass();
}

void RenderSystem::loadBlit(){
    if (blitLoaded)
        return;

    // the fullscreen blit shader may still be building (async in the editor)
    blitShader = requestShader(ShaderType::BLIT, 0);
    if (!blitShader || !blitShader->isCreated())
        return;

    // copies replace their target, offscreen or the swapchain; PIP_RTT_NODEPTH draws into a camera pass in progress
    blitRender.beginLoad(PrimitiveType::TRIANGLES);
    blitRender.setShader(blitShader.get());
    blitSlotParams = blitShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::BLIT_FS_PARAMS);
    if (!blitRender.endLoad(PIP_RTT_NOBLEND | PIP_DEFAULT_NOBLEND | PIP_RTT_NODEPTH, false, true, CullingMode::BACK, WindingOrder::CCW))
        return;

    blitLoaded = true;
}

void RenderSystem::destroyBlit(){
    if (blitLoaded){
        blitRender.destroy();
    }
    if (blitShader){
        blitShader.reset();
        ShaderPool::remove(ShaderType::BLIT, 0);
    }

    fixedResFramebuffer.destroy();
    sceneCopyFramebuffer.destroy();

    fixedResWidth = 0;
    fixedResHeight = 0;
    blitSlotParams = -1;
    blitLoaded = false;
}

bool RenderSystem::ensureFixedResFramebuffer(unsigned int width, unsigned int height, TextureFilter filter){
    if (width == 0 || height == 0)
        return false;

    if (fixedResFramebuffer.isCreated() && fixedResWidth == width && fixedResHeight == height
            && fixedResFramebuffer.getMinFilter() == filter)
        return true;

    fixedResFramebuffer.destroy();

    // offscreen scene color at the fixed game resolution; the min/mag filter is
    // what the upscale blit samples with (nearest = crisp pixels, linear = smooth)
    fixedResFramebuffer.setWidth(width);
    fixedResFramebuffer.setHeight(height);
    fixedResFramebuffer.setMinFilter(filter);
    fixedResFramebuffer.setMagFilter(filter);
    fixedResFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    fixedResFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    fixedResFramebuffer.create();

    fixedResWidth = width;
    fixedResHeight = height;

    return fixedResFramebuffer.isCreated();
}

void RenderSystem::startFullscreenPass(CameraRender& passRender, FramebufferRender* target){
    passRender.setClearColor(scene->getBackgroundColor());
    passRender.startRenderPass(target);
    if (Engine::getFramebuffer() && target == &Engine::getFramebuffer()->getRender()){
        passRender.applyViewport(Engine::getViewRect());
    }
}

void RenderSystem::renderBlit(TextureRender* source, FramebufferRender* destination, const Rect* viewport, const Vector4& rect){
    // bars outside the viewport keep the background color (same as the direct
    // path, which clears the whole destination before applying the viewport)
    blitPassRender.setClearColor(scene->getBackgroundColor());

    if (destination){
        // source and destination are both flipped on GL, so no un-flip needed
        blitPassRender.startRenderPass(destination);
    }else{
        blitPassRender.startRenderPass();
    }
    if (viewport){
        blitPassRender.applyViewport(*viewport);
    }

    // the source was rendered flipped (PIP_RTT) but the GL swapchain is not
    drawBlit(source, destination ? PIP_RTT_NOBLEND : PIP_DEFAULT_NOBLEND, !destination && Engine::isOpenGL(), rect);
    blitPassRender.endRenderPass();
}

void RenderSystem::drawBlit(TextureRender* source, PipelineType pipeline, bool flipY, const Vector4& rect){
    if (blitRender.beginDraw(pipeline)){
        ShaderData& bd = blitShader.get()->shaderData;
        blitRender.addTexture(bd.getTextureIndex(TextureShaderType::SCENECOLORTEXTURE), ShaderStageType::FRAGMENT, source);
        fs_blit.params = Vector4(flipY ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f);
        fs_blit.rect = rect;
        blitRender.applyUniformBlock(blitSlotParams, sizeof(fs_blit_t), &fs_blit);
        blitRender.draw(0, 3, 1);
    }
}

void RenderSystem::renderFixedResolutionBlit(){
    FramebufferRender* destination = nullptr;
    if (Engine::getFramebuffer()){
        if (!Engine::getFramebuffer()->isCreated()){
            Engine::getFramebuffer()->create();
        }
        destination = &Engine::getFramebuffer()->getRender();
    }
    const Rect viewport = Engine::getViewRect();

    // smooth scroll shows the view inside the border
    Vector4 rect(1, 1, 0, 0);
    if (const CameraComponent* camera = scene->findComponent<CameraComponent>(scene->getRenderCamera())){
        const Vector4& shown = camera->shownView;
        rect = Vector4(shown.x, shown.y, (shown.z - shown.x + 1.0f) * 0.5f, (1.0f - shown.y - shown.w) * 0.5f);
    }
    renderBlit(&fixedResFramebuffer.getRender().getColorTexture(), destination, &viewport, rect);
}

bool RenderSystem::ensureSceneCopyFramebuffer(unsigned int width, unsigned int height){
    if (width == 0 || height == 0)
        return false;

    const ColorFormat format = getSceneColorFormat();
    if (sceneCopyFramebuffer.isCreated() && sceneCopyFramebuffer.getWidth() == width && sceneCopyFramebuffer.getHeight() == height &&
            sceneCopyFramebuffer.getColorFormat() == format)
        return true;

    sceneCopyFramebuffer.destroy();
    sceneCopyFramebuffer.setColorAttachments(1, &format);
    sceneCopyFramebuffer.setWidth(width);
    sceneCopyFramebuffer.setHeight(height);
    sceneCopyFramebuffer.setMinFilter(TextureFilter::LINEAR);
    sceneCopyFramebuffer.setMagFilter(TextureFilter::LINEAR);
    sceneCopyFramebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    sceneCopyFramebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    sceneCopyFramebuffer.create();

    return sceneCopyFramebuffer.isCreated();
}

void RenderSystem::renderSceneCopy(Framebuffer* source){
    // unblended, the captured alpha was already applied
    blitPassRender.startRenderPass(&sceneCopyFramebuffer.getRender());
    drawBlit(&source->getRender().getColorTexture(), PIP_RTT_NOBLEND, false);
    blitPassRender.endRenderPass();
}

void RenderSystem::needReloadPostProcess(){
    postProcessNeedReload = true;
}

void RenderSystem::needUpdatePostProcessUniforms(){
    postProcessNeedUpdateUniforms = true;
}

void RenderSystem::needUpdateDefaultShaderUniforms(ShaderType type){
    switch (type){
        case ShaderType::MESH:   flagInheritedMaterials(scene->getComponentArray<MeshComponent>());                          break;
        case ShaderType::UI:     flagInheritedUniforms(scene->getComponentArray<UIComponent>(), &UIComponent::shader);         break;
        case ShaderType::SKYBOX: flagInheritedUniforms(scene->getComponentArray<SkyComponent>(), &SkyComponent::shader);       break;
        case ShaderType::POINTS: flagInheritedUniforms(scene->getComponentArray<PointsComponent>(), &PointsComponent::shader); break;
        case ShaderType::LINES:  flagInheritedUniforms(scene->getComponentArray<LinesComponent>(), &LinesComponent::shader);   break;
        case ShaderType::WATER:  flagInheritedUniforms(scene->getComponentArray<WaterComponent>(), &WaterComponent::shader);   break;
        default: break;
    }
}

void RenderSystem::loadPostProcess(){
    if (postProcessLoaded && !postProcessNeedReload)
        return;

    // a pass whose shader is still building aborts the attempt, so the partial
    // chain is always dropped before rebuilding
    for (int i = 0; i < (int)postProcessPasses.size(); i++){
        postProcessPasses[i].render.destroy();
        postProcessPasses[i].shader.reset();
    }
    postProcessPasses.clear();
    postProcessNeedReload = false;
    postProcessLoaded = false;
    postProcessNeedsDepth = false;
    postProcessNeedsGBuffer = false;

    const std::vector<PostProcessPass>& passes = scene->getPostProcessPasses();

    for (int i = 0; i < (int)passes.size(); i++){
        if (!passes[i].enabled)
            continue;

        PostProcessRuntime pass;
        pass.passIndex = i;

        // empty for the built-in passthrough, also on failure
        pass.customId = ShaderPool::registerCustomShader(passes[i].shader);
        pass.shader = requestShader(ShaderType::POSTPROCESS, 0, pass.customId);
        if (pass.customId != 0 && ShaderPool::isShaderBuildFailed(ShaderType::POSTPROCESS, 0, pass.customId)){
            // the pool already logged the failure; the panel marks the pass
            pass.customId = 0;
            pass.shader = requestShader(ShaderType::POSTPROCESS, 0);
        }
        // shaders may still be building (async in the editor)
        if (!pass.shader || !pass.shader->isCreated())
            return;

        ShaderData& sd = pass.shader.get()->shaderData;
        pass.render.beginLoad(PrimitiveType::TRIANGLES);
        pass.render.setShader(pass.shader.get());
        pass.textures = passes[i].textures;
        if (!loadShaderTextures(pass.textures, sd, pass.render))
            return;
        // the chain never targets the swapchain directly, renderPostProcess blits for that
        if (!pass.render.endLoad(PIP_RTT_NOBLEND, false, true, CullingMode::BACK, WindingOrder::CCW))
            return;

        pass.slotSceneColor = sd.getTextureIndexByName("u_sceneColorTexture");
        pass.slotDepth = sd.getTextureIndexByName("u_depthTexture");
        pass.slotGBuffer = sd.getTextureIndexByName("u_gbufferTexture");
        pass.slotGTAO = sd.getTextureIndexByName("u_gtaoTexture");

        if (pass.slotDepth.first != -1)
            postProcessNeedsDepth = true;
        if (pass.slotGBuffer.first != -1)
            postProcessNeedsGBuffer = true;

        // stored by name, so a renamed or removed parameter just drops
        pass.paramsVS.resolve(sd, "u_vs_params", ShaderStageType::VERTEX);
        pass.paramsFS.resolve(sd, "u_fs_params", ShaderStageType::FRAGMENT);
        pass.paramsVS.writeObject(passes[i].uniforms);
        pass.paramsFS.writeObject(passes[i].uniforms);

        postProcessPasses.push_back(std::move(pass));
    }

    postProcessLoaded = true;
    postProcessNeedUpdateUniforms = false;
}

// rewrites the pass values from the scene chain, keeping the compiled shaders
void RenderSystem::updatePostProcessUniforms(){
    // a pending reload rewrites them all, and the scene indices may have moved
    if (!postProcessNeedUpdateUniforms || !postProcessLoaded || postProcessNeedReload)
        return;

    const std::vector<PostProcessPass>& passes = scene->getPostProcessPasses();
    for (int i = 0; i < (int)postProcessPasses.size(); i++){
        PostProcessRuntime& pass = postProcessPasses[i];
        if (pass.passIndex < (int)passes.size()){
            pass.paramsVS.writeObject(passes[pass.passIndex].uniforms);
            pass.paramsFS.writeObject(passes[pass.passIndex].uniforms);
        }
    }

    postProcessNeedUpdateUniforms = false;
}

void RenderSystem::destroyPostProcess(){
    for (int i = 0; i < (int)postProcessPasses.size(); i++){
        postProcessPasses[i].render.destroy();
        postProcessPasses[i].shader.reset();
        ShaderPool::remove(ShaderType::POSTPROCESS, 0, postProcessPasses[i].customId);
    }
    postProcessPasses.clear();

    postProcessFramebuffer[0].destroy();
    postProcessFramebuffer[1].destroy();

    postProcessWidth = 0;
    postProcessHeight = 0;
    postProcessNeedsDepth = false;
    postProcessNeedsGBuffer = false;
    postProcessNeedReload = false;
    postProcessNeedUpdateUniforms = false;
    postProcessLoaded = false;
}

bool RenderSystem::ensurePostProcessFramebuffers(unsigned int width, unsigned int height){
    if (width == 0 || height == 0)
        return false;

    const ColorFormat format = getSceneColorFormat();
    if (postProcessFramebuffer[0].isCreated() && postProcessWidth == width && postProcessHeight == height &&
            postProcessFramebuffer[0].getColorFormat() == format)
        return true;

    // the chain ping-pongs between the two; its last pass writes the real destination
    for (int i = 0; i < 2; i++){
        postProcessFramebuffer[i].destroy();
        postProcessFramebuffer[i].setColorAttachments(1, &format);
        postProcessFramebuffer[i].setWidth(width);
        postProcessFramebuffer[i].setHeight(height);
        postProcessFramebuffer[i].setMinFilter(TextureFilter::LINEAR);
        postProcessFramebuffer[i].setMagFilter(TextureFilter::LINEAR);
        postProcessFramebuffer[i].setWrapU(TextureWrap::CLAMP_TO_EDGE);
        postProcessFramebuffer[i].setWrapV(TextureWrap::CLAMP_TO_EDGE);
        postProcessFramebuffer[i].create();
    }

    postProcessWidth = width;
    postProcessHeight = height;

    return postProcessFramebuffer[0].isCreated() && postProcessFramebuffer[1].isCreated();
}

bool RenderSystem::preparePostProcess(unsigned int width, unsigned int height, bool& bloom, bool& toneMapping){
    const bool wantsBloom = scene->isBloomEnabled();
    const bool wantsToneMapping = needsToneMapping();
    if (wantsBloom){
        loadBloom();
    }
    if (wantsToneMapping){
        loadToneMapping();
    }

    const bool runsPasses = postProcessLoaded && !postProcessPasses.empty();
    const bool bloomReady = wantsBloom && bloomLoaded;
    const bool toneMappingReady = wantsToneMapping && toneMappingLoaded;
    bloom = false;
    toneMapping = false;
    if (!(runsPasses || bloomReady || toneMappingReady) || !ensurePostProcessFramebuffers(width, height))
        return false;

    // a view too small to halve has no bloom levels
    bloom = bloomReady && ensureBloomFramebuffers(width, height);
    toneMapping = toneMappingReady;
    return runsPasses || bloom || toneMapping;
}

void RenderSystem::renderPostProcess(FramebufferRender* destination, bool bloom, bool toneMapping){
    // depth of this frame; the G-buffer normal only exists while SSR is on
    TextureRender* depthTexture = currentSceneDepthTexture ? currentSceneDepthTexture : &emptyBlack;
    TextureRender* gbufferTexture = &emptyBlack;
    if (postProcessNeedsGBuffer && gbufferFramebuffer.isCreated()){
        gbufferTexture = &gbufferFramebuffer.getRender().getColorAttachmentTexture(1);
    }
    TextureRender* gtaoTexture = currentGTAOTexture ? currentGTAOTexture : &emptyWhite;

    // the color pass (or the SSR composite) was redirected into buffer 0
    TextureRender* input = &postProcessFramebuffer[0].getRender().getColorTexture();
    int pingPong = 1;

    // the engine stages run alone while the user passes are still loading
    const int passCount = postProcessLoaded ? (int)postProcessPasses.size() : 0;
    int stagesLeft = (bloom ? 1 : 0) + (toneMapping ? 1 : 0) + passCount;

    // the last stage writes the destination, the others the next buffer
    auto nextTarget = [&](){
        return (destination && --stagesLeft == 0) ? destination : &postProcessFramebuffer[pingPong].getRender();
    };
    auto advance = [&](FramebufferRender* target){
        if (target != destination){
            input = &target->getColorTexture();
            pingPong = 1 - pingPong;
        }
    };

    if (bloom){
        FramebufferRender* target = nextTarget();
        renderBloom(input, target);
        advance(target);
    }

    if (toneMapping){
        FramebufferRender* target = nextTarget();
        renderToneMapping(input, target);
        advance(target);
    }

    updatePostProcessUniforms();

    for (int i = 0; i < passCount; i++){
        PostProcessRuntime& pass = postProcessPasses[i];
        FramebufferRender* target = nextTarget();

        startFullscreenPass(postProcessPassRender, target);
        if (pass.render.beginDraw(PIP_RTT_NOBLEND)){
            if (ShaderTextures::isFramebufferOutdated(pass.textures))
                loadShaderTextures(pass.textures, pass.shader.get()->shaderData, pass.render);
            pass.render.addTexture(pass.slotSceneColor, ShaderStageType::FRAGMENT, input);
            pass.render.addTexture(pass.slotDepth, ShaderStageType::FRAGMENT, depthTexture);
            pass.render.addTexture(pass.slotGBuffer, ShaderStageType::FRAGMENT, gbufferTexture);
            pass.render.addTexture(pass.slotGTAO, ShaderStageType::FRAGMENT, gtaoTexture);
            const Vector2 resolution((float)postProcessWidth, (float)postProcessHeight);
            applyParameters(pass.render, pass.paramsVS, effectView, resolution);
            applyFragmentParameters(pass.render, pass.paramsFS, effectView, resolution, false);
            pass.render.draw(0, 3, 1);
        }
        postProcessPassRender.endRenderPass();

        advance(target);
    }

    // the swapchain is written by the blit pass, which handles the GL orientation flip
    if (!destination){
        const Rect viewport = Engine::getViewRect();
        renderBlit(input, nullptr, &viewport);
    }
}

void RenderSystem::loadBloom(){
    if (bloomLoaded)
        return;

    // the shaders may still be building (async in the editor)
    bloomDownShader = requestShader(ShaderType::BLOOM_DOWNSAMPLE, 0);
    bloomUpShader = requestShader(ShaderType::BLOOM_UPSAMPLE, 0);
    if (!bloomDownShader || !bloomDownShader->isCreated() || !bloomUpShader || !bloomUpShader->isCreated())
        return;

    bloomDownRender.beginLoad(PrimitiveType::TRIANGLES);
    bloomDownRender.setShader(bloomDownShader.get());
    bloomDownSlotParams = bloomDownShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::BLOOM_DOWNSAMPLE_FS_PARAMS);
    if (!bloomDownRender.endLoad(PIP_RTT_NOBLEND, false, true, CullingMode::BACK, WindingOrder::CCW))
        return;

    bloomUpRender.beginLoad(PrimitiveType::TRIANGLES);
    bloomUpRender.setShader(bloomUpShader.get());
    bloomUpSlotParams = bloomUpShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::BLOOM_UPSAMPLE_FS_PARAMS);
    if (!bloomUpRender.endLoad(PIP_RTT_NOBLEND, false, true, CullingMode::BACK, WindingOrder::CCW))
        return;

    bloomLoaded = true;
}

void RenderSystem::destroyBloom(){
    if (bloomLoaded){
        bloomDownRender.destroy();
        bloomUpRender.destroy();
    }
    if (bloomDownShader){
        bloomDownShader.reset();
        ShaderPool::remove(ShaderType::BLOOM_DOWNSAMPLE, 0);
    }
    if (bloomUpShader){
        bloomUpShader.reset();
        ShaderPool::remove(ShaderType::BLOOM_UPSAMPLE, 0);
    }

    destroyBloomFramebuffers();
    bloomDownCompute.destroy();
    bloomComputeReady = bloomComputeFailed = false;

    bloomDownSlotParams = -1;
    bloomUpSlotParams = -1;
    bloomLoaded = false;
}

bool RenderSystem::ensureBloomFramebuffers(unsigned int width, unsigned int height){
    if (width < 4 || height < 4)
        return false;

    const ColorFormat format = getSceneColorFormat();
    if (bloomLevels > 0 && bloomWidth == width && bloomHeight == height && bloomDownFramebuffer[0].getColorFormat() == format)
        return true;

    if (bloomDownFramebuffer[0].getColorFormat() != format){
        bloomDownCompute.destroy();
        bloomComputeReady = bloomComputeFailed = false;
    }
    destroyBloomFramebuffers();

    // halving down to a level about 8 pixels high keeps the glow the same share of any view
    int levels = 1;
    const unsigned int shortSide = std::min(width, height);
    while (levels < BLOOM_MAX_LEVELS && (shortSide >> (levels + 1)) >= 8)
        levels++;

    auto configureLevel = [&format](Framebuffer& framebuffer, unsigned int levelWidth, unsigned int levelHeight){
        framebuffer.setColorAttachments(1, &format);
        framebuffer.setWidth(levelWidth);
        framebuffer.setHeight(levelHeight);
        framebuffer.setMinFilter(TextureFilter::LINEAR);
        framebuffer.setMagFilter(TextureFilter::LINEAR);
        framebuffer.setWrapU(TextureWrap::CLAMP_TO_EDGE);
        framebuffer.setWrapV(TextureWrap::CLAMP_TO_EDGE);
    };

    for (int i = 0; i < levels; i++){
        const unsigned int levelWidth = std::max(1u, width >> (i + 1));
        const unsigned int levelHeight = std::max(1u, height >> (i + 1));
        // Allocate the downsample target only once we know which pass writes it.
        configureLevel(bloomDownFramebuffer[i], levelWidth, levelHeight);
        if (i + 1 < levels){
            configureLevel(bloomUpFramebuffer[i], levelWidth, levelHeight);
            bloomUpFramebuffer[i].create();
            if (!bloomUpFramebuffer[i].isCreated()){
                destroyBloomFramebuffers();
                return false;
            }
        }
    }

    bloomLevels = levels;
    bloomWidth = width;
    bloomHeight = height;

    return true;
}

void RenderSystem::destroyBloomFramebuffers(){
    for (int i = 0; i < BLOOM_MAX_LEVELS; i++){
        bloomDownImages[i].destroyTexture();
        bloomDownFramebuffer[i].destroy();
        bloomUpFramebuffer[i].destroy();
    }
    bloomLevels = 0;
    bloomWidth = 0;
    bloomHeight = 0;
}

bool RenderSystem::prepareBloomCompute(ColorFormat format){
    if (bloomComputeReady) return true;
    if (bloomComputeFailed) return false;
    if (!TextureRender::supportsStorageImage(format)){
        bloomComputeFailed = true;
        return false;
    }
    const auto result = requestCompute(ShaderType::BLOOM_DOWNSAMPLE_COMPUTE, format == ColorFormat::RGBA16F ? 1 : 0);
    if (result.state == ResourceLoadState::Loading || result.state == ResourceLoadState::NotStarted)
        return false;
    bloomComputeReady = result.state == ResourceLoadState::Finished && bloomDownCompute.create(result.data);
    bloomComputeFailed = !bloomComputeReady;
    return bloomComputeReady;
}

void RenderSystem::renderBloom(TextureRender* source, FramebufferRender* destination){
    const float threshold = std::max(scene->getBloomThreshold(), 0.0f);
    const float knee = threshold * std::clamp(scene->getBloomKnee(), 0.0f, 1.0f);
    ShaderData& downData = bloomDownShader.get()->shaderData;
    ShaderData& upData = bloomUpShader.get()->shaderData;
    const std::pair<int, int> downSource = downData.getTextureIndex(TextureShaderType::SCENECOLORTEXTURE);
    const std::pair<int, int> upSource = upData.getTextureIndex(TextureShaderType::SCENECOLORTEXTURE);
    const std::pair<int, int> upBase = upData.getTextureIndex(TextureShaderType::BLOOMTEXTURE);

    TextureRender* downLevels[BLOOM_MAX_LEVELS];
    TextureRender* input = source;
    unsigned int width = bloomWidth, height = bloomHeight;
    const ColorFormat format = bloomDownFramebuffer[0].getColorFormat();
    // Amortize the graphics/compute switch over the large reductions at the head
    // of the chain. Once a level needs the fragment pass, stay on graphics.
    constexpr uint64_t minScenePixels = 1920u * 1080u;
    constexpr uint64_t minSourcePixels = 256u * 256u;
    const FilterPath path = scene->getBloomFilterPath();
    bool compute = path == FilterPath::COMPUTE || (path == FilterPath::AUTO &&
        uint64_t(width) * height >= minScenePixels && !SystemRender::preferFragmentBloomAndGTAO());
    for (int i = 0; i < bloomLevels; i++){
        fs_bloom_down.params = Vector4(1.0f / width, 1.0f / height, i == 0 ? 1.0f : 0.0f, 0.0f);
        fs_bloom_down.threshold = Vector4(threshold, knee, 0.0f, 0.0f);

        // Odd dimensions shift the sampling grid, so adjacent taps no longer coincide.
        compute = compute && width % 2 == 0 && height % 2 == 0 &&
            (path == FilterPath::COMPUTE || uint64_t(width) * height >= minSourcePixels);
        if (compute && i == 0) compute = prepareBloomCompute(format);
        Framebuffer& target = bloomDownFramebuffer[i];
        TextureRender& image = bloomDownImages[i];
        width = target.getWidth();
        height = target.getHeight();
        if (compute){
            if ((image.isCreated() || image.createStorageImage("Bloom downsample", width, height, format)) &&
                bloomDownCompute.dispatch((width + 7) / 8, (height + 7) / 8, 1, {},
                    {{"u_fs_bloomDownParams", &fs_bloom_down, sizeof(fs_bloom_down)}},
                    {{"bloomLevel", &image}}, {{"u_sceneColorTexture", input}})){
                if (target.isCreated()) target.destroy();
                input = downLevels[i] = &image;
                continue;
            }
            Log::warn("Bloom compute downsample failed, using fragment filter");
            bloomDownCompute.destroy();
            compute = bloomComputeReady = false;
            bloomComputeFailed = true;
        }

        if (image.isCreated()) image.destroyTexture();
        if (!target.isCreated()){
            target.create();
            if (!target.isCreated()){
                renderBlit(source, destination, nullptr);
                return;
            }
        }
        startFullscreenPass(bloomPassRender, &target.getRender());
        if (bloomDownRender.beginDraw(PIP_RTT_NOBLEND)){
            bloomDownRender.addTexture(downSource, ShaderStageType::FRAGMENT, input);
            bloomDownRender.applyUniformBlock(bloomDownSlotParams, sizeof(fs_bloom_down_t), &fs_bloom_down);
            bloomDownRender.draw(0, 3, 1);
        }
        bloomPassRender.endRenderPass();
        input = downLevels[i] = &target.getRender().getColorTexture();
    }

    Vector2 texel(1.0f / width, 1.0f / height);
    // back up, each level spreading the smaller one over its own
    const float spread = std::clamp(scene->getBloomRadius(), 0.0f, 1.0f);
    for (int i = bloomLevels - 2; i >= 0; i--){
        fs_bloom_up.params = Vector4(texel.x, texel.y, spread, 0.0f);
        startFullscreenPass(bloomPassRender, &bloomUpFramebuffer[i].getRender());
        if (bloomUpRender.beginDraw(PIP_RTT_NOBLEND)){
            bloomUpRender.addTexture(upSource, ShaderStageType::FRAGMENT, input);
            bloomUpRender.addTexture(upBase, ShaderStageType::FRAGMENT, downLevels[i]);
            bloomUpRender.applyUniformBlock(bloomUpSlotParams, sizeof(fs_bloom_up_t), &fs_bloom_up);
            bloomUpRender.draw(0, 3, 1);
        }
        bloomPassRender.endRenderPass();
        input = &bloomUpFramebuffer[i].getRender().getColorTexture();
        texel = Vector2(1.0f / (float)bloomUpFramebuffer[i].getWidth(), 1.0f / (float)bloomUpFramebuffer[i].getHeight());
    }

    // the glow over the scene
    fs_bloom_up.params = Vector4(texel.x, texel.y, std::max(scene->getBloomIntensity(), 0.0f), 1.0f);
    startFullscreenPass(bloomPassRender, destination);
    if (bloomUpRender.beginDraw(PIP_RTT_NOBLEND)){
        bloomUpRender.addTexture(upSource, ShaderStageType::FRAGMENT, input);
        bloomUpRender.addTexture(upBase, ShaderStageType::FRAGMENT, source);
        bloomUpRender.applyUniformBlock(bloomUpSlotParams, sizeof(fs_bloom_up_t), &fs_bloom_up);
        bloomUpRender.draw(0, 3, 1);
    }
    bloomPassRender.endRenderPass();
}

bool RenderSystem::isHDRActive() const{
    return scene->isHDREnabled() && FramebufferRender::isColorFormatSupported(ColorFormat::RGBA16F);
}

bool RenderSystem::wantsPostProcess(const CameraComponent& camera) const{
    return (scene->isBloomEnabled() || needsToneMapping() || !scene->getPostProcessPasses().empty()) &&
        (Engine::getMainScene() == scene || camera.renderToTexture);
}

bool RenderSystem::needsToneMapping() const{
    return isHDRActive() || scene->getExposure() != 1.0f || scene->getToneMapping() != ToneMapping::NONE;
}

ColorFormat RenderSystem::getSceneColorFormat() const{
    return isHDRActive() ? ColorFormat::RGBA16F : ColorFormat::RGBA;
}

void RenderSystem::loadToneMapping(){
    if (toneMappingLoaded)
        return;

    // the shader may still be building (async in the editor)
    toneMappingShader = requestShader(ShaderType::TONEMAP, 0);
    if (!toneMappingShader || !toneMappingShader->isCreated())
        return;

    toneMappingRender.beginLoad(PrimitiveType::TRIANGLES);
    toneMappingRender.setShader(toneMappingShader.get());
    toneMappingSlotParams = toneMappingShader.get()->shaderData.getUniformBlockIndex(UniformBlockType::TONEMAP_FS_PARAMS);
    if (!toneMappingRender.endLoad(PIP_RTT_NOBLEND, false, true, CullingMode::BACK, WindingOrder::CCW))
        return;

    toneMappingLoaded = true;
}

void RenderSystem::destroyToneMapping(){
    if (toneMappingLoaded){
        toneMappingRender.destroy();
    }
    if (toneMappingShader){
        toneMappingShader.reset();
        ShaderPool::remove(ShaderType::TONEMAP, 0);
    }

    toneMappingSlotParams = -1;
    toneMappingLoaded = false;
}

void RenderSystem::renderToneMapping(TextureRender* source, FramebufferRender* destination){
    fs_tone_mapping.params = Vector4(std::max(scene->getExposure(), 0.0f), (float)scene->getToneMapping(), 0.0f, 0.0f);

    startFullscreenPass(postProcessPassRender, destination);
    if (toneMappingRender.beginDraw(PIP_RTT_NOBLEND)){
        ShaderData& sd = toneMappingShader.get()->shaderData;
        toneMappingRender.addTexture(sd.getTextureIndex(TextureShaderType::SCENECOLORTEXTURE), ShaderStageType::FRAGMENT, source);
        toneMappingRender.applyUniformBlock(toneMappingSlotParams, sizeof(fs_tone_mapping_t), &fs_tone_mapping);
        toneMappingRender.draw(0, 3, 1);
    }
    postProcessPassRender.endRenderPass();
}

void RenderSystem::presentFramebufferToSwapchain(Framebuffer* source){
    if (!source || !source->isCreated())
        return;

    loadBlit();
    if (!blitLoaded)
        return;

    // the scene passes already letterboxed into the composite, so copy it 1:1
    const Rect viewport(0, 0, (float)System::instance().getScreenWidth(), (float)System::instance().getScreenHeight());
    renderBlit(&source->getRender().getColorTexture(), nullptr, &viewport);
}

void RenderSystem::destroyMesh(Entity entity, MeshComponent& mesh, bool clearAssets){
    unsettleSprite(entity);
    InstancedMeshComponent* instmesh = scene->findComponent<InstancedMeshComponent>(entity);
    TerrainComponent* terrain = scene->findComponent<TerrainComponent>(entity);
    skinCaches.erase(entity);
    instanceComputes.erase(entity);
    if (instmesh && instmesh->gpuInstanceSource != NULL_ENTITY){
        instmesh->gpuInstanceSource = NULL_ENTITY;
        instmesh->needUpdateInstances = true;
    }
    const bool preserveAssets = mesh.needReload && !clearAssets;
    // a reload keeps its place among the scene readers until it loads again
    if (!preserveAssets){
        sceneColorReaders.erase(entity);
        sceneDepthReaders.erase(entity);
        mesh.readsSceneColor = false;
        mesh.readsSceneDepth = false;
    }

    for (int i = 0; i < mesh.numSubmeshes; i++){

        Submesh& submesh = mesh.submeshes[i];
        if (!preserveAssets){
            //Destroy shader
            if (submesh.shader){
                submesh.shader.reset();
                ShaderPool::remove(submesh.colorShaderType, submesh.shaderProperties, submesh.customShaderId);
            }
            // depth shader may have been loaded for shadows and/or the depth pre-pass
            if (submesh.depthShader){
                submesh.depthShader.reset();
                ShaderPool::remove(ShaderType::DEPTH, submesh.depthShaderProperties, submesh.customDepthShaderId);
            }
            // G-buffer shader may have been loaded for SSR
            if (submesh.gbufferShader){
                submesh.gbufferShader.reset();
                ShaderPool::remove(ShaderType::GBUFFER, submesh.gbufferShaderProperties, submesh.customGBufferShaderId);
            }

            //Destroy texture
            submesh.material.baseColorTexture.destroy();
            submesh.material.metallicRoughnessTexture.destroy();
            submesh.material.normalTexture.destroy();
            submesh.material.occlusionTexture.destroy();
            submesh.material.emissiveTexture.destroy();
            ShaderTextures::destroy(submesh.material.shaderTextures);
        }

        submesh.lodIndices.getRender()->destroyBuffer();
        if (!preserveAssets){
            submesh.lodIndices.clearAll();
            submesh.lodData.reset();
            submesh.lodKey = 0;
        }

        //Destroy render
        submesh.render.destroy();
        submesh.depthRender.destroy();
        submesh.gbufferRender.destroy();

        //Shaders uniforms
        submesh.slotVSParams = -1;
        submesh.slotFSParams = -1;
        submesh.slotFSTexCoordSets = -1;
        submesh.slotVSFade = -1;
        submesh.slotFSLighting = -1;
        submesh.slotFSReflectionProbe = -1;
        submesh.slotVSSprite = -1;
        submesh.slotFSShadows = -1;
        submesh.sizeFSShadows = 0;
        submesh.slotSceneColor = {-1, -1};
        submesh.slotSceneDepth = {-1, -1};
        submesh.slotVSSkinning = -1;
        submesh.slotVSMorphTarget = -1;
        submesh.slotVSTerrain = -1;
        submesh.slotFSTerrainLayers = -1;

        submesh.slotVSDepthParams = -1;
        submesh.slotVSDepthFade = -1;
        submesh.slotVSDepthSprite = -1;
        submesh.slotFSDepthMaterial = -1;
        submesh.sizeFSDepthMaterial = 0;
        submesh.slotVSDepthSkinning = -1;
        submesh.slotVSDepthMorphTarget = -1;
        submesh.slotVSDepthTerrain = -1;

        submesh.slotVSGBufferParams = -1;
        submesh.sizeVSGBufferParams = 0;
        submesh.slotFSGBufferMaterial = -1;
        submesh.slotVSGBufferSprite = -1;
        submesh.slotVSGBufferSkinning = -1;
        submesh.slotVSGBufferMorphTarget = -1;
        submesh.slotVSGBufferTerrain = -1;
        submesh.slotFSGBufferTerrainLayers = -1;

        submesh.paramsVS.clear();
        submesh.paramsFS.clear();
        submesh.depthParamsVS.clear();
        submesh.depthParamsFS.clear();
        submesh.gbufferParamsVS.clear();
        submesh.gbufferParamsFS.clear();
    }

    if (terrain){
        //Destroy terrain texture
        if (!preserveAssets){
            terrain->heightMap.destroy();
            for (Texture& blendMap : terrain->blendMaps){
                blendMap.destroy();
            }
            terrain->materialMap.destroy();
            for (TerrainSurfaceLayer& layer : terrain->surfaceLayers){
                forEachTerrainLayerTexture(layer, [](Texture& texture){ texture.destroy(); });
            }
            destroyTerrainDetailArray(entity);
        }

        //Destroy terrain buffer
        for (int v = 0; v < MAX_TERRAIN_VIEWS; v++){
            for (int s = 0; s < 2; s++){
                terrain->views[v].nodesbuffer[s].getRender()->destroyBuffer();
            }
        }
    }

    if (instmesh){
        //Destroy instmesh buffer, a new load needs its attributes
        if (!preserveAssets){
            instmesh->buffer.clear();
        }
        instmesh->buffer.getRender()->destroyBuffer();
    }

    //Destroy buffer
    if (!preserveAssets){
        mesh.buffer.clearAll();
        mesh.indices.clearAll();
    }
    mesh.buffer.getRender()->destroyBuffer();
    mesh.indices.getRender()->destroyBuffer();
    if (SkinComponent* skin = scene->findComponent<SkinComponent>(entity)){
        skin->bonesBuffer.destroyBuffer();
        skin->bonesTexture.destroyTexture();
    }
    for (int i = 0; i < mesh.numExternalBuffers; i++){
        if (!preserveAssets){
            mesh.eBuffers[i].clearAll();
        }
        mesh.eBuffers[i].getRender()->destroyBuffer();
    }

    if (mesh.needReload){
        // Reload destroys GPU objects immediately; reset load state synchronously so
        // update() can call loadMesh in the same frame.
        // Queuing changeDestroy would leave mesh.loaded true until later, so draw()
        // could run with stale bindings and trip Sokol validation.
        mesh.loaded = false;
        mesh.loadCalled = false;
    }else if (mesh.loadCalled){
        SystemRender::addQueueCommand(&changeDestroy, new check_load_t{scene, entity});
    }
}

void RenderSystem::prepareMeshForDataReload(Entity entity, MeshComponent& mesh){
    // A structural model reload replaces submesh and external-buffer counts. Tear down using
    // the old counts before MeshSystem mutates them, while retaining the synchronous reload state.
    mesh.needReload = true;
    destroyMesh(entity, mesh, true);
}

uint32_t RenderSystem::getUIShaderProperties(bool hasTexture, bool isText, bool isRichText){
    // a text samples its font atlas, without vertex colors
    return ShaderPool::getUIProperties(hasTexture && !isText, hasTexture && isText, false, !(hasTexture && isText), hasTexture && isRichText);
}

// as a load ends, since one that waits runs again each frame
static void reportFailedShader(const std::string& shader, uint16_t usedId){
    if (!shader.empty() && usedId == 0)
        Log::error("Custom shader '%s' failed to compile; using the built-in shader", shader.c_str());
}

bool RenderSystem::loadUI(Entity entity, UIComponent& ui, uint16_t pipelines, bool isText){

    if (!Engine::isViewLoaded()) 
        return false;

    ui.texture.setAlphaBorderAuto(true);

    ObjectRender& render = ui.render;

    render.beginLoad(ui.primitiveType);

    TextComponent* text = isText ? scene->findComponent<TextComponent>(entity) : NULL;

    ui.shaderProperties = getUIShaderProperties(hasTexture(ui.texture), isText, text && text->richText);
    const std::string& uiShaderSrc = ui.shader.empty() ? scene->getDefaultCustomShader(ShaderType::UI) : ui.shader;
    ui.customShaderId = ShaderPool::registerCustomShader(uiShaderSrc);
    ui.shaderRender = requestShader(ShaderType::UI, ui.shaderProperties, ui.customShaderId, entity);
    if (!ui.shaderRender->isCreated()){
        // A custom shader that failed to compile falls back to the built-in shader (so the
        // object stays visible and loading finishes); retried after its source changes.
        if (ui.customShaderId != 0 && ShaderPool::isShaderBuildFailed(ShaderType::UI, ui.shaderProperties, ui.customShaderId)){
            ui.customShaderId = 0;
            ui.shaderRender = requestShader(ShaderType::UI, ui.shaderProperties, 0, entity);
        }
        if (!ui.shaderRender->isCreated())
            return false;
    }
    render.setShader(ui.shaderRender.get());
    ShaderData& shaderData = ui.shaderRender.get()->shaderData;

    ui.slotVSParams = shaderData.getUniformBlockIndex(UniformBlockType::UI_VS_PARAMS);
    ui.slotFSParams = shaderData.getUniformBlockIndex(UniformBlockType::UI_FS_PARAMS);
    ui.paramsVS.resolve(shaderData, "u_vs_params", ShaderStageType::VERTEX);
    ui.paramsFS.resolve(shaderData, "u_fs_params", ShaderStageType::FRAGMENT);
    const ShaderUniformValues* inheritedUniforms = scene->getInheritedShaderUniforms(ShaderType::UI, ui.shader);
    ui.paramsVS.writeObject(ui.shaderUniforms, inheritedUniforms);
    ui.paramsFS.writeObject(ui.shaderUniforms, inheritedUniforms);
    ui.needUpdateShaderUniforms = false;

    size_t bufferSize;
    size_t minBufferSize;

    bufferSize = ui.buffer.getSize();
    minBufferSize = ui.minBufferCount * ui.buffer.getStride();
    if (minBufferSize > bufferSize)
        bufferSize = minBufferSize;

    if (bufferSize == 0)
        return false;

    ui.buffer.getRender()->createBuffer(bufferSize, ui.buffer.getData(), ui.buffer.getType(), ui.buffer.getUsage());
    if (ui.buffer.isRenderAttributes()) {
        for (auto const &attr : ui.buffer.getAttributes()) {
            render.addAttribute(shaderData.getAttrIndex(attr.first), ui.buffer.getRender(), attr.second.getElements(), attr.second.getDataType(), ui.buffer.getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
        }
    }
    if (ui.buffer.getUsage() != BufferUsage::IMMUTABLE){
        ui.needUpdateBuffer = true;
    }

    bufferSize = ui.indices.getSize();
    minBufferSize = ui.minIndicesCount * ui.indices.getStride();
    if (minBufferSize > bufferSize)
        bufferSize = minBufferSize;

    if (ui.indices.getCount() > 0){
        ui.indices.getRender()->createBuffer(bufferSize, ui.indices.getData(), ui.indices.getType(), ui.indices.getUsage());
        ui.vertexCount = ui.indices.getCount();
        Attribute indexattr = ui.indices.getAttributes()[AttributeType::INDEX];
        render.setIndex(ui.indices.getRender(), indexattr.getDataType(), indexattr.getOffset());
        if (ui.indices.getUsage() != BufferUsage::IMMUTABLE){
            ui.needUpdateBuffer = true;
        }
    }else{
        ui.vertexCount = ui.buffer.getCount();
    }

    if (TextureRender* textureRender = ui.texture.getRender(&emptyWhite)){
        if (!textureRender->isCreated()){
            return false;
        }
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::UI), ShaderStageType::FRAGMENT, textureRender);
    }
    if (text){
        text->slotVSTextParams = shaderData.getUniformBlockIndex(UniformBlockType::UI_VS_TEXT_PARAMS);
        // each range draws with its own
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::TEXTICON), ShaderStageType::FRAGMENT, &emptyWhite);
    }
    if (!loadShaderTextures(ui.shaderTextures, shaderData, render)){
        return false;
    }

    ui.needUpdateTexture = false;

    if (!render.endLoad(pipelines, false, true, CullingMode::BACK, WindingOrder::CCW)){
        return false;
    }

    reportFailedShader(uiShaderSrc, ui.customShaderId);
    ui.needReload = false;
    ui.needUpdateAABB = true;
    ui.loadCalled = true;
    SystemRender::addQueueCommand(&changeLoaded, new check_load_t{scene, entity});

    return true;
}

void RenderSystem::drawText(TextComponent& text, UIComponent& ui){
    ObjectRender& render = ui.render;
    const std::pair<int, int> iconSlot = ui.shaderRender.get()->shaderData.getTextureIndex(TextureShaderType::TEXTICON);

    vs_rich_text_t richParams = {};
    if (text.richText){
        richParams.time.x = effectView.time;
        const std::vector<TextEffect>& effects = text.layout->text.effects;
        for (size_t i = 0; i < effects.size(); i++){
            const std::array<float, 7>& values = effects[i].values;
            richParams.effects[i * 2] = Vector4((float)effects[i].type + 1.0f, values[0], values[1], values[2]);
            richParams.effects[i * 2 + 1] = Vector4(values[3], values[4], values[5], values[6]);
        }
    }

    for (const TextRange& range : text.layout->ranges){
        size_t visible = range.characters.size();
        // a reveal at the end also shows what follows the last letter
        if (text.visibleCharacters >= 0 && (size_t)text.visibleCharacters < text.charPositions.size())
            visible = std::lower_bound(range.characters.begin(), range.characters.end(), (unsigned int)text.visibleCharacters) - range.characters.begin();
        if (visible == 0)
            continue;

        Vector4 color = text.layout->placeholderColor.value_or(ui.color);
        if (range.layer == TextLayer::SHADOW){
            color = text.shadowColor;
        }else if (range.layer == TextLayer::OUTLINE){
            color = text.outlineColor;
        }else if (range.layer == TextLayer::BACKGROUND && !text.richText){
            // a plain text has no colors in its vertices, and no other background
            color = text.selectionColor;
        }

        if (text.richText){
            richParams.color = Vector4(color.x, color.y, color.z, (range.layer == TextLayer::GLYPHS) ? 1.0f : color.w);
            render.applyUniformBlock(text.slotVSTextParams, sizeof(vs_rich_text_t), &richParams);
            color = Vector4(1.0f, 1.0f, 1.0f, ui.color.w);

            if (range.texture >= 0){
                TextRichData& rich = text.rich.edit();
                Texture& texture = (range.texture == 0) ? rich.iconTexture : rich.imageTextures[range.texture - 1];
                TextureRender* icon = texture.getRender(&emptyWhite);
                if (!icon || !icon->isCreated())
                    continue;
                render.addTexture(iconSlot, ShaderStageType::FRAGMENT, icon);
            }
        }else if (range.layer != TextLayer::GLYPHS){
            color.w *= ui.color.w;
        }
        render.applyUniformBlock(ui.slotFSParams, sizeof(float) * 4, &color);

        render.draw(range.first * 6, (unsigned int)visible * 6, 1);
    }
}

bool RenderSystem::drawUI(UIComponent& ui, Transform& transform, PipelineType pipType, TextComponent* text){
    flushSpriteBatch();
    if (ui.loaded && ui.buffer.getSize() > 0){

        if (ui.needUpdateTexture || ui.texture.isFramebufferOutdated() || ShaderTextures::isFramebufferOutdated(ui.shaderTextures)){
            ui.texture.setAlphaBorderAuto(true);
            ui.needUpdateTexture = !updateTextures(ui.texture, TextureShaderType::UI, &emptyWhite, ui.shaderTextures, ui.shaderRender->shaderData, ui.render);

            // the letters of a text are placed for its new atlas
            if (ui.needUpdateTexture && (text || !keepsTexture(ui.render, currentTarget)))
                return true;
        }


        ObjectRender& render = ui.render;

        if (!render.beginDraw(pipType)){
            ui.needReload = true;
            return false;
        }
        vs_mvp_t vsParams = {transform.modelViewProjectionMatrix, pixelSnap};
        render.applyUniformBlock(ui.slotVSParams, sizeof(vs_mvp_t), &vsParams);
        applyParameters(render, ui, scene, ShaderType::UI, transform.modelMatrix, effectView, passResolution);
        if (text && text->layout){
            drawText(*text, ui);
        }else{
            //Color
            render.applyUniformBlock(ui.slotFSParams, sizeof(float) * 4, &ui.color);
            render.draw(0, ui.vertexCount, 1);
        }

    }

    return true;
}

void RenderSystem::destroyUI(Entity entity, UIComponent& ui){
    TextComponent* text = scene->findComponent<TextComponent>(entity);

    if (!ui.needReload){
        //Destroy shader
        if (ui.shaderRender){
            ui.shaderRender.reset();
            ShaderPool::remove(ShaderType::UI, ui.shaderProperties, ui.customShaderId);
        }

        //Destroy texture
        ui.texture.destroy();
        ShaderTextures::destroy(ui.shaderTextures);
    }

    //Destroy render
    ui.render.destroy();

    //Destroy buffer
    if (!ui.needReload){
        ui.buffer.clearAll();
        ui.indices.clearAll();
    }
    ui.buffer.getRender()->destroyBuffer();
    ui.indices.getRender()->destroyBuffer();

    if (text){
        text->needReloadAtlas = true;
    }

    //Shaders uniforms
    ui.slotVSParams = -1;
    ui.slotFSParams = -1;
    ui.paramsVS.clear();
    ui.paramsFS.clear();

    if (ui.loadCalled){
        SystemRender::addQueueCommand(&changeDestroy, new check_load_t{scene, entity});
    }
}

uint32_t RenderSystem::getPointsShaderProperties(const PointsComponent& points){
    const bool textured = hasTexture(points.texture);
    return ShaderPool::getPointsProperties(textured, false, true, textured && points.hasTextureRect);
}

// Cache birth attributes by slot. The CPU sends active slot/age pairs and only
// resends the five seed vectors when a slot is born or the buffer is recreated.
struct RenderSystem::PointCompute {
    BufferRender commands, seeds, vertices;
    BufferRender keys, sorted;
    unsigned int sortCapacity = 0;
    std::vector<Vector4> data;
    unsigned int capacity = 0;
    unsigned int commandBytes = 0;

    ~PointCompute(){
        commands.destroyBuffer();
        seeds.destroyBuffer();
        vertices.destroyBuffer();
        keys.destroyBuffer();
        sorted.destroyBuffer();
    }

    bool sort(ComputeRender& program, unsigned int active, const Matrix4& model, const Vector3& direction){
        // Each dispatch compares disjoint pairs. Complete the last eight
        // strides of each bitonic merge in workgroup memory.
        constexpr unsigned int tile = 256;
        unsigned int padded = tile;
        while (padded < active) padded *= 2;
        if (padded > sortCapacity){
            keys.destroyBuffer();
            sorted.destroyBuffer();
            if (!keys.createBuffer(padded * 2 * sizeof(float), nullptr, BufferType::STORAGE_BUFFER, BufferUsage::IMMUTABLE) ||
                !sorted.createBuffer(padded * sizeof(PointRenderData), nullptr, BufferType::VERTEX_STORAGE_BUFFER, BufferUsage::IMMUTABLE))
                return false;
            sortCapacity = padded;
        }
        struct {
            Vector4 params;
            Vector4 direction;
            Matrix4 model;
        } uniforms = {Vector4(float(active), 0, 0, float(padded)), Vector4(direction, 0), model};
        const std::vector<ComputeRender::Storage> buffers = {{"Source", &vertices}, {"Keys", &keys}, {"Sorted", &sorted}};
        const std::vector<ComputeRender::Uniforms> blocks = {{"Sort", &uniforms, sizeof(uniforms)}};
        for (unsigned int span = tile; span <= padded; span *= 2){
            uniforms.params.y = float(span);
            for (unsigned int stride = span / 2; stride >= tile; stride /= 2){
                uniforms.params.z = float(stride);
                if (!program.dispatch(padded / tile, 1, 1, buffers, blocks)) return false;
            }
            uniforms.params.z = 0;
            if (!program.dispatch(padded / tile, 1, 1, buffers, blocks)) return false;
        }
        return true;
    }

    bool submit(ComputeRender& program, PointsComponent& points, const Transform& transform,
                ComputeRender* sorter, const Vector3& direction, bool waterBounds){
        static_assert(sizeof(PointRenderData) == 13 * sizeof(float));
        const unsigned int count = std::min(points.maxPoints, (unsigned int)points.points.size());
        data.clear();
        // The water pass classifies the whole transparent batch by its local bounds.
        if (waterBounds) points.aabb.setNull();
        for (unsigned int i = 0; i < count; ++i){
            if (!points.points[i].visible) continue;
            const auto& motion = points.motions[i];
            data.emplace_back(float(i), motion.elapsed, 0.0f, motion.spriteWeight);
            if (waterBounds)
                points.aabb.merge(points.motionToLocal * (motion.origin + ActionSystem::pointDisplacement(motion)));
        }
        const unsigned int active = (unsigned int)data.size();
        if (!active){
            points.numVisible = 0;
            points.needUpdateBuffer = false;
            return true;
        }
        if (count > capacity){
            seeds.destroyBuffer();
            vertices.destroyBuffer();
            if (!seeds.createBuffer(count * 5 * sizeof(Vector4), nullptr, BufferType::STORAGE_BUFFER, BufferUsage::IMMUTABLE) ||
                !vertices.createBuffer(count * sizeof(PointRenderData), nullptr, BufferType::VERTEX_STORAGE_BUFFER, BufferUsage::IMMUTABLE))
                return false;
            capacity = count;
            for (auto& motion : points.motions) motion.dirty = true;
        }

        const auto& style = points.appearance;
        const auto& from = style.fromRotation;
        const auto& to = style.toRotation;
        const float dot = style.pointAngles ? 1.0f : from.dot(to);
        // Near antipodal endpoints, division by sin(theta) magnifies small
        // GPU differences. Send the engine's roll in place of the weight.
        const bool cpuRoll = dot < -0.9999f;
        const float theta = cpuRoll ? -1.0f : (dot < 1.0f ? std::acos(dot) : 0.0f);
        if (style.enabled){
            // One vec4 per visible slot, regardless of the number of modifiers.
            for (unsigned int i = 0; i < active; ++i){
                const unsigned int slot = (unsigned int)data[i].x;
                auto weights = points.motions[slot].weights;
                if (cpuRoll){
                    weights.w = weights.w < 0 ? points.points[slot].rotation :
                        Angle::defaultToRad(Quaternion::slerp(weights.w, from, to, false).getRoll());
                }
                data.push_back(weights);
            }
        }
        for (unsigned int i = 0; i < active; ++i){
            unsigned int slot = (unsigned int)data[i].x;
            auto& motion = points.motions[slot];
            if (!motion.dirty) continue;
            auto& point = points.points[slot];
            data[i].z = float(data.size());
            data.emplace_back(motion.origin.x, motion.origin.y, motion.origin.z, point.size);
            data.emplace_back(motion.velocity.x, motion.velocity.y, motion.velocity.z, point.rotation);
            data.emplace_back(motion.acceleration.x, motion.acceleration.y, motion.acceleration.z, 0.0f);
            data.push_back(point.color);
            data.push_back(point.textureRect.getVector());
            motion.dirty = false;
        }
        const float firstStop = float(data.size());
        const unsigned int frameCount = style.enabled ? (unsigned int)style.frames.size() : 0;
        if (style.enabled){
            for (const auto& stop : style.gradient.stops)
                data.emplace_back(stop.color, std::clamp(stop.time, 0.0f, 1.0f));
            data.insert(data.end(), style.frames.begin(), style.frames.end());
        }
        const unsigned int bytes = (unsigned int)(data.size() * sizeof(Vector4));
        if (bytes > commandBytes){
            commands.destroyBuffer();
            // Avoid reallocating for each small increase in the birth rate.
            const unsigned int maxBytes = (capacity * 7u + PointAppearance::maxStops + frameCount) * sizeof(Vector4);
            commandBytes = std::min(maxBytes, std::max(bytes, std::max(commandBytes * 2u, capacity * 16u)));
            if (!commands.createBuffer(commandBytes, nullptr, BufferType::STORAGE_BUFFER, BufferUsage::STREAM))
                return false;
        }
        commands.updateBuffer(bytes, data.data());
        const auto& scale = transform.worldScale;
        struct {
            Vector4 params;
            Matrix4 toLocal;
            Vector4 fromColor, toColor, alphaSize;
            Vector4 fromRotation, toRotation, animation, pointAngles;
        } params = {
            Vector4(float(active), std::max(scale.x, std::max(scale.y, scale.z)), firstStop, float(style.gradient.stops.size())),
            points.motionToLocal,
            Vector4(style.fromColor, (style.gradient.stops.empty() ? style.srgb : style.gradient.useSRGB) ? 1.0f : 0.0f),
            Vector4(style.toColor, 0.0f), style.alphaSize,
            Vector4(from.x, from.y, from.z, from.w), Vector4(to.x, to.y, to.z, to.w),
            Vector4(style.enabled ? 1.0f : 0.0f, float(frameCount), theta, std::sin(theta)),
            style.pointAngles ? Vector4(*style.pointAngles, 1.0f, 0.0f) : Vector4()
        };
        if (!program.dispatch((active + 63) / 64, 1, 1,
                {{"Commands", &commands}, {"Seeds", &seeds}, {"Vertices", &vertices}},
                {{"Motion", &params, sizeof(params)}})) return false;
        if (sorter && !sort(*sorter, active, transform.modelMatrix, direction)) return false;
        points.render.replaceVertexBuffer(points.buffer.getRender(), sorter ? &sorted : &vertices);
        points.numVisible = active;
        points.needUpdateBuffer = false;
        return true;
    }
};

void RenderSystem::preparePointMotion(){
    auto all = scene->getComponentArray<PointsComponent>();
    if (!all->size()) return;
    const Entity camera = scene->getRenderCamera();
    auto* view = scene->findComponent<CameraComponent>(camera);
    auto* eye = scene->findComponent<Transform>(camera);
    if (!view || !eye) return;

    auto ensureProgram = [this](ComputeRender& program, bool& ready, bool& failed, uint64_t properties){
        if (ready || failed) return;
        if (!ComputeRender::isSupported()){
            failed = true;
            return;
        }
        auto result = requestCompute(ShaderType::POINT_PARTICLES, properties);
        if (result.state == ResourceLoadState::Finished)
            ready = program.create(result.data);
        failed = !ready && result.state != ResourceLoadState::Loading && result.state != ResourceLoadState::NotStarted;
    };

    for (int i = 0; i < all->size(); ++i){
        auto& points = all->getComponentFromIndex(i);
        if (!points.needMotionDispatch || !points.loaded) continue;
        const Entity entity = all->getEntity(i);
        auto* transform = scene->findComponent<Transform>(entity);
        if (!transform) continue;
        points.needMotionDispatch = false;
        points.gpuMotionActive = false;
        const bool sort = points.transparent && sortsByDistance(*view);
        ensureProgram(pointProgram, pointReady, pointFailed, 0);
        if (sort && !pointFailed)
            ensureProgram(pointSortProgram, pointSortReady, pointSortFailed, 1);
        if (pointReady && (!sort || pointSortReady)){
            auto& state = pointComputes[entity];
            if (!state) state = std::make_shared<PointCompute>();
            const Vector3 direction = sort ? (eye->worldPosition - view->worldTarget).normalize() : Vector3();
            const bool waterBounds = points.transparent && scene->getComponentArray<WaterComponent>()->size() > 0;
            if (state->submit(pointProgram, points, *transform, sort ? &pointSortProgram : nullptr, direction, waterBounds)){
                points.gpuMotionActive = points.numVisible > 0;
                continue;
            }
            points.motionFailed = true;
            Log::warn("Point particle compute failed, using CPU motion");
        }
        // A camera mode change may require a shader that is still compiling.
        // Restore the CPU buffer before uploading this frame's sorted points.
        if (pointComputes.erase(entity))
            points.render.replaceVertexBuffer(points.buffer.getRender(), points.buffer.getRender());
        if (pointFailed || (sort && pointSortFailed)) points.motionFailed = true;
        updatePoints(points, *transform, *view, *eye);
        if (sort) sortPoints(points, *transform, *view, *eye);
        if (!points.motionFailed) points.needUpdate = true;
    }
}

bool RenderSystem::loadPoints(Entity entity, PointsComponent& points, uint16_t pipelines){

    if (!Engine::isViewLoaded()) 
        return false;

    points.texture.setAlphaBorderAuto(true);

    ObjectRender& render = points.render;

    render.beginLoad(PrimitiveType::POINTS);

    points.shaderProperties = getPointsShaderProperties(points);
    const std::string& pointsShaderSrc = points.shader.empty() ? scene->getDefaultCustomShader(ShaderType::POINTS) : points.shader;
    points.customShaderId = ShaderPool::registerCustomShader(pointsShaderSrc);
    points.shaderRender = requestShader(ShaderType::POINTS, points.shaderProperties, points.customShaderId, entity);
    if (!points.shaderRender->isCreated()){
        // A custom shader that failed to compile falls back to the built-in shader (so the
        // object stays visible and loading finishes); retried after its source changes.
        if (points.customShaderId != 0 && ShaderPool::isShaderBuildFailed(ShaderType::POINTS, points.shaderProperties, points.customShaderId)){
            points.customShaderId = 0;
            points.shaderRender = requestShader(ShaderType::POINTS, points.shaderProperties, 0, entity);
        }
        if (!points.shaderRender->isCreated())
            return false;
    }
    render.setShader(points.shaderRender.get());
    ShaderData& shaderData = points.shaderRender.get()->shaderData;

    points.slotVSParams = shaderData.getUniformBlockIndex(UniformBlockType::POINTS_VS_PARAMS);
    points.paramsVS.resolve(shaderData, "u_vs_params", ShaderStageType::VERTEX);
    points.paramsFS.resolve(shaderData, "u_fs_params", ShaderStageType::FRAGMENT);
    const ShaderUniformValues* inheritedUniforms = scene->getInheritedShaderUniforms(ShaderType::POINTS, points.shader);
    points.paramsVS.writeObject(points.shaderUniforms, inheritedUniforms);
    points.paramsFS.writeObject(points.shaderUniforms, inheritedUniforms);
    points.needUpdateShaderUniforms = false;

    points.buffer.clear();
    points.buffer.addAttribute(AttributeType::POSITION, 3, 0);
    points.buffer.addAttribute(AttributeType::COLOR, 4, 3 * sizeof(float));
    points.buffer.addAttribute(AttributeType::POINTSIZE, 1, 7 * sizeof(float));
    points.buffer.addAttribute(AttributeType::POINTROTATION, 1, 8 * sizeof(float));
    points.buffer.addAttribute(AttributeType::TEXTURERECT, 4, 9 * sizeof(float));
    points.buffer.setStride(13 * sizeof(float));
    points.buffer.setRenderAttributes(true);
    points.buffer.setUsage(BufferUsage::STREAM);

    // Now buffer size is zero than it needed to be calculated
    size_t bufferSize = points.maxPoints * points.buffer.getStride();

    points.buffer.getRender()->createBuffer(bufferSize, points.buffer.getData(), points.buffer.getType(), points.buffer.getUsage());
    if (points.buffer.isRenderAttributes()) {
        for (auto const &attr : points.buffer.getAttributes()) {
            render.addAttribute(shaderData.getAttrIndex(attr.first), points.buffer.getRender(), attr.second.getElements(), attr.second.getDataType(), points.buffer.getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
        }
    }

    points.needUpdateBuffer = true;

    if (TextureRender* textureRender = points.texture.getRender(&emptyWhite)){
        if (!textureRender->isCreated()){
            return false;
        }
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::POINTS), ShaderStageType::FRAGMENT, textureRender);
    }
    if (!loadShaderTextures(points.shaderTextures, shaderData, render)){
        return false;
    }

    points.needUpdateTexture = false;

    // after getRender(): a texture taken from the pool knows it from its render
    if (points.autoTransparency && !points.transparent){
        if (points.texture.isTransparent()){ // Particle color is not tested here
            points.transparent = true;
        }
    }

    // no depth write: transparent quads would hide the points drawn after them
    if (!render.endLoad(pipelines, false, !points.transparent, CullingMode::BACK, WindingOrder::CCW)){
        return false;
    }

    reportFailedShader(pointsShaderSrc, points.customShaderId);
    points.pipelineTransparent = points.transparent;
    points.needReload = false;
    points.loadCalled = true;
    SystemRender::addQueueCommand(&changeLoaded, new check_load_t{scene, entity});

    return true;
}

bool RenderSystem::loadLines(Entity entity, LinesComponent& lines, uint16_t pipelines){

    if (!Engine::isViewLoaded()) 
        return false;

    if (lines.lines.size() == 0)
        return false;

    ObjectRender& render = lines.render;

    render.beginLoad(PrimitiveType::LINES);

    lines.shaderProperties = ShaderPool::getLinesProperties(false, true);
    const std::string& linesShaderSrc = lines.shader.empty() ? scene->getDefaultCustomShader(ShaderType::LINES) : lines.shader;
    lines.customShaderId = ShaderPool::registerCustomShader(linesShaderSrc);
    lines.shaderRender = requestShader(ShaderType::LINES, lines.shaderProperties, lines.customShaderId, entity);
    if (!lines.shaderRender->isCreated()){
        // A custom shader that failed to compile falls back to the built-in shader (so the
        // object stays visible and loading finishes); retried after its source changes.
        if (lines.customShaderId != 0 && ShaderPool::isShaderBuildFailed(ShaderType::LINES, lines.shaderProperties, lines.customShaderId)){
            lines.customShaderId = 0;
            lines.shaderRender = requestShader(ShaderType::LINES, lines.shaderProperties, 0, entity);
        }
        if (!lines.shaderRender->isCreated())
            return false;
    }
    render.setShader(lines.shaderRender.get());
    ShaderData& shaderData = lines.shaderRender.get()->shaderData;

    lines.slotVSParams = shaderData.getUniformBlockIndex(UniformBlockType::LINES_VS_PARAMS);
    lines.paramsVS.resolve(shaderData, "u_vs_params", ShaderStageType::VERTEX);
    lines.paramsFS.resolve(shaderData, "u_fs_params", ShaderStageType::FRAGMENT);
    const ShaderUniformValues* inheritedUniforms = scene->getInheritedShaderUniforms(ShaderType::LINES, lines.shader);
    lines.paramsVS.writeObject(lines.shaderUniforms, inheritedUniforms);
    lines.paramsFS.writeObject(lines.shaderUniforms, inheritedUniforms);
    lines.needUpdateShaderUniforms = false;

    lines.buffer.clear();
    lines.buffer.addAttribute(AttributeType::POSITION, 3, 0);
    lines.buffer.addAttribute(AttributeType::COLOR, 4, 3 * sizeof(float));
    lines.buffer.setStride(7 * sizeof(float));
    lines.buffer.setRenderAttributes(true);
    lines.buffer.setUsage(BufferUsage::DYNAMIC);

    // two points per line
    size_t bufferSize = lines.maxLines * (lines.buffer.getStride() * 2);

    if (bufferSize == 0)
        return false;

    lines.buffer.getRender()->createBuffer(bufferSize, lines.buffer.getData(), lines.buffer.getType(), lines.buffer.getUsage());
    if (lines.buffer.isRenderAttributes()) {
        for (auto const &attr : lines.buffer.getAttributes()) {
            render.addAttribute(shaderData.getAttrIndex(attr.first), lines.buffer.getRender(), attr.second.getElements(), attr.second.getDataType(), lines.buffer.getStride(), attr.second.getOffset(), attr.second.getNormalized(), attr.second.getPerInstance());
        }
    }
    // buffer is dynamic
    lines.needUpdateBuffer = true;

    if (!loadShaderTextures(lines.shaderTextures, shaderData, render)){
        return false;
    }

    if (!render.endLoad(pipelines, false, true, CullingMode::BACK, WindingOrder::CCW)){
        return false;
    }

    reportFailedShader(linesShaderSrc, lines.customShaderId);
    lines.needReload = false;
    lines.loadCalled = true;
    SystemRender::addQueueCommand(&changeLoaded, new check_load_t{scene, entity});

    return true;
}

float RenderSystem::getPointsViewportHeight(const CameraComponent& camera) const{
    if (camera.renderToTexture && camera.framebuffer){
        return (float)camera.framebuffer->getHeight();
    }
    if (isFixedResolutionActive()){
        // the main color pass renders into the fixed-resolution target
        return (float)(fixedResHeight - 2 * fixedResBorder);
    }
    if (Framebuffer* engineFb = Engine::getFramebuffer()){
        if (engineFb->isCreated()){
            return (float)engineFb->getHeight();
        }
    }
    float viewHeight = Engine::getViewRect().getHeight();
    if (viewHeight > 0.0f){
        return viewHeight;
    }
    return (float)Engine::getCanvasHeight();
}

float RenderSystem::computePointsScale(const CameraComponent& camera, float viewportHeight) const{
    if (viewportHeight <= 0.0f){
        return 1.0f;
    }

    if (camera.type == CameraType::CAMERA_PERSPECTIVE){
        float tanHalfFov = tanf(camera.yfov * 0.5f);
        if (tanHalfFov <= 0.0f){
            return 1.0f;
        }
        return viewportHeight / (2.0f * tanHalfFov);
    }

    float orthoHeight = 0.0f;
    if (camera.type == CameraType::CAMERA_UI){
        orthoHeight = fabsf(camera.topClip - camera.bottomClip);
    }else{
        orthoHeight = camera.topClip - camera.bottomClip;
    }

    if (orthoHeight <= 0.0f){
        return 1.0f;
    }

    return viewportHeight / orthoHeight;
}

bool RenderSystem::drawPoints(PointsComponent& points, Transform& transform, CameraComponent& camera, Transform& camTransform, PipelineType pipType){
    flushSpriteBatch();
    if (points.loaded && points.numVisible > 0){

        if (points.needUpdateTexture || points.texture.isFramebufferOutdated() || ShaderTextures::isFramebufferOutdated(points.shaderTextures)){
            points.texture.setAlphaBorderAuto(true);
            points.needUpdateTexture = !updateTextures(points.texture, TextureShaderType::POINTS, &emptyWhite, points.shaderTextures, points.shaderRender->shaderData, points.render);

            if (points.needUpdateTexture && !keepsTexture(points.render, currentTarget))
                return true;
        }


        ObjectRender& render = points.render;

        if (!render.beginDraw(pipType)){
            points.needReload = true;
            return false;
        }
        vs_points_params_t vsParams = {};
        vsParams.mvpMatrix = transform.modelViewProjectionMatrix;
        vsParams.pixelSnap = pixelSnap;
        vsParams.pointScale = computePointsScale(camera, getPointsViewportHeight(camera));
        render.applyUniformBlock(points.slotVSParams, sizeof(vs_points_params_t), &vsParams);
        applyParameters(render, points, scene, ShaderType::POINTS, transform.modelMatrix, effectView, passResolution);
        render.draw(0, points.numVisible, 1);
    }

    return true;
}

void RenderSystem::destroyPoints(Entity entity, PointsComponent& points){
    pointComputes.erase(entity);
    points.gpuMotionActive = false;
    points.needMotionDispatch = false;
    points.needUpdate = true;

    if (!points.needReload){
        //Destroy shader
        if (points.shaderRender){
            points.shaderRender.reset();
            ShaderPool::remove(ShaderType::POINTS, points.shaderProperties, points.customShaderId);
        }

        //Destroy texture
        points.texture.destroy();
        ShaderTextures::destroy(points.shaderTextures);
    }

    //Destroy render
    points.render.destroy();

    //Destroy buffer
    if (!points.needReload){
        points.buffer.clearAll();
    }
    points.buffer.getRender()->destroyBuffer();

    //Shaders uniforms
    points.slotVSParams = -1;
    points.paramsVS.clear();
    points.paramsFS.clear();

    if (points.loadCalled){
        SystemRender::addQueueCommand(&changeDestroy, new check_load_t{scene, entity});
    }
}

bool RenderSystem::drawLines(LinesComponent& lines, Transform& transform, Transform& camTransform, PipelineType pipType){
    flushSpriteBatch();
    if (lines.loaded && lines.lines.size() > 0){
        size_t linesSize = (lines.lines.size() < lines.maxLines)? lines.lines.size() : lines.maxLines;



        if (ShaderTextures::isFramebufferOutdated(lines.shaderTextures) &&
                !loadShaderTextures(lines.shaderTextures, lines.shaderRender.get()->shaderData, lines.render))
            return true;

        ObjectRender& render = lines.render;

        if (!render.beginDraw(pipType)){
            lines.needReload = true;
            return false;
        }
        vs_mvp_t vsParams = {transform.modelViewProjectionMatrix, pixelSnap};
        render.applyUniformBlock(lines.slotVSParams, sizeof(vs_mvp_t), &vsParams);
        applyParameters(render, lines, scene, ShaderType::LINES, transform.modelMatrix, effectView, passResolution);
        render.draw(0, linesSize * 2, 1);
    }

    return true;
}

void RenderSystem::destroyLines(Entity entity, LinesComponent& lines){
    if (!lines.needReload){
        //Destroy shader
        if (lines.shaderRender){
            lines.shaderRender.reset();
            ShaderPool::remove(ShaderType::LINES, lines.shaderProperties, lines.customShaderId);
        }

        //Destroy texture
        ShaderTextures::destroy(lines.shaderTextures);
    }

    //Destroy render
    lines.render.destroy();

    //Destroy buffer
    if (!lines.needReload){
        lines.buffer.clearAll();
    }
    lines.buffer.getRender()->destroyBuffer();

    //Shaders uniforms
    lines.slotVSParams = -1;
    lines.paramsVS.clear();
    lines.paramsFS.clear();

    if (lines.loadCalled){
        SystemRender::addQueueCommand(&changeDestroy, new check_load_t{scene, entity});
    }
}

bool RenderSystem::loadSky(Entity entity, SkyComponent& sky, uint16_t pipelines){

    if (!Engine::isViewLoaded()) 
        return false;	

    sky.buffer.clear();
    sky.buffer.addAttribute(AttributeType::POSITION, 3);

    Attribute* attVertex = sky.buffer.getAttribute(AttributeType::POSITION);

    sky.buffer.addVector3(attVertex, Vector3(-1.0f,  1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f, -1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f, -1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f, -1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f,  1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f,  1.0f, -1.0f));

    sky.buffer.addVector3(attVertex, Vector3(-1.0f, -1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f, -1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f,  1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f,  1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f,  1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f, -1.0f,  1.0f));

    sky.buffer.addVector3(attVertex, Vector3(1.0f, -1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f, -1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f,  1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f,  1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f,  1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f, -1.0f, -1.0f));

    sky.buffer.addVector3(attVertex, Vector3(-1.0f, -1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f,  1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f,  1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f,  1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f, -1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f, -1.0f,  1.0f));

    sky.buffer.addVector3(attVertex, Vector3(-1.0f,  1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f,  1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f,  1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f,  1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f,  1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f,  1.0f, -1.0f));

    sky.buffer.addVector3(attVertex, Vector3(-1.0f, -1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f, -1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f, -1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f, -1.0f, -1.0f));
    sky.buffer.addVector3(attVertex, Vector3(-1.0f, -1.0f,  1.0f));
    sky.buffer.addVector3(attVertex, Vector3(1.0f, -1.0f,  1.0f));
    ObjectRender* render = &sky.render;

    render->beginLoad(PrimitiveType::TRIANGLES);

    const std::string& skyShaderSrc = sky.shader.empty() ? scene->getDefaultCustomShader(ShaderType::SKYBOX) : sky.shader;
    sky.customShaderId = ShaderPool::registerCustomShader(skyShaderSrc);
    sky.shaderRender = requestShader(ShaderType::SKYBOX, 0, sky.customShaderId, entity);
    if (!sky.shaderRender->isCreated()){
        // A custom shader that failed to compile falls back to the built-in shader (so the
        // object stays visible and loading finishes); retried after its source changes.
        if (sky.customShaderId != 0 && ShaderPool::isShaderBuildFailed(ShaderType::SKYBOX, 0, sky.customShaderId)){
            sky.customShaderId = 0;
            sky.shaderRender = requestShader(ShaderType::SKYBOX, 0, 0, entity);
        }
        if (!sky.shaderRender->isCreated())
            return false;
    }
    render->setShader(sky.shaderRender.get());
    ShaderData& shaderData = sky.shaderRender.get()->shaderData;

    sky.slotVSParams = shaderData.getUniformBlockIndex(UniformBlockType::SKY_VS_PARAMS);
    sky.slotFSParams = shaderData.getUniformBlockIndex(UniformBlockType::SKY_FS_PARAMS);
    sky.paramsVS.resolve(shaderData, "u_vs_params", ShaderStageType::VERTEX);
    sky.paramsFS.resolve(shaderData, "u_fs_params", ShaderStageType::FRAGMENT);
    const ShaderUniformValues* inheritedUniforms = scene->getInheritedShaderUniforms(ShaderType::SKYBOX, sky.shader);
    sky.paramsVS.writeObject(sky.shaderUniforms, inheritedUniforms);
    sky.paramsFS.writeObject(sky.shaderUniforms, inheritedUniforms);
    sky.needUpdateShaderUniforms = false;

    if (TextureRender* textureRender = sky.texture.getRender(&emptyCubeWhite)){
        if (!textureRender->isCreated()){
            return false;
        }
        render->addTexture(shaderData.getTextureIndex(TextureShaderType::SKYCUBE), ShaderStageType::FRAGMENT, textureRender);
    } else {
        return false;
    }
    if (!loadShaderTextures(sky.shaderTextures, shaderData, *render)){
        return false;
    }

    sky.needUpdateTexture = false;

    sky.buffer.getRender()->createBuffer(sky.buffer.getSize(), sky.buffer.getData(), sky.buffer.getType(), sky.buffer.getUsage());

    if (sky.buffer.isRenderAttributes()) {
        for (auto const &attr : sky.buffer.getAttributes()) {
            render->addAttribute(shaderData.getAttrIndex(attr.first), sky.buffer.getRender(), attr.second.getElements(), attr.second.getDataType(), sky.buffer.getStride(), attr.second.getOffset(), attr.second.getNormalized(),  attr.second.getPerInstance());
        }
    }

    // a shader file's sky also draws into its capture
    const uint16_t skyPipelines = isSkyCaptured(sky) ? (uint16_t)(pipelines | PIP_RTT_INVERT) : pipelines;
    if (!render->endLoad(skyPipelines, true, true, CullingMode::BACK, WindingOrder::CCW)){
        return false;
    }

    reportFailedShader(skyShaderSrc, sky.customShaderId);
    sky.needReload = false;
    sky.loadCalled = true;
    if (isSkyCaptured(sky)){
        sky.needUpdateEnvironment = true;
    }
    SystemRender::addQueueCommand(&changeLoaded, new check_load_t{scene, entity});

    return true;
}

bool RenderSystem::drawSky(SkyComponent& sky, PipelineType pipType){
    if (sky.loaded){

        if (sky.needUpdateTexture || sky.texture.isFramebufferOutdated() || ShaderTextures::isFramebufferOutdated(sky.shaderTextures)){
            sky.needUpdateTexture = !updateTextures(sky.texture, TextureShaderType::SKYCUBE, &emptyCubeWhite, sky.shaderTextures, sky.shaderRender->shaderData, sky.render);

            if (sky.needUpdateTexture && !keepsTexture(sky.render, currentTarget))
                return true;
        }

        ObjectRender& render = sky.render;
        // its hooks read the last capture back, but never the one being drawn
        const bool readable = effectView.pass != ShaderPass::SKY_CAPTURE && skyCaptureFramebuffer.isCreated();
        TextureRender* capture = readable ? &skyCaptureFramebuffer.getColorTexture() : &emptyCubeBlack;
        render.addTexture(sky.shaderRender->shaderData.getTextureIndex(TextureShaderType::SKYCAPTURE), ShaderStageType::FRAGMENT, capture);

        if (!render.beginDraw(pipType)){
            sky.needReload = true;
            return false;
        }
        render.applyUniformBlock(sky.slotVSParams, sizeof(float) * 16, &sky.skyViewProjectionMatrix);
        render.applyUniformBlock(sky.slotFSParams, sizeof(fs_sky_t), &fs_sky);
        applyParameters(render, sky, scene, ShaderType::SKYBOX, Matrix4(), effectView, passResolution);
        render.draw(0, 36, 1);
    }

    return true;
}

void RenderSystem::destroySky(Entity entity, SkyComponent& sky){
    if (!sky.needReload){
        //Destroy shader
        if (sky.shaderRender){
            sky.shaderRender.reset();
            ShaderPool::remove(ShaderType::SKYBOX, 0, sky.customShaderId);
        }

        //Destroy texture
        sky.texture.destroy();
        ShaderTextures::destroy(sky.shaderTextures);

        //Release IBL environment maps (pooled maps are kept for reuse)
        releaseSkyEnvironment(sky);
        // the scene's one, not of a second sky that never loads
        if (sky.loaded){
            destroySkyCapture();
        }
        sky.needUpdateEnvironment = true;
    }

    //Destroy render
    sky.render.destroy();

    //Destroy buffer
    if (!sky.needReload){
        sky.buffer.clearAll();
    }
    sky.buffer.getRender()->destroyBuffer();

    //Shaders uniforms
    sky.slotVSParams = -1;
    sky.slotFSParams = -1;
    sky.paramsVS.clear();
    sky.paramsFS.clear();

    if (sky.loadCalled){
        SystemRender::addQueueCommand(&changeDestroy, new check_load_t{scene, entity});
    }
}

namespace {
    constexpr float WATER_TWO_PI = 6.2831853f;
    constexpr float WATER_CREST_REPEAT = 468.0f; // wavelengths, CREST_REPEAT of water.frag

    struct WaterWave{
        Vector2 direction; // on world XZ
        float amplitude;
        float wavelength;
        float lift; // share of the amplitude that moves the grid, the rest only shades it
    };

    // the waves water.vert sums, from the authored wave settings
    void getWaterWaves(const WaterComponent& water, WaterWave (&waves)[WATER_WAVE_COUNT]){
        static const float lengthScale[WATER_WAVE_COUNT] = {1.0f, 0.61f, 0.38f, WATER_SHORTEST_WAVE};
        static const float angleOffset[WATER_WAVE_COUNT] = {0.0f, 0.47f, -0.39f, 0.83f}; // radians

        float scaleSum = 0.0f;
        for (int i = 0; i < WATER_WAVE_COUNT; i++){
            scaleSum += lengthScale[i];
        }

        const float baseAngle = Angle::defaultToRad(water.waveDirection);
        const float length = std::max(water.waveLength, 0.01f);
        const float height = std::max(water.waveHeight, 0.0f);

        for (int i = 0; i < WATER_WAVE_COUNT; i++){
            const float angle = baseAngle + angleOffset[i];
            waves[i].direction = Vector2(std::cos(angle), -std::sin(angle)); // +X rotated around Y
            waves[i].wavelength = length * lengthScale[i];
            waves[i].amplitude = height * lengthScale[i] / scaleSum; // crests in phase reach waveHeight
            // under two cells the grid would show another wave, a longer one that runs faster
            const float cells = waves[i].wavelength / std::max(water.cellSize, 0.0001f);
            waves[i].lift = std::clamp((cells - 2.0f) / (WATER_WAVE_CELLS - 2.0f), 0.0f, 1.0f);
        }
    }

    // crest pinch, capped before the waves fold over
    float getWaterSteepness(const WaterComponent& water, const WaterWave (&waves)[WATER_WAVE_COUNT]){
        float slope = 0.0f;
        for (int i = 0; i < WATER_WAVE_COUNT; i++){
            slope += (WATER_TWO_PI / waves[i].wavelength) * waves[i].amplitude;
        }

        const float steepness = std::clamp(water.waveSteepness, 0.0f, 1.0f);
        return (slope > 0.0f) ? std::min(steepness, 1.0f / slope) : steepness;
    }

    // deep water dispersion: longer waves travel faster
    float getWaterWaveFrequency(const WaterComponent& water, const WaterWave& wave){
        const float k = WATER_TWO_PI / wave.wavelength;
        return std::sqrt(9.81f * k) * water.waveSpeed;
    }

    // the wave sum of water.vert at the world point p: the surface offset, and its slopes along x and z
    Vector3 sumWaterWaves(const WaterComponent& water, const WaterWave (&waves)[WATER_WAVE_COUNT], float steepness, const Vector2& p, Vector3& tangent, Vector3& binormal){
        Vector3 offset(0.0f, 0.0f, 0.0f);
        tangent = Vector3(1.0f, 0.0f, 0.0f);
        binormal = Vector3(0.0f, 0.0f, 1.0f);

        for (int i = 0; i < WATER_WAVE_COUNT; i++){
            const Vector2& d = waves[i].direction;
            const float a = waves[i].amplitude * waves[i].lift;
            const float k = WATER_TWO_PI / waves[i].wavelength;
            const float f = k * (d.x * p.x + d.y * p.y) - water.wavePhase[i];
            const float s = std::sin(f);
            const float c = std::cos(f);
            const float qa = steepness * a;

            offset += Vector3(qa * d.x * c, a * s, qa * d.y * c);
            tangent += Vector3(-qa * k * d.x * d.x * s, a * k * d.x * c, -qa * k * d.x * d.y * s);
            binormal += Vector3(-qa * k * d.x * d.y * s, a * k * d.y * c, -qa * k * d.y * d.y * s);
        }

        return offset;
    }

    WaterSpectrum::Settings getWaterSpectrumSettings(const WaterComponent& water){
        WaterSpectrum::Settings settings;
        settings.resolution = water.waveResolution;
        settings.length = water.waveLength;
        settings.maxLength = water.maxWaveLength;
        settings.height = water.waveHeight;
        settings.direction = Angle::defaultToRad(water.waveDirection);
        settings.spread = water.waveSpread;
        settings.steepness = water.waveSteepness;
        settings.foam = water.crestFoam;
        return settings;
    }

    // how far the waves move the surface, the surf over the sand too
    float getWaterReach(const WaterComponent& water){
        const float surf = (water.surfHeight > 0.0f) ? water.surfHeight * 2.0f + 6.0f : 0.0f;
        return std::max(water.waveHeight, 0.0f) * ((water.waveType == WaterWaveType::OCEAN) ? 1.5f : 1.0f) + surf;
    }

    constexpr int SURF_WAVES = 4; // as in water_surf.glsl
    constexpr unsigned int SURF_NUMBERS = 1024; // waves before they repeat

    // as in water_surf.glsl
    Vector4 getSurfTimes(const WaterComponent& water){
        const float height = std::max(water.surfHeight, 0.01f);
        const float start = 22.0f * height;
        const float run = std::sqrt(height / 0.5f);
        return Vector4(start, start / (0.7f * std::sqrt(9.81f * height)), 2.7f * run, 4.6f * run);
    }

    // no more waves than the shader draws at once
    float getSurfPeriod(const WaterComponent& water){
        const Vector4 times = getSurfTimes(water);
        return std::max(water.surfPeriod, (times.y + times.z + times.w) / (float)SURF_WAVES);
    }

    float getSurfSway(const Vector2& p, const Vector2& a, const Vector2& b, float shiftA, float shiftB){
        return 0.5f * (std::sin(p.x * a.x + p.y * a.y + shiftA) + std::sin(p.x * b.x + p.y * b.y + shiftB));
    }

    // local area of a hull map: the hull bounds and two texels around them
    void getWaterExclusionMapArea(const AABB& bounds, Vector3& origin, Vector3& extent){
        const float margin = 2.0f / (float)(WATER_EXCLUSION_MAP_SIZE - 4);
        const Vector3 size = bounds.getSize();
        origin = bounds.getMinimum() - Vector3(size.x * margin, 0.0f, size.z * margin);
        extent = Vector3(std::max(size.x * (1.0f + 2.0f * margin), 1.0e-6f), std::max(size.y, 1.0e-6f),
                std::max(size.z * (1.0f + 2.0f * margin), 1.0e-6f));
    }

    // world to 0-1 across the volume: its box, or the area of its hull map
    Matrix4 getWaterExclusionSpace(const WaterExclusionComponent& exclusion, const Matrix4& modelMatrix){
        Vector3 origin = exclusion.aabb.getMinimum();
        Vector3 extent = exclusion.aabb.getSize();
        if (exclusion.shape == WaterExclusionShape::HULL){
            getWaterExclusionMapArea(exclusion.hullBounds, origin, extent);
        }

        return Matrix4::scaleMatrix(Vector3(1.0f / extent.x, 1.0f / extent.y, 1.0f / extent.z)) *
                Matrix4::translateMatrix(-origin) * modelMatrix.inverse();
    }

    unsigned char toUnorm8(float value){
        return (unsigned char)(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
    }

    // The hull from above: its bottom and top over each texel and how far the texel is outside
    // its vertical walls, all linear between texels, so filtering keeps the edges straight
    void buildWaterExclusionMap(WaterExclusionComponent& exclusion){
        Vector3 origin;
        Vector3 extent;
        getWaterExclusionMapArea(exclusion.hullBounds, origin, extent);

        const int size = WATER_EXCLUSION_MAP_SIZE;
        const float wallRange = 4.0f * std::max(extent.x, extent.z) / (float)size; // four texels each way
        exclusion.hullMap.resize((size_t)size * size * 4);
        for (int z = 0; z < size; z++){
            for (int x = 0; x < size; x++){
                const float px = origin.x + extent.x * ((float)x + 0.5f) / (float)size;
                const float pz = origin.z + extent.z * ((float)z + 0.5f) / (float)size;
                float bottom = std::numeric_limits<float>::lowest();
                float top = std::numeric_limits<float>::max();
                float wall = -wallRange;
                for (const Vector4& plane : exclusion.hullPlanes){
                    const float rest = plane.w - plane.x * px - plane.z * pz;
                    if (plane.y > 0.001f){
                        top = std::min(top, rest / plane.y);
                    }else if (plane.y < -0.001f){
                        bottom = std::max(bottom, rest / plane.y);
                    }else{
                        wall = std::max(wall, -rest / std::sqrt(plane.x * plane.x + plane.z * plane.z));
                    }
                }

                // an empty column stays empty, which clamping each height could turn into [1, 1]
                unsigned char* texel = &exclusion.hullMap[((size_t)z * size + x) * 4];
                texel[0] = (bottom > top) ? 255 : toUnorm8((bottom - origin.y) / extent.y);
                texel[1] = (bottom > top) ? 0 : toUnorm8((top - origin.y) / extent.y);
                texel[2] = toUnorm8(0.5f + wall / (2.0f * wallRange));
                texel[3] = 255;
            }
        }
    }

    // A wake map keeps each world texel at its position modulo the size
    struct WakeStamp{
        Vector4 line, params;
        int minX, minZ, maxX, maxZ;

        bool overlaps(int x, int z) const{
            return maxX >= x && minX < x + WATER_WAKE_MAP_SIZE &&
                   maxZ >= z && minZ < z + WATER_WAKE_MAP_SIZE;
        }
    };

    struct WakeGrid{
        float* values;
        int size;
        int originX;
        int originZ;
        float texel;
        std::vector<WakeStamp>* stamps = nullptr;
    };

    int wrapWakeTexel(int texel, int size){
        return ((texel % size) + size) % size;
    }

    float smoothstep(float edge0, float edge1, float x){
        const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    // Capsule from a to b, its strength lerped along it, kept where larger. A crest falls
    // off as a cosine, foam keeps a solid core
    void stampWake(WakeGrid& grid, Vector2 a, Vector2 b, float radius, float strengthA, float strengthB, bool crest){
        if (radius <= 0.0f || (strengthA <= 0.0f && strengthB <= 0.0f))
            return;

        const float inv = 1.0f / grid.texel;
        const int minX = std::max((int)std::floor((std::min(a.x, b.x) - radius) * inv), grid.originX);
        const int maxX = std::min((int)std::floor((std::max(a.x, b.x) + radius) * inv), grid.originX + grid.size - 1);
        const int minZ = std::max((int)std::floor((std::min(a.y, b.y) - radius) * inv), grid.originZ);
        const int maxZ = std::min((int)std::floor((std::max(a.y, b.y) + radius) * inv), grid.originZ + grid.size - 1);
        if (minX > maxX || minZ > maxZ) return;
        if (grid.stamps){
            grid.stamps->push_back({Vector4(a.x, a.y, b.x, b.y), Vector4(radius, strengthA, strengthB, crest ? 1.0f : 0.0f),
                                    minX, minZ, maxX, maxZ});
            return;
        }
        const Vector2 ab = b - a;
        const float lengthSquared = ab.squaredLength();
        for (int z = minZ; z <= maxZ; z++){
            float* row = grid.values + (size_t)wrapWakeTexel(z, grid.size) * grid.size;
            for (int x = minX; x <= maxX; x++){
                const Vector2 p(((float)x + 0.5f) * grid.texel, ((float)z + 0.5f) * grid.texel);
                const float t = (lengthSquared > 0.0f) ? std::clamp((p - a).dotProduct(ab) / lengthSquared, 0.0f, 1.0f) : 0.0f;
                const float d = (p - (a + ab * t)).length() / radius;
                if (d >= 1.0f)
                    continue;
                const float shape = crest ? 0.5f + 0.5f * std::cos(0.5f * WATER_TWO_PI * d) : 1.0f - smoothstep(0.45f, 1.0f, d);
                float& value = row[wrapWakeTexel(x, grid.size)];
                value = std::max(value, (strengthA + (strengthB - strengthA) * t) * shape);
            }
        }
    }

    // at a length Froude number of 0.4
    float getWakeHullSpeed(float length){
        return 0.4f * std::sqrt(9.81f * std::max(length, 0.1f));
    }

    // Kelvin's half angle, narrowing as 1 / Froude past 0.5 (Rabaud and Moisy, 2013)
    float getWakeAngle(float speed, float length){
        const float froude = speed / std::sqrt(9.81f * std::max(length, 0.1f));
        const float kelvin = 0.33984f; // asin(1 / 3)
        return (froude > 0.5f) ? kelvin * 0.5f / froude : kelvin;
    }

    // waterline along the motion, an ellipse inside the bounds, which also take in the deck
    void getWakeFootprint(const WaterExclusionComponent& exclusion, const Transform& transform, const Vector2& direction,
            float& halfLength, float& halfWidth){
        const Vector3 size = exclusion.aabb.getSize();
        const Vector3 x = transform.worldRotation * Vector3(1.0f, 0.0f, 0.0f);
        const Vector3 z = transform.worldRotation * Vector3(0.0f, 0.0f, 1.0f);
        Vector2 axisX(x.x, x.z);
        Vector2 axisZ(z.x, z.z);
        axisX = (axisX.squaredLength() > 1.0e-6f) ? axisX.normalized() : Vector2(1.0f, 0.0f);
        axisZ = (axisZ.squaredLength() > 1.0e-6f) ? axisZ.normalized() : Vector2(0.0f, 1.0f);
        const float radiusX = 0.5f * size.x * std::abs(transform.worldScale.x);
        const float radiusZ = 0.5f * size.z * std::abs(transform.worldScale.z);
        auto support = [&](const Vector2& d){
            const float a = d.dotProduct(axisX) * radiusX;
            const float b = d.dotProduct(axisZ) * radiusZ;
            return std::sqrt(a * a + b * b);
        };
        halfLength = 0.9f * support(direction);
        halfWidth = 0.7f * support(Vector2(-direction.y, direction.x));
    }

    // Diverging waves from each place the bow passed, at the wake angle of its speed then, with
    // a lower crest inside and the transverse waves between; on the water it crosses, foam
    // churned behind the stern and along the hull
    void stampWaterWake(WakeGrid& foam, WakeGrid& waves, WaterExclusionComponent& exclusion, const Transform& transform,
            Entity waterEntity, bool crossing, float fade, float step){
        const float speed = exclusion.wakeVelocity.length();
        const Vector2 direction = (speed > 0.001f) ? exclusion.wakeVelocity / speed : exclusion.wakeHistory.back().direction;
        float halfLength;
        float halfWidth;
        getWakeFootprint(exclusion, transform, direction, halfLength, halfWidth);
        const float hullSpeed = getWakeHullSpeed(2.0f * halfLength);
        const float waveStrength = std::min(exclusion.wakeWaves, 2.0f);
        const float foamStrength = std::min(exclusion.wakeFoam, 2.0f);
        const float texel = waves.texel;

        struct Crest{
            float offset; // from the track
            float strength;
            float width;
            float wavelength; // of the transverse waves
            float phase; // of the transverse waves, 1 on a crest
        };
        auto getCrest = [&](const WaterWakeSample& sample){
            const float age = exclusion.wakeTime - sample.time;
            const float life = std::max(1.0f - age / fade, 0.0f);
            Crest crest;
            crest.offset = halfWidth + sample.speed * std::tan(getWakeAngle(sample.speed, 2.0f * halfLength)) * age;
            crest.wavelength = std::max(WATER_TWO_PI * sample.speed * sample.speed / 9.81f, 2.0f * texel);
            crest.phase = std::cos(WATER_TWO_PI * sample.speed * age / crest.wavelength);
            // highest at the cusps, where the transverse waves meet it
            const float cusp = std::max(crest.phase, 0.0f);
            crest.strength = waveStrength * smoothstep(0.05f, 0.6f, sample.speed / hullSpeed) * life * std::sqrt(life) * (0.3f + 0.7f * cusp * cusp);
            // half the diverging wavelength at the cusps
            crest.width = std::clamp(2.1f * sample.speed * sample.speed / 9.81f, 2.0f * texel, std::max(halfLength, 2.0f * texel));
            return crest;
        };

        const Vector2 center(exclusion.wakeLastPosition.x, exclusion.wakeLastPosition.z);
        const bool churning = crossing && speed > 0.05f;
        // ends the track, so waves grow with the hull instead of a sample at a time
        const WaterWakeSample bow = {center + direction * halfLength, direction, speed, exclusion.wakeTime, waterEntity};
        const size_t samples = exclusion.wakeHistory.size();
        for (size_t s = 1; s < samples + (churning ? 1 : 0); s++){
            const WaterWakeSample& a = exclusion.wakeHistory[s - 1];
            const WaterWakeSample& b = (s < samples) ? exclusion.wakeHistory[s] : bow;
            if (a.last || a.water != waterEntity || b.water != waterEntity || (b.position - a.position).length() > std::max(3.0f, halfLength))
                continue;

            const Crest crestA = getCrest(a);
            const Crest crestB = getCrest(b);
            if (crestA.strength <= 0.0f && crestB.strength <= 0.0f)
                continue;

            const Vector2 acrossA(-a.direction.y, a.direction.x);
            const Vector2 acrossB(-b.direction.y, b.direction.x);
            const float width = 0.5f * (crestA.width + crestB.width);
            const float innerA = crestA.offset - 1.6f * crestA.width;
            const float innerB = crestB.offset - 1.6f * crestB.width;
            for (float side : {-1.0f, 1.0f}){
                stampWake(waves, a.position + acrossA * (side * crestA.offset), b.position + acrossB * (side * crestB.offset),
                        width, crestA.strength, crestB.strength, true);
                if (innerA > halfWidth && innerB > halfWidth){
                    stampWake(waves, a.position + acrossA * (side * innerA), b.position + acrossB * (side * innerB),
                            width, 0.5f * crestA.strength, 0.5f * crestB.strength, true);
                }
            }

            if (crestB.phase > 0.0f){
                const float strength = 0.45f * crestB.strength * crestB.phase * crestB.phase;
                stampWake(waves, b.position - acrossB * crestB.offset, b.position + acrossB * crestB.offset,
                        std::max(0.25f * crestB.wavelength, texel), strength, strength, true);
            }

            // the bow waves of a fast hull break as they form
            if (exclusion.wakeTime - b.time < 0.6f){
                const float breaking = foamStrength * 0.8f * smoothstep(0.8f, 1.4f, b.speed / hullSpeed);
                for (float side : {-1.0f, 1.0f}){
                    const Vector2 point = b.position + acrossB * (side * crestB.offset);
                    stampWake(foam, point, point, 0.6f * crestB.width, breaking, breaking, false);
                }
            }
        }

        if (!churning)
            return;

        const float ratio = speed / hullSpeed;
        const Vector2 across(-direction.y, direction.x);
        const Vector2 stern = center - direction * halfLength;
        const Vector2 from = (exclusion.wakeSternValid && (stern - exclusion.wakeLastStern).length() < 3.0f) ? exclusion.wakeLastStern : stern;
        const float churn = foamStrength * 0.9f * smoothstep(0.05f, 0.5f, ratio);
        stampWake(foam, from, stern, halfWidth * (0.6f + 0.4f * std::min(ratio, 1.0f)), churn, churn, false);
        exclusion.wakeLastStern = stern;
        exclusion.wakeSternValid = true;

        // along the hull, from beam to beam past the bow
        const float spray = foamStrength * smoothstep(0.3f, 1.0f, ratio);
        const Vector2 moved = exclusion.wakeVelocity * step;
        for (int i = -10; i <= 10; i++){
            const float angle = Angle::degToRad(10.0f * (float)i);
            const Vector2 edge = center + direction * (halfLength * std::cos(angle)) + across * (halfWidth * std::sin(angle));
            const float strength = spray * (0.55f + 0.45f * std::cos(angle));
            stampWake(foam, edge - moved, edge, std::max(1.2f * texel, 0.2f * halfWidth), strength, strength, false);
        }
    }

    // the texels a moved map now covers still hold those it left
    void moveWakeMap(WaterComponent& water, int originX, int originZ){
        const int size = WATER_WAKE_MAP_SIZE;
        const int shiftX = originX - water.wakeOrigin[0];
        const int shiftZ = originZ - water.wakeOrigin[1];
        if (std::abs(shiftX) >= size || std::abs(shiftZ) >= size){
            std::fill(water.wakeFoam.begin(), water.wakeFoam.end(), 0.0f);
            std::fill(water.wakeWaves.begin(), water.wakeWaves.end(), 0.0f);
        }else{
            const int fromX = (shiftX > 0) ? water.wakeOrigin[0] + size : originX;
            const int toX = (shiftX > 0) ? originX + size : water.wakeOrigin[0];
            for (int x = fromX; x < toX; x++){
                for (size_t t = wrapWakeTexel(x, size); t < water.wakeFoam.size(); t += size){
                    water.wakeFoam[t] = 0.0f;
                    water.wakeWaves[t] = 0.0f;
                }
            }
            const int fromZ = (shiftZ > 0) ? water.wakeOrigin[1] + size : originZ;
            const int toZ = (shiftZ > 0) ? originZ + size : water.wakeOrigin[1];
            for (int z = fromZ; z < toZ; z++){
                const size_t row = (size_t)wrapWakeTexel(z, size) * size;
                std::fill_n(water.wakeFoam.begin() + row, size, 0.0f);
                std::fill_n(water.wakeWaves.begin() + row, size, 0.0f);
            }
        }
        water.wakeOrigin[0] = originX;
        water.wakeOrigin[1] = originZ;
    }

    void destroyWaterWake(WaterComponent& water){
        water.wakeTexture.destroyTexture();
        water.wakeFoam.clear();
        water.wakeWaves.clear();
        water.wakeTexels.clear();
        water.wakeActive = false;
        water.wakeNeedUpload = false;
    }

    void resetWaterWake(WaterExclusionComponent& exclusion){
        exclusion.wakeHistory.clear();
        exclusion.wakeVelocity = Vector2(0.0f, 0.0f);
        exclusion.wakeTracked = false;
        exclusion.wakeSternValid = false;
        exclusion.wakeWater = NULL_ENTITY;
    }
}

// One dispatch per draw, even when several simulation steps precede it.
struct RenderSystem::WakeCompute {
    TextureRender maps[2];
    int current = 0;
    int originX = 0, originZ = 0;
    bool valid = false, advanced = false;
    float decay = 1.0f, foamBound = 0.0f;
    std::vector<WakeStamp> stamps;
    std::vector<Vector4> data;
    std::vector<uint32_t> indices;
    static constexpr int tiles = (WATER_WAKE_MAP_SIZE + 15) / 16;
    std::array<std::vector<uint32_t>, tiles * tiles> bins;

    struct Stream {
        BufferRender buffer;
        unsigned int capacity = 0;

        bool upload(const void* source, size_t bytes){
            if (bytes > (1u << 31)) return false;
            if (bytes > capacity){
                buffer.destroyBuffer();
                capacity = std::max(4096u, capacity);
                while (capacity < bytes) capacity *= 2;
                if (!buffer.createBuffer(capacity, nullptr, BufferType::STORAGE_BUFFER, BufferUsage::STREAM))
                    return false;
            }
            buffer.updateBuffer((unsigned int)bytes, source);
            return true;
        }
    } shapes, lists;

    ~WakeCompute(){
        for (auto& map : maps) map.destroyTexture();
        shapes.buffer.destroyBuffer();
        lists.buffer.destroyBuffer();
    }

    void advance(float factor, int x, int z){
        advanced = true;
        decay *= factor;
        foamBound *= factor;
        // A minimized window can keep updating indefinitely without a draw.
        // Limit only carried foam so the current step still covers every hull.
        constexpr size_t maxPendingFoam = 2048;
        stamps.erase(std::remove_if(stamps.begin(), stamps.end(), [=](const WakeStamp& stamp){
            return stamp.params.w > 0.5f || !stamp.overlaps(x, z) ||
                   std::max(stamp.params.y, stamp.params.z) * factor <= 0.002f;
        }), stamps.end());
        if (stamps.size() > maxPendingFoam)
            stamps.erase(stamps.begin(), stamps.end() - maxPendingFoam);
        for (auto& stamp : stamps){
            stamp.params.y *= factor;
            stamp.params.z *= factor;
        }
    }

    bool submit(ComputeRender& program, const WaterComponent& water){
        constexpr int size = WATER_WAKE_MAP_SIZE;
        for (auto& map : maps){
            if (!map.isCreated() && !map.createStorageImage("Water wake", size, size, ColorFormat::RGBA16F))
                return false;
        }
        const int x = water.wakeOrigin[0], z = water.wakeOrigin[1];
        const float texel = water.wakeTexelSize;
        for (auto& bin : bins) bin.clear();
        data.clear();
        for (const auto& stamp : stamps){
            if (!stamp.overlaps(x, z)) continue;
            for (int row = std::max(0, stamp.minZ - z) / 16; row < tiles && row * 16 <= stamp.maxZ - z; ++row){
                for (int col = std::max(0, stamp.minX - x) / 16; col < tiles && col * 16 <= stamp.maxX - x; ++col)
                    bins[row * tiles + col].push_back((uint32_t)data.size());
            }
            data.push_back(stamp.line);
            data.push_back(stamp.params);
        }
        // Prefix offsets followed by each tile's variable-length list of stamp indices.
        indices.resize(bins.size() + 1);
        for (size_t i = 0; i < bins.size(); ++i){
            indices[i] = (uint32_t)indices.size();
            indices.insert(indices.end(), bins[i].begin(), bins[i].end());
        }
        indices[bins.size()] = (uint32_t)indices.size();
        if (data.empty()) data.emplace_back();
        if (!shapes.upload(data.data(), data.size() * sizeof(Vector4)) ||
            !lists.upload(indices.data(), indices.size() * sizeof(uint32_t))) return false;

        const Vector4 params[] = {
            Vector4(x * texel, z * texel, texel, decay),
            Vector4(float(x - originX), float(z - originZ), valid ? 1.0f : 0.0f, advanced ? 0.0f : 1.0f)
        };
        if (!program.dispatch((size + 7) / 8, (size + 7) / 8, 1,
                {{"Stamps", &shapes.buffer}, {"Tiles", &lists.buffer}}, {{"Wake", params, sizeof(params)}},
                {{"nextWake", &maps[1 - current]}}, {{"previousWake", &maps[current]}})) return false;
        current = 1 - current;
        originX = x;
        originZ = z;
        valid = true;
        advanced = false;
        stamps.clear();
        decay = 1.0f;
        return true;
    }
};

bool RenderSystem::prepareWakeCompute(){
    if (wakeFailed || Engine::isAsyncThread()) return false;
    if (wakeReady) return true;
    if (!TextureRender::supportsStorageImage(ColorFormat::RGBA16F)){
        wakeFailed = true;
        return false;
    }
    const auto result = requestCompute(ShaderType::WATER_WAKE);
    if (result.state == ResourceLoadState::Loading || result.state == ResourceLoadState::NotStarted) return false;
    wakeReady = result.state == ResourceLoadState::Finished && wakeProgram.create(result.data);
    wakeFailed = !wakeReady;
    return wakeReady;
}

void RenderSystem::releaseWakeMap(Entity entity){
    wakeMaps.erase(entity);
}

namespace {
    // as getSurf in water_surf.glsl, calm = what is left of the other waves
    float getWaterSurf(const WaterComponent& water, const Vector2& p, Vector2& slope, float& calm){
        slope = Vector2(0.0f, 0.0f);
        calm = 1.0f;
        if (!water.shore || !water.shore->isReady())
            return 0.0f;

        const WaterShore::Point shore = water.shore->getPoint(p);
        calm = smoothstep(0.0f, 1.0f, -shore.height / std::max(2.5f * water.waveHeight, 0.001f));

        const Vector4 times = getSurfTimes(water);
        const float largest = 1.2f * water.surfHeight * shore.power;
        const float steepness = std::max(shore.slope, 0.02f);
        if (shore.power <= 0.0f || shore.distance < -1.1f * times.x ||
                shore.distance > std::min(5.0f * largest, 1.2f * largest / steepness) + 0.1f * times.x)
            return 0.0f;

        const float period = getSurfPeriod(water);
        const float angle = Angle::defaultToRad(water.waveDirection);
        const Vector2 q = p / times.x;
        const float now = water.surfTime - 0.03f * (p.x * std::cos(angle) - p.y * std::sin(angle)) -
                0.27f * period * getSurfSway(q, Vector2(1.05f, 0.38f), Vector2(-0.31f, 0.66f), 0.7f, 2.9f);
        const float inland = shore.distance - 0.04f * times.x * getSurfSway(q, Vector2(3.3f, 1.2f), Vector2(-2.4f, 5.6f), 1.3f, 4.1f);
        float height = 0.0f;
        float rise = 0.0f;
        for (int i = 0; i < SURF_WAVES; i++){
            const float last = std::floor(now / period) - (float)i;
            const float age = now - last * period;
            const float turn = ((float)water.surfWave + last) * WATER_TWO_PI / (float)SURF_NUMBERS;
            const float sway = getSurfSway(q, Vector2(1.46f, 0.53f), Vector2(-0.87f, 2.11f), 391.0f * turn, 633.0f * turn);
            const float size = water.surfHeight * shore.power * (0.8f + 0.25f * sway + 0.15f * std::sin(171.0f * turn));
            const float top = std::min(5.0f * size, 1.2f * size / steepness);

            const float comes = std::clamp(age / times.y, 0.0f, 1.0f);
            const float runs = std::clamp((age - times.y) / times.z, 0.0f, 1.0f);
            const float leaves = std::clamp((age - times.y - times.z) / times.w, 0.0f, 1.0f);
            const float edge = -times.x * std::pow(1.0f - comes, 1.12f) + top * runs * (2.0f - runs) -
                    (top + 0.13f * times.x) * std::pow(leaves, 1.55f);
            const float behind = edge - inland;
            if (behind <= 0.0f)
                continue;

            const float crest = size * smoothstep(0.0f, 0.5f, comes) * (1.0f - 0.55f * smoothstep(0.75f, 1.0f, comes)) *
                    (1.0f - 0.7f * runs) * (1.0f - leaves);
            const float face = std::max(size * (3.5f - 2.2f * smoothstep(0.3f, 0.8f, comes)), 0.01f);
            if (behind < face){
                const float s = behind / face;
                height += crest * s * s * (3.0f - 2.0f * s);
                rise -= crest * 6.0f * s * (1.0f - s) / face;
            }else{
                const float back = std::max(size * 4.5f, 0.01f);
                const float s = (behind - face) / back;
                const float kept = crest * std::exp(-s * s);
                height += kept;
                rise += 2.0f * s * kept / back;
            }
        }

        const float fit = std::clamp(2.0f * water.surfHeight / std::max(water.cellSize, 0.0001f) - 0.5f, 0.0f, 1.0f);
        slope.x = fit * rise * (water.shore->getPoint(Vector2(p.x + 1.0f, p.y)).distance - shore.distance);
        slope.y = fit * rise * (water.shore->getPoint(Vector2(p.x, p.y + 1.0f)).distance - shore.distance);
        return fit * height;
    }
}

// the surface offset over the world point (x, z), from the grid point the waves move onto it
Vector3 RenderSystem::getWaterSurfaceOffset(const WaterComponent& water, float x, float z, Vector3* normal){
    Vector2 surfSlope;
    float calm;
    const float surf = getWaterSurf(water, Vector2(x, z), surfSlope, calm);

    if (water.spectrum){
        water.spectrum->finish();

        Vector2 p(x, z);
        Vector2 slope;
        Vector3 offset = water.spectrum->getOffset(p, water.cellSize, &slope) * calm;
        for (int i = 0; i < 8; i++){
            const Vector2 residual(p.x + offset.x - x, p.y + offset.z - z);
            if (residual.squaredLength() < 1.0e-4f)
                break;
            p -= residual;
            offset = water.spectrum->getOffset(p, water.cellSize, &slope) * calm;
        }
        if (normal){
            *normal = Vector3(-slope.x * calm - surfSlope.x, 1.0f, -slope.y * calm - surfSlope.y).normalized();
        }
        offset.y += surf;
        return offset;
    }

    WaterWave waves[WATER_WAVE_COUNT];
    getWaterWaves(water, waves);
    const float steepness = getWaterSteepness(water, waves);
    for (WaterWave& wave : waves){
        wave.lift *= calm;
    }

    // Newton steps on p + offset(p) = (x, z), a map the steepness cap keeps from folding
    Vector2 p(x, z);
    Vector3 tangent, binormal;
    Vector3 offset = sumWaterWaves(water, waves, steepness, p, tangent, binormal);
    for (int i = 0; i < 8; i++){
        const Vector2 residual(p.x + offset.x - x, p.y + offset.z - z);
        if (residual.squaredLength() < 1.0e-8f)
            break;

        const float det = tangent.x * binormal.z - binormal.x * tangent.z;
        if (det > 1.0e-4f){
            p.x -= (binormal.z * residual.x - binormal.x * residual.y) / det;
            p.y -= (tangent.x * residual.y - tangent.z * residual.x) / det;
        }else{
            p -= residual;
        }
        offset = sumWaterWaves(water, waves, steepness, p, tangent, binormal);
    }

    if (normal){
        *normal = binormal.crossProduct(tangent).normalized();
        if (surf != 0.0f){
            *normal = Vector3(normal->x / normal->y - surfSlope.x, 1.0f, normal->z / normal->y - surfSlope.y).normalized();
        }
    }

    offset.y += surf;
    return offset;
}

// From the world pose, which the physics steps keep current for a body, unlike the model
// matrix. A hull tests its exact planes, which its map only approximates.
bool RenderSystem::isInsideWaterExclusion(const WaterExclusionComponent& exclusion, const Transform& transform, const Vector3& point){
    const Vector3& scale = transform.worldScale;
    if (exclusion.aabb.isNull() || scale.x * scale.y * scale.z == 0.0f)
        return false;

    const Matrix4 modelMatrix = Matrix4::translateMatrix(transform.worldPosition) *
            transform.worldRotation.getRotationMatrix() * Matrix4::scaleMatrix(scale);
    if (!(modelMatrix * exclusion.aabb).contains(point))
        return false;

    if (exclusion.shape == WaterExclusionShape::HULL){
        const Vector3 local = modelMatrix.inverse() * point;
        for (const Vector4& plane : exclusion.hullPlanes){
            if (plane.x * local.x + plane.y * local.y + plane.z * local.z > plane.w)
                return false;
        }
        return !exclusion.hullPlanes.empty();
    }

    const Vector3 q = getWaterExclusionSpace(exclusion, modelMatrix) * point;
    if (q.x < 0.0f || q.x > 1.0f || q.y < 0.0f || q.y > 1.0f || q.z < 0.0f || q.z > 1.0f)
        return false;

    return exclusion.shape != WaterExclusionShape::SPHERE || (q - Vector3(0.5f, 0.5f, 0.5f)).squaredLength() <= 0.25f;
}

// Built-in ripples: a sum of sines on whole wave numbers, so the map tiles seamlessly
std::shared_ptr<TextureRender> RenderSystem::getDefaultWaterNormalMap(){
    static const std::string id = "water|normal|default";

    if (std::shared_ptr<TextureRender> cached = TexturePool::get(id)){
        return cached;
    }

    struct Ripple{
        int kx;
        int ky;
        float slope;
        float phase;
    };

    // fixed seed: the same ripples on every run and platform
    uint32_t seed = 1337u;
    auto random01 = [&seed](){
        seed = seed * 1664525u + 1013904223u;
        return (float)(seed >> 8) * (1.0f / 16777216.0f);
    };

    std::vector<Ripple> ripples;
    float meanSquare = 0.0f;
    while (ripples.size() < 40){
        const float angle = random01() * WATER_TWO_PI;
        const float cycles = 3.0f + random01() * 15.0f;
        const int kx = (int)std::lround(std::cos(angle) * cycles);
        const int ky = (int)std::lround(std::sin(angle) * cycles);
        if (kx == 0 && ky == 0)
            continue;
        const float k2 = (float)(kx * kx + ky * ky);
        const float slope = WATER_TWO_PI / std::pow(k2, 0.7f);
        ripples.push_back({kx, ky, slope, random01() * WATER_TWO_PI});
        meanSquare += 0.5f * slope * slope * k2;
    }

    // slopes scaled to a fixed root mean square, calm on average and steep in places
    const float scale = 0.45f / std::sqrt(meanSquare);

    const int size = 256;
    std::vector<uint32_t> pixels((size_t)size * size);
    for (int y = 0; y < size; y++){
        for (int x = 0; x < size; x++){
            float dx = 0.0f;
            float dy = 0.0f;
            for (const Ripple& ripple : ripples){
                const float c = ripple.slope * std::cos(WATER_TWO_PI * (ripple.kx * x + ripple.ky * y) / size + ripple.phase);
                dx += c * ripple.kx;
                dy += c * ripple.ky;
            }
            Vector3 normal(-dx * scale, -dy * scale, 1.0f);
            normal.normalize();
            const uint32_t r = (uint32_t)std::lround((normal.x * 0.5f + 0.5f) * 255.0f);
            const uint32_t g = (uint32_t)std::lround((normal.y * 0.5f + 0.5f) * 255.0f);
            const uint32_t b = (uint32_t)std::lround((normal.z * 0.5f + 0.5f) * 255.0f);
            pixels[y * size + x] = (0xFFu << 24) | (b << 16) | (g << 8) | r;
        }
    }

    void* data[1] = {pixels.data()};
    size_t dataSize[1] = {pixels.size() * sizeof(uint32_t)};

    std::shared_ptr<TextureRender> render = std::make_shared<TextureRender>();
    // mipmapped, so distant ripples average out instead of shimmering
    if (!render->createTexture(id, size, size, ColorFormat::RGBA, TextureType::TEXTURE_2D, 1, data, dataSize,
            TextureFilter::LINEAR_MIPMAP_LINEAR, TextureFilter::LINEAR, TextureWrap::REPEAT, TextureWrap::REPEAT)){
        render->destroyTexture();
        return NULL;
    }

    TexturePool::add(id, render);
    return render;
}

bool RenderSystem::loadWater(Entity entity, WaterComponent& water, uint16_t pipelines){

    if (!Engine::isViewLoaded())
        return false;

    ObjectRender& render = water.render;

    render.beginLoad(PrimitiveType::TRIANGLES);

    const bool receiveShadows = hasLights && hasShadows && water.receiveShadows;
    water.colorShaderType = froxelReady && hasFog ? ShaderType::VOLUME_WATER : ShaderType::WATER;
    water.shaderProperties = ShaderPool::getWaterProperties(hasFog, water.depthEffects, water.planarReflection, receiveShadows, water.refraction,
        water.waveType == WaterWaveType::OCEAN, water.surfHeight > 0.0f, !water.foamTexture.empty());
    const std::string& waterShaderSrc = water.shader.empty() ? scene->getDefaultCustomShader(ShaderType::WATER) : water.shader;
    water.customShaderId = ShaderPool::registerCustomShader(waterShaderSrc);
    water.shaderRender = requestShader(water.colorShaderType, water.shaderProperties, water.customShaderId, entity);
    if (!water.shaderRender->isCreated()){
        // A custom shader that failed to compile falls back to the built-in shader (so the
        // object stays visible and loading finishes); retried after its source changes.
        if (water.customShaderId != 0 && ShaderPool::isShaderBuildFailed(water.colorShaderType, water.shaderProperties, water.customShaderId)){
            water.customShaderId = 0;
            water.shaderRender = requestShader(water.colorShaderType, water.shaderProperties, 0, entity);
        }
        if (!water.shaderRender->isCreated())
            return false;
    }
    render.setShader(water.shaderRender.get());
    ShaderData& shaderData = water.shaderRender.get()->shaderData;

    // built-in ripples as fallback, recreated after a view loss clears the pools
    if (!water.defaultNormalMap || !water.defaultNormalMap->isCreated()){
        water.defaultNormalMap = getDefaultWaterNormalMap();
    }
    TextureRender* normalRender = getMaterialTextureRender(water.normalTexture, water.defaultNormalMap.get(), true);
    if (!normalRender || !normalRender->isCreated())
        return false;
    render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATERNORMAL), ShaderStageType::FRAGMENT, normalRender);
    if (!water.foamTexture.empty()){
        TextureRender* foamRender = getMaterialTextureRender(water.foamTexture, &emptyWhite, true);
        if (!foamRender || !foamRender->isCreated())
            return false;
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATERFOAM), ShaderStageType::FRAGMENT, foamRender);
    }
    if (!loadShaderTextures(water.shaderTextures, shaderData, render))
        return false;
    water.needUpdateTexture = false;

    water.slotVSParams = shaderData.getUniformBlockIndex(UniformBlockType::WATER_VS_PARAMS);
    water.slotFSParams = shaderData.getUniformBlockIndex(UniformBlockType::WATER_FS_PARAMS);
    water.slotFSLighting = shaderData.getUniformBlockIndex(UniformBlockType::FS_LIGHTING);
    water.slotFSFog = hasFog ? shaderData.getUniformBlockIndex(UniformBlockType::FS_FOG) : -1;
    water.slotFSVolume = hasFog ? shaderData.getUniformBlockIndexByName("u_fs_volume") : -1;
    if (water.slotFSVolume >= 0){
        render.addTexture(shaderData.getTextureIndexByName("u_fogVolume"), ShaderStageType::FRAGMENT, &froxelTexture);
    }
    if (receiveShadows){
        water.slotFSShadows = shaderData.getUniformBlockIndex(UniformBlockType::FS_SHADOWS);
    }
    water.paramsVS.resolve(shaderData, "u_vs_params", ShaderStageType::VERTEX);
    water.paramsFS.resolve(shaderData, "u_fs_params", ShaderStageType::FRAGMENT);
    const ShaderUniformValues* inheritedUniforms = scene->getInheritedShaderUniforms(ShaderType::WATER, water.shader);
    water.paramsVS.writeObject(water.shaderUniforms, inheritedUniforms);
    water.paramsFS.writeObject(water.shaderUniforms, inheritedUniforms);
    water.needUpdateShaderUniforms = false;

    // grid on local XZ, kept by reloads that only change the shader
    const unsigned int cells = water.adaptiveGrid ? WaterGrid::getCells(water) :
        std::clamp(water.subdivisions, 1u, (unsigned int)MAX_WATER_SUBDIVISIONS);
    const Matrix4& modelMatrix = scene->getComponent<Transform>(entity).modelMatrix;
    const unsigned int rings = water.adaptiveGrid ? WaterGrid::getRings(water, WaterGrid::getWorldSize(water, modelMatrix)) : 0;
    const bool sameGrid = water.indexCount > 0 && water.gridCells == cells &&
        (water.adaptiveGrid ? water.gridRings >= rings : water.gridRings == 0 && water.gridSize == water.size);
    if (!sameGrid && water.adaptiveGrid){
        std::vector<Vector3> vertices;
        std::vector<uint32_t> indices;
        WaterGrid::build(cells, rings, vertices, indices, water.gridBlocks);

        water.buffer.clearAll();
        water.buffer.addAttribute(AttributeType::POSITION, 3);
        Attribute* positions = water.buffer.getAttribute(AttributeType::POSITION);
        for (const Vector3& vertex : vertices){
            water.buffer.addVector3(positions, vertex);
        }
        water.indices.clearAll();
        water.indices.addAttribute(AttributeType::INDEX, AttributeDataType::UNSIGNED_INT, 1, 0);
        water.indices.setStride(sizeof(uint32_t));
        water.indices.setValues(0, water.indices.getAttribute(AttributeType::INDEX), indices.size(), (char*)indices.data(), sizeof(uint32_t));

        water.indexCount = (unsigned int)indices.size();
        water.gridCells = cells;
        water.gridRings = rings;
    }else if (!sameGrid){
        const unsigned int row = cells + 1;
        const float width = water.size.x;
        const float depth = water.size.y;

        water.buffer.clearAll();
        water.buffer.addAttribute(AttributeType::POSITION, 3);
        Attribute* positions = water.buffer.getAttribute(AttributeType::POSITION);
        for (unsigned int z = 0; z < row; z++){
            for (unsigned int x = 0; x < row; x++){
                water.buffer.addVector3(positions, Vector3(
                    width * ((float)x / (float)cells - 0.5f),
                    0.0f,
                    depth * ((float)z / (float)cells - 0.5f)));
            }
        }

        // finer grids pass the 16-bit index limit
        water.indices.clearAll();
        water.indices.addAttribute(AttributeType::INDEX, AttributeDataType::UNSIGNED_INT, 1, 0);
        water.indices.setStride(sizeof(uint32_t));
        Attribute* attIndex = water.indices.getAttribute(AttributeType::INDEX);
        for (unsigned int z = 0; z < cells; z++){
            for (unsigned int x = 0; x < cells; x++){
                const uint32_t i0 = z * row + x;
                const uint32_t i1 = i0 + 1;
                const uint32_t i2 = i0 + row;
                const uint32_t i3 = i2 + 1;
                // counter-clockwise seen from above
                water.indices.addUInt32(attIndex, i0);
                water.indices.addUInt32(attIndex, i2);
                water.indices.addUInt32(attIndex, i1);
                water.indices.addUInt32(attIndex, i1);
                water.indices.addUInt32(attIndex, i2);
                water.indices.addUInt32(attIndex, i3);
            }
        }

        water.indexCount = cells * cells * 6;
        water.gridCells = cells;
        water.gridRings = 0;
        water.gridBlocks.clear();
        water.gridSize = water.size;
    }
    Attribute* attVertex = water.buffer.getAttribute(AttributeType::POSITION);

    // a retried load may already hold them
    water.buffer.getRender()->destroyBuffer();
    water.indices.getRender()->destroyBuffer();
    if (!water.buffer.getRender()->createBuffer(water.buffer.getSize(), water.buffer.getData(), water.buffer.getType(), water.buffer.getUsage()) ||
        !water.indices.getRender()->createBuffer(water.indices.getSize(), water.indices.getData(), water.indices.getType(), water.indices.getUsage())){
        Log::error("Cannot create the water grid buffers of entity %u", entity);
        water.buffer.getRender()->destroyBuffer();
        water.indices.getRender()->destroyBuffer();
        return false;
    }

    render.addAttribute(shaderData.getAttrIndex(AttributeType::POSITION), water.buffer.getRender(), attVertex->getElements(), attVertex->getDataType(), water.buffer.getStride(), attVertex->getOffset(), attVertex->getNormalized(), attVertex->getPerInstance());
    render.setIndex(water.indices.getRender(), AttributeDataType::UNSIGNED_INT, 0);

    // no culling to show it from below, depth written for the transparencies drawn after it
    if (!render.endLoad(pipelines, false, true, CullingMode::BACK, WindingOrder::CCW)){
        return false;
    }

    reportFailedShader(waterShaderSrc, water.customShaderId);
    water.needReload = false;
    water.loadCalled = true;
    SystemRender::addQueueCommand(&changeWaterLoaded, new check_load_t{scene, entity});

    return true;
}

void RenderSystem::advanceWater(WaterComponent& water, float seconds){
    WaterWave waves[WATER_WAVE_COUNT];
    getWaterWaves(water, waves);

    // integrated so speed changes do not jump, wrapped to keep precision
    for (int i = 0; i < WATER_WAVE_COUNT; i++){
        water.wavePhase[i] = std::fmod(water.wavePhase[i] + getWaterWaveFrequency(water, waves[i]) * seconds, WATER_TWO_PI);
    }
    // whitecaps run with the longest wave, wrapped where their pattern repeats
    const float crestSpeed = getWaterWaveFrequency(water, waves[0]) / WATER_TWO_PI;
    water.crestTravel = std::fmod(water.crestTravel + crestSpeed * seconds, WATER_CREST_REPEAT);

    // the two ripple layers drift apart, in normal map tiles
    const float travel = water.rippleSpeed * seconds / std::max(water.normalScale, 0.01f);
    const Vector2 direction = waves[0].direction;
    const Vector2 across(direction.x * 0.6f - direction.y * 0.8f, direction.x * 0.8f + direction.y * 0.6f);
    water.rippleOffset[0] += direction * travel;
    water.rippleOffset[1] += across * (travel * 0.75f);
    for (int i = 0; i < 2; i++){
        water.rippleOffset[i].x -= std::floor(water.rippleOffset[i].x);
        water.rippleOffset[i].y -= std::floor(water.rippleOffset[i].y);
    }

    water.time = std::fmod(water.time + seconds, 10000.0f);

    if (water.surfHeight > 0.0f){
        const float period = getSurfPeriod(water);
        const float now = water.surfTime + seconds * water.waveSpeed;
        const float ended = std::floor(now / period);
        water.surfTime = std::clamp(now - ended * period, 0.0f, period);
        water.surfWave = (unsigned int)((int)water.surfWave + (int)ended) % SURF_NUMBERS;
    }

    // the workers have until the next frame
    if (water.spectrum){
        const float step = seconds * water.waveSpeed;
        water.spectrumTime = std::fmod(water.spectrumTime + step, WaterSpectrum::PERIOD);
        if (water.spectrumTime < 0.0f)
            water.spectrumTime += WaterSpectrum::PERIOD;
        water.spectrum->start(getWaterSpectrumSettings(water), water.spectrumTime, std::abs(step));
    }
}

void RenderSystem::advanceWaters(){
    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++){
        WaterComponent& water = waters->getComponentFromIndex(i);
        if (water.pendingTime > 0.0f){
            advanceWater(water, water.pendingTime);
            water.pendingTime = 0.0f;
        }
    }
}

void RenderSystem::updateWater(Entity entity, WaterComponent& water, Transform& transform, uint16_t pipelines, double dt){
    // applied by advanceWaters()
    if (!animationPaused)
        water.pendingTime += (float)dt;

    // the variant follows the scene fog and shadows, and the water switches
    if (water.loaded && !water.needReload &&
            water.shaderProperties != ShaderPool::getWaterProperties(hasFog, water.depthEffects, water.planarReflection,
                hasLights && hasShadows && water.receiveShadows, water.refraction, water.waveType == WaterWaveType::OCEAN,
                water.surfHeight > 0.0f, !water.foamTexture.empty())){
        water.needReload = true;
    }
    if (water.loaded && water.adaptiveGrid && WaterGrid::getRings(water, WaterGrid::getWorldSize(water, transform.modelMatrix)) > water.gridRings){
        water.needReload = true;
    }

    if (water.loaded && water.needReload){
        destroyWater(entity, water);
    }
    if (!water.loadCalled){
        loadWater(entity, water, pipelines);
    }
    // with the water, so a first dive does not stall and a fork shows its uniforms and errors
    if (water.loaded && !water.needReload && water.underwater){
        loadUnderwater(water);
    }

    if (water.waveType == WaterWaveType::OCEAN){
        // a copied water makes its own
        const bool made = !water.spectrum || water.spectrum.use_count() > 1;
        if (made)
            water.spectrum = std::make_shared<WaterSpectrum>();
        // as time passes advanceWater() does it
        if (made || water.pendingTime <= 0.0f)
            water.spectrum->start(getWaterSpectrumSettings(water), water.spectrumTime, 0.0f);
    }else if (water.spectrum){
        water.spectrum.reset();
    }

    const float height = getWaterReach(water);
    const float halfWidth = std::abs(water.size.x) * 0.5f;
    const float halfDepth = std::abs(water.size.y) * 0.5f;
    water.aabb = AABB(-halfWidth, -height, -halfDepth, halfWidth, height, halfDepth);

    water.cellSize = water.adaptiveGrid ? WaterGrid::getCellSize(water) :
        std::max(std::abs(water.size.x * transform.worldScale.x), std::abs(water.size.y * transform.worldScale.z)) /
        (float)std::clamp(water.subdivisions, 1u, (unsigned int)MAX_WATER_SUBDIVISIONS);

    AABB flat(-halfWidth, 0.0f, -halfDepth, halfWidth, 0.0f, halfDepth);
    water.worldAABB = transform.modelMatrix * flat;
    water.worldAABB.setExtents(
        water.worldAABB.getMinimum() - Vector3(height, height, height),
        water.worldAABB.getMaximum() + Vector3(height, height, height));
}

void RenderSystem::updateSpectrumTexture(WaterComponent& water){
    if (!water.spectrum || !water.loaded)
        return;

    water.spectrum->finish();
    const int size = (int)water.spectrum->getSettings().resolution;
    const bool created = water.spectrumTexture.isCreated() && water.spectrumTextureSize == size;
    if (!created){
        water.spectrumTexture.destroyTexture();
        water.spectrumTextureSize = size;
        if (!water.spectrumTexture.createDynamicTextureArray("water|spectrum", size, size, WaterSpectrum::LAYERS, water.spectrum->getMipmaps(),
                TextureFilter::LINEAR_MIPMAP_LINEAR, TextureWrap::REPEAT))
            return;
    }
    if (water.spectrum->takeUpload() || !created){
        const std::vector<uint16_t>& texels = water.spectrum->getTexels();
        water.spectrumTexture.updateTexture(texels.data(), texels.size() * sizeof(uint16_t));
    }
}

namespace {
    // the terrains, and the meshes on these layers
    std::vector<Entity> findWaterGround(Scene* scene, uint32_t mask){
        std::vector<Entity> found;
        auto terrains = scene->getComponentArray<TerrainComponent>();
        for (int i = 0; i < terrains->size(); i++){
            TerrainComponent& terrain = terrains->getComponentFromIndex(i);
            Transform* transform = scene->findComponent<Transform>(terrains->getEntity(i));
            if (transform && transform->visibleInHierarchy && terrain.heightMapLoaded && terrain.terrainSize > 0.0f &&
                    terrain.heightMap.hasData() && terrain.heightMap.getData().getData()){
                found.push_back(terrains->getEntity(i));
            }
        }
        if (mask == 0)
            return found;

        auto meshes = scene->getComponentArray<MeshComponent>();
        for (int i = 0; i < meshes->size(); i++){
            const Entity entity = meshes->getEntity(i);
            Transform* transform = scene->findComponent<Transform>(entity);
            if (transform && transform->visibleInHierarchy && (transform->layersInHierarchy & mask) &&
                    !scene->findComponent<TerrainComponent>(entity) && !scene->findComponent<InstancedMeshComponent>(entity)){
                found.push_back(entity);
            }
        }
        return found;
    }

    uint64_t getWaterGroundSignature(Scene* scene, const std::vector<Entity>& entities){
        uint64_t hash = 14695981039346656037ull;
        auto mix = [&hash](uint64_t value){
            hash = (hash ^ value) * 1099511628211ull;
        };
        for (Entity entity : entities){
            TerrainComponent* terrain = scene->findComponent<TerrainComponent>(entity);
            mix(entity);
            mix(terrain ? terrain->heightRevision : PhysicsSystem::getMeshSignature(scene, entity));

            const Matrix4& matrix = scene->getComponent<Transform>(entity).modelMatrix;
            for (int i = 0; i < 16; i++){
                uint32_t bits;
                std::memcpy(&bits, static_cast<const float*>(matrix) + i, sizeof(bits));
                mix(bits);
            }
        }
        return hash;
    }

    std::shared_ptr<const WaterShore::Ground> getWaterGround(Scene* scene, const std::vector<Entity>& entities){
        auto ground = std::make_shared<WaterShore::Ground>();
        for (Entity entity : entities){
            const Matrix4& world = scene->getComponent<Transform>(entity).modelMatrix;
            TerrainComponent* terrain = scene->findComponent<TerrainComponent>(entity);
            if (!terrain){
                PhysicsSystem::getMeshTriangles(scene, entity, world, ground->triangles);
                continue;
            }

            TextureData& data = terrain->heightMap.getData();
            const int bytes = TextureData::getBytesPerChannel(data.getColorFormat());
            const unsigned char* texels = static_cast<const unsigned char*>(data.getData());
            WaterShore::HeightField field;
            field.width = data.getWidth();
            field.depth = data.getHeight();
            field.stride = data.getChannels() * bytes;
            field.wide = bytes >= 2;
            field.texels.assign(texels, texels + (size_t)field.width * field.depth * field.stride);
            field.level = world[3][1];
            field.height = terrain->maxHeight * world[1][1];

            const Matrix4 local = Matrix4::scaleMatrix(Vector3(1.0f / terrain->terrainSize)) * world.inverse();
            field.across = Vector3(local[0][0], local[2][0], local[1][0] * field.level + local[3][0] + 0.5f);
            field.along = Vector3(local[0][2], local[2][2], local[1][2] * field.level + local[3][2] + 0.5f);
            ground->fields.push_back(std::move(field));
        }
        return ground;
    }
}

void RenderSystem::updateWaterShores(double dt, const Transform& cameraTransform){
    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++){
        WaterComponent& water = waters->getComponentFromIndex(i);
        Transform* transform = scene->findComponent<Transform>(waters->getEntity(i));
        if (water.surfHeight <= 0.0f || !transform){
            if (water.shore){
                water.shore.reset();
                water.shoreTexture.destroyTexture();
            }
            continue;
        }

        // a copied water makes its own
        if (!water.shore || water.shore.use_count() > 1){
            water.shore = std::make_shared<WaterShore>();
            water.groundSignature = 0;
        }
        const bool first = !water.shore->hasGround();
        water.groundTime -= (float)dt;
        if (first || water.groundTime <= 0.0f){
            water.groundTime = 0.25f;
            const std::vector<Entity> entities = findWaterGround(scene, water.groundMask);
            const uint64_t signature = getWaterGroundSignature(scene, entities);
            if (signature != water.groundSignature){
                water.groundSignature = signature;
                water.shore->setGround(getWaterGround(scene, entities));
            }
        }

        const Vector2 eye(cameraTransform.worldPosition.x, cameraTransform.worldPosition.z);
        const float level = transform->worldPosition.y;
        const float room = 3.0f * getSurfTimes(water).x;
        if (first && water.shore->hasGround()){
            // the scene starts with its surf
            water.shore->finish(eye, level, room);
        }else{
            water.shore->update(eye, level, room);
        }
    }
}

void RenderSystem::updateShoreTexture(WaterComponent& water){
    if (!water.shore || !water.loaded || !water.shore->isReady())
        return;

    const bool created = water.shoreTexture.isCreated();
    if (!created && !water.shoreTexture.createDynamicTextureArray("water|shore", WaterShore::SIZE, WaterShore::SIZE, WaterShore::LEVELS, 1,
            TextureFilter::LINEAR, TextureWrap::CLAMP_TO_EDGE))
        return;
    if (water.shore->takeUpload() || !created){
        const std::vector<uint16_t>& texels = water.shore->getTexels();
        water.shoreTexture.updateTexture(texels.data(), texels.size() * sizeof(uint16_t));
    }
}

bool RenderSystem::drawWater(Entity entity, WaterComponent& water, Transform& transform, CameraComponent& camera, Transform& camTransform, PipelineType pipType, bool mainCamera){
    flushSpriteBatch();
    if (!water.loaded || water.needReload || water.indexCount == 0)
        return false;

    if (!isInsideCamera(camera, water.worldAABB))
        return false;

    ObjectRender& render = water.render;
    ShaderData& shaderData = water.shaderRender.get()->shaderData;

    if (water.needUpdateTexture || water.normalTexture.isFramebufferOutdated() || water.foamTexture.isFramebufferOutdated() || ShaderTextures::isFramebufferOutdated(water.shaderTextures)){
        water.needUpdateTexture = !updateTextures(water.normalTexture, TextureShaderType::WATERNORMAL, water.defaultNormalMap.get(), water.shaderTextures, shaderData, render, true) ||
            (!water.foamTexture.empty() && !updateTextures(water.foamTexture, TextureShaderType::WATERFOAM, &emptyWhite, water.shaderTextures, shaderData, render, true));

        if (water.needUpdateTexture && !keepsTexture(render, currentTarget))
            return false;
    }

    if (!render.beginDraw(pipType)){
        water.needReload = true;
        return false;
    }

    // textures owned elsewhere can be recreated any frame, so they are bound on every draw
    TextureRender* skyTexture = &emptyCubeWhite;
    TextureRender* irradiance = &emptyCubeBlack;
    Vector4 envColor;
    bool iblAmbient = false;
    auto skys = scene->getComponentArray<SkyComponent>();
    if (skys->size() > 0){
        SkyComponent& sky = skys->getComponentFromIndex(0);
        if (isSkyCaptured(sky)){
            // as the shader draws it
            if (skyCaptureFramebuffer.isCreated()){
                skyTexture = &skyCaptureFramebuffer.getColorTexture();
            }
        }else if (sky.loaded){
            TextureRender* texture = sky.texture.getRender(&emptyCubeWhite);
            if (texture && texture->isCreated()){
                skyTexture = texture;
            }else if (keepsTexture(render, currentTarget)){
                // the one the sky still shows
                skyTexture = NULL;
            }
        }
        if (hasIBL && sky.irradianceMap){
            irradiance = sky.irradianceMap.get();
            iblAmbient = true;
        }
        envColor = getSkyEnvironment(sky);
    }else{
        // no sky, reflects the background color
        Vector4 background = scene->getBackgroundColor();
        Vector3 linColor = Color::sRGBToLinear(Vector3(background.x, background.y, background.z));
        envColor = Vector4(linColor.x, linColor.y, linColor.z, 0.0f);
    }
    if (skyTexture){
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::SKYCUBE), ShaderStageType::FRAGMENT, skyTexture);
    }
    render.addTexture(shaderData.getTextureIndex(TextureShaderType::IRRADIANCEMAP), ShaderStageType::FRAGMENT, irradiance);
    loadSpotMaskTexture(shaderData, render);
    if (water.shaderProperties & (1u << 3)){ // 'Shw'
        loadShadowTextures(shaderData, render, true, true);
    }

    render.addTexture(shaderData.getTextureIndex(TextureShaderType::DEPTHTEXTURE), ShaderStageType::FRAGMENT, currentSceneDepthTexture ? currentSceneDepthTexture : &emptyWhite);

    if (water.planarReflection){
        TextureRender* reflection = &emptyBlack;
        CameraComponent* refCam = scene->findComponent<CameraComponent>(getMirrorCamera(entity));
        if (refCam && refCam->framebuffer && refCam->framebuffer->isCreated()){
            reflection = &refCam->framebuffer->getRender().getColorTexture();
        }
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATERREFLECTION), ShaderStageType::FRAGMENT, reflection);
    }

    if (water.shaderProperties & (1u << 4)){ // 'Rfr'
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATERREFRACTION), ShaderStageType::FRAGMENT, currentSceneCopy ? currentSceneCopy : &emptyBlack);
    }

    render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATEREXCLUSION), ShaderStageType::FRAGMENT,
            (waterExclusionMapLayers > 0) ? &waterExclusionMaps : &emptyArrayWhite);
    const auto map = wakeMaps.find(entity);
    WakeCompute* gpu = map == wakeMaps.end() ? nullptr : map->second.get();
    TextureRender* wakeTexture = gpu ? &gpu->maps[gpu->current] : &water.wakeTexture;
    const bool wake = water.wakeActive && wakeTexture->isCreated();
    render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATERWAKE), ShaderStageType::FRAGMENT, wake ? wakeTexture : &emptyBlack);

    const bool ocean = water.shaderProperties & (1u << 5); // 'Oce'
    if (ocean){
        if (!water.spectrum || !water.spectrumTexture.isCreated())
            return false;
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATEROFFSETS), ShaderStageType::VERTEX, &water.spectrumTexture);
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATERSLOPES), ShaderStageType::FRAGMENT, &water.spectrumTexture);
    }
    const bool surf = water.shaderProperties & (1u << 6); // 'Srf'
    const bool shore = surf && water.shore && water.shore->isReady() && water.shoreTexture.isCreated();
    if (surf){
        TextureRender* shoreTexture = shore ? &water.shoreTexture : &emptyArrayWhite;
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATERBEACH), ShaderStageType::VERTEX, shoreTexture);
        render.addTexture(shaderData.getTextureIndex(TextureShaderType::WATERSHORE), ShaderStageType::FRAGMENT, shoreTexture);
    }

    WaterWave waves[WATER_WAVE_COUNT];
    getWaterWaves(water, waves);

    vs_water_t vsParams;
    vsParams.modelMatrix = transform.modelMatrix;
    vsParams.viewProjectionMatrix = camera.viewProjectionMatrix;
    if (snapsTransforms(camera)){
        vsParams.viewProjectionMatrix = vsParams.viewProjectionMatrix * Matrix4::translateMatrix(getSnapOffset(entity, transform, camera));
    }
    if (isRenderingFlipped(camera)){
        vsParams.viewProjectionMatrix = Matrix4::scaleMatrix(Vector3(1, -1, 1)) * vsParams.viewProjectionMatrix;
    }
    const float steepness = getWaterSteepness(water, waves);
    fs_water_t fsParams;
    for (int i = 0; i < WATER_WAVE_COUNT; i++){
        const Vector2 waveNumber = waves[i].direction * (WATER_TWO_PI / waves[i].wavelength);
        fsParams.waves[i] = Vector4(waveNumber.x, waveNumber.y, waves[i].amplitude, water.wavePhase[i]);
        vsParams.waves[i] = fsParams.waves[i];
        vsParams.waves[i].z *= waves[i].lift;
    }
    if (ocean){
        const float texels = (float)water.spectrum->getSettings().resolution;
        for (int i = 0; i < WaterSpectrum::TILES; i++){
            const WaterSpectrum::Tile& tile = water.spectrum->getTile(i);
            fsParams.waves[i] = Vector4(tile.axis.x / tile.size, tile.axis.y / tile.size, tile.size / texels, 0.5f / texels);
            vsParams.waves[i] = fsParams.waves[i];
        }
        fsParams.waves[3] = Vector4(water.spectrum->getFoamLimit(), 1.0f / std::max(water.spectrum->getSlope(), 1.0e-6f), 0.0f, 0.0f);
    }
    vsParams.params = Vector4(steepness, water.cellSize, 0.0f, 0.0f);
    vsParams.pixelSnap = pixelSnap;
    vsParams.rings = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
    vsParams.ringSize = Vector4(0.0f, 0.0f, 0.0f, 0.0f);
    WaterGrid::View ringView;
    if (water.gridRings > 0){
        ringView = WaterGrid::getView(water, transform.modelMatrix, camera, camTransform.worldPosition);
        vsParams.modelMatrix = ringView.modelMatrix;
        vsParams.rings = Vector4(ringView.eye.x, ringView.eye.y, ringView.cellSize, ringView.change);
        vsParams.ringSize = Vector4(ringView.halfSize.x, ringView.halfSize.y, (float)water.gridCells, 0.0f);
    }
    fsParams.viewProjection = camera.viewProjectionMatrix;
    fsParams.invViewProjection = camera.viewProjectionMatrix.inverse();
    fsParams.reflectionViewProjection = water.reflectionViewProjection;
    fsParams.shallowColor = Vector4(water.shallowColor.x, water.shallowColor.y, water.shallowColor.z, water.depthFade);
    fsParams.deepColor = Vector4(water.deepColor.x, water.deepColor.y, water.deepColor.z, currentSceneDepthTexture ? 1.0f : 0.0f);
    fsParams.foamColor = Vector4(water.foamColor.x, water.foamColor.y, water.foamColor.z, water.shoreFoam);
    fsParams.ripples = Vector4(1.0f / std::max(water.normalScale, 0.01f), water.normalStrength, water.waveHeight, std::clamp(water.crestFoam, 0.0f, 1.0f));
    fsParams.rippleOffsets = Vector4(water.rippleOffset[0].x, water.rippleOffset[0].y, water.rippleOffset[1].x, water.rippleOffset[1].y);
    fsParams.surface = Vector4(water.reflectivity, water.specularIntensity, std::clamp(water.roughness, 0.0f, 1.0f), water.reflectionDistortion);
    fsParams.envColor = envColor;
    fsParams.eyePos = Vector4(camTransform.worldPosition.x, camTransform.worldPosition.y, camTransform.worldPosition.z, water.time);
    // the planar reflection is rendered for the main camera, other views reflect the sky,
    // and a pass that faded its scene for an eye inside the water fades the surface too
    fsParams.flags = Vector4(hasLights ? 1.0f : 0.0f, iblAmbient ? 1.0f : 0.0f, (mainCamera && water.planarReflection) ? 1.0f : 0.0f,
            (currentSceneCopy && &water == currentUnderwater) ? 1.0f : 0.0f);
    // only a pass that copied its scene refracts, the others blend over it
    fsParams.refraction = Vector4(water.refractionDistortion, (water.refraction && currentSceneCopy) ? 1.0f : 0.0f, 0.0f, 0.0f);
    fsParams.refractionRect = currentSceneCopyRect;
    fsParams.caustics = Vector4(std::max(water.caustics, 0.0f), 1.0f / std::max(water.causticsScale, 0.01f), 1.0f / std::max(water.foamScale, 0.01f), 0.0f);
    fsParams.waveScale = Vector4(std::max(water.waveLength, 0.01f), waves[0].direction.x, waves[0].direction.y, water.crestTravel);
    fsParams.waveParams = Vector4(steepness, transform.modelMatrix[3][1], 0.0f, 0.0f);
    setWaterExclusionParams(water, camTransform.worldPosition, fsParams);
    if (wake){
        const float texel = water.wakeTexelSize;
        fsParams.wakeArea = Vector4((float)water.wakeOrigin[0] * texel, (float)water.wakeOrigin[1] * texel, 1.0f / ((float)WATER_WAKE_MAP_SIZE * texel), 1.0f);
        // a full wave is 0.4 high, its slope taken over two texels
        fsParams.wakeParams = Vector4(0.4f / (2.0f * texel), 1.0f / (float)WATER_WAKE_MAP_SIZE, gpu ? 1.0f : 0.0f, 0.0f);
    }

    if (surf){
        static_assert(WaterShore::LEVELS == 3, "the shaders have an area for each map");
        fsParams.surf = Vector4(water.surfHeight, getSurfPeriod(water), water.surfTime, (float)water.surfWave);
        fsParams.surfTimes = getSurfTimes(water);
        for (int i = 0; i < WaterShore::LEVELS; i++){
            const Vector2 corner = shore ? water.shore->getCorner(i) : Vector2(0.0f, 0.0f);
            fsParams.shoreAreas[i] = Vector4(corner.x, corner.y, shore ? 1.0f / (WaterShore::getTexel(i) * (float)WaterShore::SIZE) : 0.0f, 0.0f);
            vsParams.shoreAreas[i] = fsParams.shoreAreas[i];
        }
        vsParams.surf = fsParams.surf;
        vsParams.surfTimes = fsParams.surfTimes;
        vsParams.surfWay = Vector4(waves[0].direction.x, waves[0].direction.y, water.waveHeight, 0.0f);
    }

    // only the surf variant has its uniforms, which end the blocks
    render.applyUniformBlock(water.slotVSParams, surf ? sizeof(vs_water_t) : offsetof(vs_water_t, surf), &vsParams);
    render.applyUniformBlock(water.slotFSParams, surf ? sizeof(fs_water_t) : offsetof(fs_water_t, surf), &fsParams);
    render.applyUniformBlock(water.slotFSLighting, sizeof(fs_lighting_t), &fs_lighting);
    if (water.slotFSFog != -1){
        render.applyUniformBlock(water.slotFSFog, sizeof(fs_fog_t), &fs_fog);
        if (water.slotFSVolume >= 0){
            render.applyUniformBlock(water.slotFSVolume, sizeof(fs_volume), &fs_volume);
        }
    }
    render.applyUniformBlock(water.slotFSShadows, sizeof(fs_shadows_t), &fs_shadows);
    writeParameters(water, scene);
    applyParameters(render, water.paramsVS, effectView, passResolution);
    applyParameters(render, water.paramsFS, effectView, passResolution);

    if (water.gridRings == 0){
        render.draw(0, water.indexCount, 1);
        return true;
    }

    // runs of blocks in view
    const float height = getWaterReach(water);
    unsigned int first = 0;
    unsigned int count = 0;
    for (const WaterGridBlock& block : water.gridBlocks){
        AABB area = WaterGrid::getBlockArea(water, ringView, block);
        if (area.isNull())
            continue;
        const float level = transform.modelMatrix[3][1];
        area.setExtents(area.getMinimum().x - height, level - height, area.getMinimum().z - height,
            area.getMaximum().x + height, level + height, area.getMaximum().z + height);
        if (!isInsideCamera(camera, area))
            continue;

        if (count > 0 && first + count != block.first){
            render.draw(first, count, 1);
            count = 0;
        }
        if (count == 0)
            first = block.first;
        count += block.count;
    }
    if (count > 0)
        render.draw(first, count, 1);

    return true;
}

void RenderSystem::destroyWater(Entity entity, WaterComponent& water){
    if (!water.needReload){
        //Destroy shader
        if (water.shaderRender){
            water.shaderRender.reset();
            ShaderPool::remove(water.colorShaderType, water.shaderProperties, water.customShaderId);
        }
        if (water.underwaterShader){
            water.underwaterShader.reset();
            ShaderPool::remove(ShaderType::UNDERWATER, 0, water.customUnderwaterShaderId);
        }

        //Destroy texture
        water.normalTexture.destroy();
        water.foamTexture.destroy();
        ShaderTextures::destroy(water.shaderTextures);

        // the pool keeps the built-in ripples while another water still uses them
        if (water.defaultNormalMap){
            water.defaultNormalMap.reset();
            TexturePool::remove("water|normal|default");
        }
    }

    releaseWakeMap(entity);
    destroyWaterWake(water);
    water.spectrumTexture.destroyTexture();
    water.shoreTexture.destroyTexture();

    //Destroy render
    water.render.destroy();
    if (water.underwaterLoaded){
        water.underwaterRender.destroy();
        water.underwaterLoaded = false;
    }

    //Destroy buffers
    if (!water.needReload){
        water.buffer.clearAll();
        water.indices.clearAll();
        water.indexCount = 0;
        water.gridBlocks.clear();
        water.gridRings = 0;
    }
    water.buffer.getRender()->destroyBuffer();
    water.indices.getRender()->destroyBuffer();

    //Shaders uniforms
    water.slotVSParams = -1;
    water.slotFSParams = -1;
    water.slotFSLighting = -1;
    water.slotFSFog = -1;
    water.slotFSShadows = -1;
    water.paramsVS.clear();
    water.paramsFS.clear();
    water.slotUnderwaterParams = -1;
    water.underwaterParamsVS.clear();
    water.underwaterParamsFS.clear();

    if (water.loadCalled){
        SystemRender::addQueueCommand(&changeWaterDestroy, new check_load_t{scene, entity});
    }
}

// A box across a water surface from the eye, and within its area, is covered by the water
bool RenderSystem::isBehindWater(const std::vector<WaterRenderData>& waters, const AABB& box){
    if (box.isNull() || !box.isFinite())
        return false;

    for (const WaterRenderData& waterData : waters){
        const AABB& area = waterData.water->worldAABB;
        if (box.getMaximum().x < area.getMinimum().x || box.getMinimum().x > area.getMaximum().x ||
                box.getMaximum().z < area.getMinimum().z || box.getMinimum().z > area.getMaximum().z)
            continue;

        // the surface this pass draws under the box center
        const Vector3 center = box.getCenter();
        const float surface = waterData.transform->worldPosition.y + getWaterSurfaceOffset(*waterData.water, center.x, center.z).y;
        if (waterData.eyeAbove ? (box.getMaximum().y < surface) : (box.getMinimum().y > surface))
            return true;
    }

    return false;
}

// the water with the eye below its surface and within its area, if it shows the view from inside
WaterComponent* RenderSystem::findUnderwater(const Vector3& eye, uint32_t cullMask){
    // a dry volume, like a cabin below the waterline, keeps the view clear
    auto exclusions = scene->getComponentArray<WaterExclusionComponent>();
    for (int i = 0; i < exclusions->size(); i++){
        Transform* transform = scene->findComponent<Transform>(exclusions->getEntity(i));
        if (transform && transform->visibleInHierarchy && isInsideWaterExclusion(exclusions->getComponentFromIndex(i), *transform, eye))
            return NULL;
    }

    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++){
        WaterComponent& water = waters->getComponentFromIndex(i);
        Transform* transform = scene->findComponent<Transform>(waters->getEntity(i));
        if (!water.underwater || !water.loaded || water.needReload || !transform || !transform->visibleInHierarchy || !(transform->layersInHierarchy & cullMask))
            continue;

        const AABB& area = water.worldAABB;
        if (eye.x < area.getMinimum().x || eye.x > area.getMaximum().x ||
                eye.z < area.getMinimum().z || eye.z > area.getMaximum().z)
            continue;

        if (eye.y < transform->worldPosition.y + getWaterSurfaceOffset(water, eye.x, eye.z).y)
            return &water;
    }

    return NULL;
}

// hulls follow the meshes they are built from, and their maps share one texture array
void RenderSystem::updateWaterExclusions(){
    auto exclusions = scene->getComponentArray<WaterExclusionComponent>();
    int layers = 0;
    for (int i = 0; i < exclusions->size(); i++){
        WaterExclusionComponent& exclusion = exclusions->getComponentFromIndex(i);
        Entity entity = exclusions->getEntity(i);

        AABB bounds;
        int layer = -1;
        if (exclusion.shape == WaterExclusionShape::HULL){
            const uint64_t signature = PhysicsSystem::getMeshSignature(scene, entity);
            if (signature != exclusion.hullSignature){
                exclusion.hullSignature = signature;
                exclusion.hullBounds.setNull();
                if (PhysicsSystem::getMeshConvexHull(scene, entity, exclusion.hullPlanes, exclusion.hullPoints)){
                    for (const Vector3& point : exclusion.hullPoints){
                        exclusion.hullBounds.merge(point);
                    }
                    buildWaterExclusionMap(exclusion);
                }else{
                    exclusion.hullMap.clear();
                }
                needUpdateWaterExclusionMaps = true;
            }
            if (!exclusion.hullMap.empty()){
                bounds = exclusion.hullBounds;
                layer = layers++;
            }
        }else{
            const Vector3 half(std::abs(exclusion.size.x) * 0.5f, std::abs(exclusion.size.y) * 0.5f, std::abs(exclusion.size.z) * 0.5f);
            bounds = AABB(exclusion.center - half, exclusion.center + half);
        }
        if (exclusion.hullLayer != layer){
            exclusion.hullLayer = layer;
            needUpdateWaterExclusionMaps = true;
        }

        // sized or scaled to nothing it keeps nothing out, and has no inverse to test with
        Transform* transform = scene->findComponent<Transform>(entity);
        const Vector3 scale = transform ? transform->worldScale : Vector3::ZERO;
        exclusion.aabb = (bounds.volume() * scale.x * scale.y * scale.z != 0.0f) ? bounds : AABB();
        exclusion.worldAABB = exclusion.aabb.isNull() ? AABB() : transform->modelMatrix * exclusion.aabb;
    }

    if (layers != waterExclusionMapLayers){
        needUpdateWaterExclusionMaps = true;
    }
    if (!needUpdateWaterExclusionMaps || !Engine::isViewLoaded())
        return;
    needUpdateWaterExclusionMaps = false;

    if (waterExclusionMapLayers > 0){
        waterExclusionMaps.destroyTexture();
        waterExclusionMapLayers = 0;
    }
    if (layers == 0)
        return;

    std::vector<void*> data(layers);
    std::vector<size_t> sizes(layers);
    for (int i = 0; i < exclusions->size(); i++){
        WaterExclusionComponent& exclusion = exclusions->getComponentFromIndex(i);
        if (exclusion.hullLayer >= 0){
            data[exclusion.hullLayer] = exclusion.hullMap.data();
            sizes[exclusion.hullLayer] = exclusion.hullMap.size();
        }
    }

    if (waterExclusionMaps.createTexture("water|exclusion|maps", WATER_EXCLUSION_MAP_SIZE, WATER_EXCLUSION_MAP_SIZE,
            ColorFormat::RGBA, TextureType::TEXTURE_ARRAY, layers, data.data(), sizes.data(),
            TextureFilter::LINEAR, TextureFilter::LINEAR, TextureWrap::CLAMP_TO_EDGE, TextureWrap::CLAMP_TO_EDGE)){
        waterExclusionMapLayers = layers;
    }else{
        waterExclusionMaps.destroyTexture();
    }
}

// the volumes over the water nearest to the eye
void RenderSystem::setWaterExclusionParams(const WaterComponent& water, const Vector3& eye, fs_water_t& params){
    std::vector<std::pair<float, int>> nearest;
    auto exclusions = scene->getComponentArray<WaterExclusionComponent>();
    for (int i = 0; i < exclusions->size(); i++){
        const WaterExclusionComponent& exclusion = exclusions->getComponentFromIndex(i);
        if (!exclusion.worldAABB.intersects(water.worldAABB))
            continue;
        // a hidden exclusion cuts no hole
        Transform* exclusionTransform = scene->findComponent<Transform>(exclusions->getEntity(i));
        if (!exclusionTransform || !exclusionTransform->visibleInHierarchy)
            continue;
        // a hull waits for its map in the texture
        if (exclusion.shape == WaterExclusionShape::HULL && exclusion.hullLayer >= waterExclusionMapLayers)
            continue;

        nearest.push_back({exclusion.worldAABB.squaredDistance(eye), i});
    }
    std::sort(nearest.begin(), nearest.end());

    int count = 0;
    for (const auto& candidate : nearest){
        const WaterExclusionComponent& exclusion = exclusions->getComponentFromIndex(candidate.second);
        Transform* transform = scene->findComponent<Transform>(exclusions->getEntity(candidate.second));
        if (!transform)
            continue;

        const Matrix4 space = getWaterExclusionSpace(exclusion, transform->modelMatrix);
        for (int r = 0; r < 3; r++){
            params.exclusionRows[count * 3 + r] = space.row(r);
        }
        params.exclusionShapes[count] = Vector4((float)(int)exclusion.shape, (float)exclusion.hullLayer, 0.0f, 0.0f);
        if (++count == MAX_WATER_EXCLUSIONS)
            break;
    }
    params.exclusionCount = Vector4((float)count, 0.0f, 0.0f, 0.0f);
}

// Moving exclusions leave foam where it forms and waves spreading from where their bow
// passed, both in a map of each water around the camera
void RenderSystem::updateWaterWakes(double dt, const CameraComponent& camera, const Transform& cameraTransform){
    const bool running = !animationPaused && dt > 0.0;
    const float step = (float)dt;
    auto waters = scene->getComponentArray<WaterComponent>();
    auto exclusions = scene->getComponentArray<WaterExclusionComponent>();

    for (int i = 0; i < exclusions->size(); i++){
        WaterExclusionComponent& exclusion = exclusions->getComponentFromIndex(i);
        Transform* transform = scene->findComponent<Transform>(exclusions->getEntity(i));
        exclusion.wakeWater = NULL_ENTITY;
        // hidden counts as off, so it leaves no trail when shown elsewhere
        if ((exclusion.wakeFoam <= 0.0f && exclusion.wakeWaves <= 0.0f) || !transform || !transform->visibleInHierarchy || exclusion.aabb.isNull()){
            resetWaterWake(exclusion);
            continue;
        }

        const Vector3 center = transform->modelMatrix * exclusion.aabb.getCenter();
        if (!running || !exclusion.wakeTracked){
            exclusion.wakeLastPosition = center;
            exclusion.wakeTracked = true;
            continue;
        }

        const Vector2 move(center.x - exclusion.wakeLastPosition.x, center.z - exclusion.wakeLastPosition.z);
        exclusion.wakeLastPosition = center;
        // a teleport would draw a wake across the water
        if (move.length() > std::max(5.0f, exclusion.wakeVelocity.length() * step * 4.0f + 1.0f)){
            resetWaterWake(exclusion);
            continue;
        }
        exclusion.wakeVelocity += (move / step - exclusion.wakeVelocity) * (1.0f - std::exp(-step / 0.15f));
        exclusion.wakeTime += step;

        // inside the area of a water, with its surface between the bottom and top of the volume
        for (int w = 0; w < waters->size(); w++){
            const WaterComponent& water = waters->getComponentFromIndex(w);
            Transform* waterTransform = scene->findComponent<Transform>(waters->getEntity(w));
            if (!water.loaded || !waterTransform || !waterTransform->visibleInHierarchy)
                continue;
            const AABB& area = water.worldAABB;
            if (center.x < area.getMinimum().x || center.x > area.getMaximum().x ||
                    center.z < area.getMinimum().z || center.z > area.getMaximum().z)
                continue;
            const float surface = waterTransform->worldPosition.y + getWaterSurfaceOffset(water, center.x, center.z).y;
            if (surface < exclusion.worldAABB.getMinimum().y || surface > exclusion.worldAABB.getMaximum().y)
                continue;
            exclusion.wakeWater = waters->getEntity(w);
            break;
        }

        const float speed = exclusion.wakeVelocity.length();
        if (exclusion.wakeWater != NULL_ENTITY && speed > 0.05f){
            const Vector2 direction = exclusion.wakeVelocity / speed;
            float halfLength;
            float halfWidth;
            getWakeFootprint(exclusion, *transform, direction, halfLength, halfWidth);
            const Vector2 bow = Vector2(center.x, center.z) + direction * halfLength;
            if (exclusion.wakeHistory.empty() || (bow - exclusion.wakeHistory.back().position).length() >= std::max(0.25f, halfLength * 0.1f)){
                exclusion.wakeHistory.push_back({bow, direction, speed, exclusion.wakeTime, exclusion.wakeWater});
            }
        }else{
            exclusion.wakeSternValid = false;
            if (!exclusion.wakeHistory.empty()) exclusion.wakeHistory.back().last = true;
        }
        size_t expired = 0;
        while (exclusion.wakeHistory.size() - expired > 256 || (expired < exclusion.wakeHistory.size() && exclusion.wakeTime - exclusion.wakeHistory[expired].time > 60.0f)){
            expired++;
        }
        exclusion.wakeHistory.erase(exclusion.wakeHistory.begin(), exclusion.wakeHistory.begin() + expired);
    }

    // with nothing to stamp, an empty map stays empty
    bool stamps = false;
    for (int i = 0; i < exclusions->size() && !stamps; i++){
        stamps = !exclusions->getComponentFromIndex(i).wakeHistory.empty();
    }

    for (int w = 0; w < waters->size(); w++){
        WaterComponent& water = waters->getComponentFromIndex(w);
        const Entity waterEntity = waters->getEntity(w);
        bool crossed = false;
        for (int i = 0; i < exclusions->size() && !crossed; i++){
            crossed = exclusions->getComponentFromIndex(i).wakeWater == waterEntity;
        }
        if (!water.wakeActive && (!crossed || !stamps))
            continue;
        if (!water.loaded || !Engine::isViewLoaded()){
            releaseWakeMap(waterEntity);
            destroyWaterWake(water);
            continue;
        }

        const int size = WATER_WAKE_MAP_SIZE;
        const size_t count = (size_t)size * size;
        const float texel = std::max(water.wakeArea, 1.0f) / (float)size;
        // around what the camera looks at, never far from the eye
        const Vector3& eye = cameraTransform.worldPosition;
        Vector2 focus(camera.worldTarget.x - eye.x, camera.worldTarget.z - eye.z);
        const float reach = 0.35f * (float)size * texel;
        if (focus.length() > reach){
            focus = focus.normalized() * reach;
        }
        const int originX = (int)std::floor((eye.x + focus.x) / texel) - size / 2;
        const int originZ = (int)std::floor((eye.z + focus.y) / texel) - size / 2;
        bool upload = running;
        WakeCompute* gpu = nullptr;
        const bool compute = prepareWakeCompute();
        if (compute){
            auto map = wakeMaps.find(waterEntity);
            if (map != wakeMaps.end() && water.wakeTexelSize == texel){
                gpu = map->second.get();
            }else if (map != wakeMaps.end() || water.wakeTexture.isCreated()){
                releaseWakeMap(waterEntity);
                destroyWaterWake(water);
            }
            if (originX != water.wakeOrigin[0] || originZ != water.wakeOrigin[1]) upload = true;
            water.wakeOrigin[0] = originX;
            water.wakeOrigin[1] = originZ;
        }else{
            if (water.wakeFoam.size() != count || water.wakeTexelSize != texel){
                water.wakeFoam.assign(count, 0.0f);
                water.wakeWaves.assign(count, 0.0f);
                water.wakeTexels.assign(count * 4, 0);
                water.wakeTexelSize = texel;
                water.wakeEmpty = false;
                upload = true;
            }
            if (!water.wakeTexture.isCreated()){
                if (!water.wakeTexture.createDynamicTexture("water|wake", size, size, ColorFormat::RGBA, TextureFilter::LINEAR, TextureWrap::REPEAT))
                    continue;
                water.wakeEmpty = false;
                upload = true;
            }
            if (water.wakeEmpty && !stamps){
                water.wakeActive = crossed;
                continue;
            }

            if (originX != water.wakeOrigin[0] || originZ != water.wakeOrigin[1]){
                moveWakeMap(water, originX, originZ);
                upload = true;
            }

        }
        if (!upload)
            continue;

        if (running){
            const float fade = std::max(water.wakeFade, 0.1f);
            // an eighth is left after the fade time, which shows as scattered foam
            const float decay = std::exp(-2.0f * step / fade);
            std::vector<WakeStamp> firstStamps;
            std::vector<WakeStamp>* pending = nullptr;
            if (compute){
                if (gpu) gpu->advance(decay, originX, originZ);
                pending = gpu ? &gpu->stamps : &firstStamps;
            }else{
                for (float& value : water.wakeFoam){
                    value = (value > 0.002f) ? value * decay : 0.0f;
                }
                std::fill(water.wakeWaves.begin(), water.wakeWaves.end(), 0.0f);
            }

            WakeGrid foam{water.wakeFoam.data(), size, originX, originZ, texel, pending};
            WakeGrid waves{water.wakeWaves.data(), size, originX, originZ, texel, pending};
            for (int i = 0; i < exclusions->size(); i++){
                WaterExclusionComponent& exclusion = exclusions->getComponentFromIndex(i);
                Transform* transform = scene->findComponent<Transform>(exclusions->getEntity(i));
                // one that left the water still spreads the waves it made there
                if (transform && !exclusion.wakeHistory.empty()){
                    stampWaterWake(foam, waves, exclusion, *transform, waterEntity, exclusion.wakeWater == waterEntity, fade, step);
                }
            }
            // A stationary hull can retain history long after its last visible crest.
            if (compute && !gpu && !firstStamps.empty()){
                auto& map = wakeMaps[waterEntity];
                map = std::make_shared<WakeCompute>();
                gpu = map.get();
                gpu->stamps = std::move(firstStamps);
                water.wakeTexelSize = texel;
            }
        }

        if (compute && !gpu) continue;

        if (gpu){
            // Bound remaining foam without reading the texture back to the CPU.
            float waves = 0.0f;
            for (const auto& stamp : gpu->stamps){
                float& bound = stamp.params.w > 0.5f ? waves : gpu->foamBound;
                bound = std::max(bound, std::max(stamp.params.y, stamp.params.z));
            }
            water.wakeActive = !running || (crossed && !gpu->stamps.empty()) || std::max(waves, gpu->foamBound) > 0.004f;
            if (!water.wakeActive){
                releaseWakeMap(waterEntity);
                water.wakeNeedUpload = false;
            }else{
                water.wakeNeedUpload = true;
            }
            continue;
        }
        float strongest = 0.0f;
        for (size_t t = 0; t < count; t++){
            strongest = std::max(strongest, std::max(water.wakeFoam[t], water.wakeWaves[t]));
            water.wakeTexels[t * 4] = toUnorm8(water.wakeFoam[t]);
            water.wakeTexels[t * 4 + 1] = toUnorm8(water.wakeWaves[t]);
        }
        // update() can run more than once per frame, uploaded in draw()
        water.wakeNeedUpload = true;
        water.wakeActive = strongest > 0.004f || crossed;
        water.wakeEmpty = strongest <= 0.0f;
    }
}

void RenderSystem::clearWaterWakes(){
    wakeMaps.clear();
    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++){
        destroyWaterWake(waters->getComponentFromIndex(i));
    }
    auto exclusions = scene->getComponentArray<WaterExclusionComponent>();
    for (int i = 0; i < exclusions->size(); i++){
        resetWaterWake(exclusions->getComponentFromIndex(i));
    }
}

// unloaded with the water in destroyWater
bool RenderSystem::loadUnderwater(WaterComponent& water){
    if (water.underwaterLoaded)
        return true;

    // the water's shader file, which may fill getUnderwaterColor
    const std::string& waterShader = water.shader.empty() ? scene->getDefaultCustomShader(ShaderType::WATER) : water.shader;
    water.customUnderwaterShaderId = ShaderPool::registerCustomShader(waterShader);
    water.underwaterShader = requestShader(ShaderType::UNDERWATER, 0, water.customUnderwaterShaderId);
    if (!water.underwaterShader->isCreated()){
        // a failed shader falls back to the built-in
        if (water.customUnderwaterShaderId != 0 && ShaderPool::isShaderBuildFailed(ShaderType::UNDERWATER, 0, water.customUnderwaterShaderId)){
            water.customUnderwaterShaderId = 0;
            water.underwaterShader = requestShader(ShaderType::UNDERWATER, 0);
        }
        // may still be building (async in the editor)
        if (!water.underwaterShader->isCreated())
            return false;
    }

    ShaderData& shaderData = water.underwaterShader.get()->shaderData;
    water.underwaterRender.beginLoad(PrimitiveType::TRIANGLES);
    water.underwaterRender.setShader(water.underwaterShader.get());
    water.slotUnderwaterParams = shaderData.getUniformBlockIndex(UniformBlockType::UNDERWATER_FS_PARAMS);
    water.underwaterParamsVS.resolve(shaderData, "u_vs_params", ShaderStageType::VERTEX);
    water.underwaterParamsFS.resolve(shaderData, "u_fs_params", ShaderStageType::FRAGMENT);
    const ShaderUniformValues* inherited = scene->getInheritedShaderUniforms(ShaderType::WATER, water.shader);
    water.underwaterParamsVS.writeObject(water.shaderUniforms, inherited);
    water.underwaterParamsFS.writeObject(water.shaderUniforms, inherited);
    if (!loadShaderTextures(water.shaderTextures, shaderData, water.underwaterRender))
        return false;
    if (!water.underwaterRender.endLoad(PIP_RTT_NODEPTH, false, true, CullingMode::BACK, WindingOrder::CCW))
        return false;

    reportFailedShader(waterShader, water.customUnderwaterShaderId);
    water.underwaterLoaded = true;
    return true;
}

void RenderSystem::drawUnderwater(WaterComponent& water, CameraComponent& camera, Transform& cameraTransform){
    ObjectRender& render = water.underwaterRender;
    if (!render.beginDraw(PIP_RTT_NODEPTH))
        return;

    // the body light of water.frag, with only the directional lights
    TextureRender* irradiance = &emptyCubeBlack;
    Vector3 skyColor(1.0f, 1.0f, 1.0f);
    Vector3 light(1.0f, 1.0f, 1.0f);
    if (hasLights){
        auto skys = scene->getComponentArray<SkyComponent>();
        if (hasIBL && skys->size() > 0 && skys->getComponentFromIndex(0).irradianceMap){
            SkyComponent& sky = skys->getComponentFromIndex(0);
            irradiance = sky.irradianceMap.get();
            const Vector4 environment = getSkyLighting(sky);
            skyColor = Vector3(environment.x, environment.y, environment.z);
            light = Vector3(0.0f, 0.0f, 0.0f);
        }else{
            light = scene->getGlobalIlluminationColorLinear() * scene->getGlobalIlluminationIntensity();
        }

        auto lights = scene->getComponentArray<LightComponent>();
        for (size_t i = 0; i < lights->size(); i++){
            const LightComponent& sceneLight = lights->getComponentFromIndex(i);
            if (sceneLight.type == LightType::DIRECTIONAL){
                const float fromAbove = std::max(-sceneLight.worldDirection.normalized().y, 0.0f);
                light += sceneLight.color * (sceneLight.intensity * fromAbove * 2.0f / WATER_TWO_PI);
            }
        }
    }

    fs_underwater_t params;
    params.invViewProjection = camera.viewProjectionMatrix.inverse();
    params.shallowColor = Vector4(water.shallowColor.x, water.shallowColor.y, water.shallowColor.z, water.depthFade);
    params.deepColor = Vector4(water.deepColor.x, water.deepColor.y, water.deepColor.z, currentSceneDepthTexture ? 1.0f : 0.0f);
    params.light = Vector4(light.x, light.y, light.z, 0.0f);
    params.envColor = Vector4(skyColor.x, skyColor.y, skyColor.z, 0.0f);
    params.eyePos = Vector4(cameraTransform.worldPosition.x, cameraTransform.worldPosition.y, cameraTransform.worldPosition.z, 0.0f);
    params.sceneRect = currentSceneCopyRect;

    ShaderData& shaderData = water.underwaterShader.get()->shaderData;
    if (ShaderTextures::isFramebufferOutdated(water.shaderTextures))
        loadShaderTextures(water.shaderTextures, shaderData, render);
    render.addTexture(shaderData.getTextureIndex(TextureShaderType::SCENECOLORTEXTURE), ShaderStageType::FRAGMENT, currentSceneCopy);
    render.addTexture(shaderData.getTextureIndex(TextureShaderType::DEPTHTEXTURE), ShaderStageType::FRAGMENT, currentSceneDepthTexture ? currentSceneDepthTexture : &emptyWhite);
    render.addTexture(shaderData.getTextureIndex(TextureShaderType::IRRADIANCEMAP), ShaderStageType::FRAGMENT, irradiance);
    render.applyUniformBlock(water.slotUnderwaterParams, sizeof(fs_underwater_t), &params);
    writeParameters(water, scene);
    applyParameters(render, water.underwaterParamsVS, effectView, passResolution);
    applyParameters(render, water.underwaterParamsFS, effectView, passResolution);
    render.draw(0, 3, 1);
}

void RenderSystem::destroyLight(LightComponent& light){
    // shadow maps live in the RenderSystem-owned atlases, so a light owns no GPU
    // resources of its own to release here
    light.shadowMapIndex = -1;
}

void RenderSystem::destroyCamera(CameraComponent& camera, bool entityDestroyed){
    if (camera.framebuffer){
        if (entityDestroyed){
            delete camera.framebuffer; // destroy framebuffer in destructor
        }else{
            camera.framebuffer->destroy();
        }
    }
}

// the pixels an image of this rect covers
static Rect getCoveredPixels(const Rect& rect){
    const float left = std::ceil(rect.getX() - 0.5f);
    const float bottom = std::ceil(rect.getY() - 0.5f);
    const float right = std::ceil(rect.getX() + rect.getWidth() - 0.5f);
    const float top = std::ceil(rect.getY() + rect.getHeight() - 0.5f);

    return Rect(left, bottom, right - left, top - bottom);
}

Rect RenderSystem::getScissorRect(UILayoutComponent& layout, const PatchBorder& border, Transform& transform, const Rect& passViewport){
    // the scissor is in the pass target pixels, so it follows the viewport the color pass
    // applied: offscreen targets start at (0,0), a swapchain keeps the letterbox offset
    float viewX = passViewport.getX();
    float viewY = passViewport.getY();
    float viewWidth = passViewport.getWidth();
    float viewHeight = passViewport.getHeight();

    if (viewWidth <= 0.0f || viewHeight <= 0.0f)
        return Rect(0, 0, 0, 0);

    float localLeft = border.left;
    float localTop = border.top;
    float localRight = (float) layout.width - border.right;
    float localBottom = (float) layout.height - border.bottom;

    if (localRight < localLeft)
        localRight = localLeft;
    if (localBottom < localTop)
        localBottom = localTop;

    Vector4 corners[4] = {
        transform.modelViewProjectionMatrix * Vector4(localLeft, localTop, 0.0f, 1.0f),
        transform.modelViewProjectionMatrix * Vector4(localRight, localTop, 0.0f, 1.0f),
        transform.modelViewProjectionMatrix * Vector4(localRight, localBottom, 0.0f, 1.0f),
        transform.modelViewProjectionMatrix * Vector4(localLeft, localBottom, 0.0f, 1.0f)
    };

    // a corner behind the eye has no screen position and a negative w mirrors the rect,
    // so the quad is clipped against w > 0 first
    const float EPSILON = 1e-5f;
    Vector4 visible[8];
    int visibleCount = 0;

    for (int i = 0; i < 4; i++){
        const Vector4& current = corners[i];
        const Vector4& next = corners[(i + 1) % 4];
        bool currentInFront = current.w > EPSILON;
        bool nextInFront = next.w > EPSILON;

        if (currentInFront)
            visible[visibleCount++] = current;

        if (currentInFront != nextInFront)
            visible[visibleCount++] = current + (next - current) * ((EPSILON - current.w) / (next.w - current.w));
    }

    if (visibleCount == 0)
        return Rect(0, 0, 0, 0);

    float minX = 0.0f;
    float minY = 0.0f;
    float maxX = 0.0f;
    float maxY = 0.0f;

    for (int i = 0; i < visibleCount; i++){
        float screenX = viewX + (((visible[i].x / visible[i].w) + 1.0f) * 0.5f * viewWidth);
        float screenY = viewY + (((visible[i].y / visible[i].w) + 1.0f) * 0.5f * viewHeight);

        if (i == 0){
            minX = maxX = screenX;
            minY = maxY = screenY;
        }else{
            minX = std::min(minX, screenX);
            minY = std::min(minY, screenY);
            maxX = std::max(maxX, screenX);
            maxY = std::max(maxY, screenY);
        }
    }

    Rect scissor(minX, minY, maxX - minX, maxY - minY);
    return scissor.fitOnRect(passViewport);
}

void RenderSystem::updateTransform(Transform& transform, Entity entity){
    // UI grows around its pivot, so its origin, the top-left corner, moves
    Vector3 origin = transform.position;
    UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(entity);
    if (layout && layout->pivot != Vector2(0, 0)){
        origin += getUIPivotShift(*layout, transform.rotation, transform.scale);
    }

    // most 2D objects only move, and the identity factors would not change the product
    if (transform.rotation == Quaternion() && transform.scale == Vector3(1, 1, 1)){
        transform.localMatrix = Matrix4::translateMatrix(origin);
    }else{
        Matrix4 translateMatrix = Matrix4::translateMatrix(origin);
        Matrix4 rotationMatrix = transform.rotation.getRotationMatrix();
        Matrix4 scaleMatrix = Matrix4::scaleMatrix(transform.scale);

        transform.localMatrix = translateMatrix * rotationMatrix * scaleMatrix;
    }

    Transform* transformParent = NULL;
    if (transform.parent != NULL_ENTITY){
        transformParent = scene->findComponent<Transform>(transform.parent);
    }

    if (transformParent){
        transform.modelMatrix = transformParent->modelMatrix * transform.localMatrix;

        transform.worldPosition = transformParent->modelMatrix * origin;
        transform.worldScale = transformParent->worldScale * transform.scale;
        transform.worldRotation = transformParent->worldRotation * transform.rotation;
    }else{
        transform.modelMatrix = transform.localMatrix;

        transform.worldPosition = origin;
        transform.worldScale = transform.scale;
        transform.worldRotation = transform.rotation;
    }

    if (hasLights){
        transform.normalMatrix = transform.modelMatrix.inverse().transpose();
    }
}

void RenderSystem::updateTransformChain(Entity entity){
    Entity chain[64];
    int count = 0;
    int dirty = -1;
    for (Entity current = entity; current != NULL_ENTITY && count < 64; ){
        Transform* transform = scene->findComponent<Transform>(current);
        if (!transform){
            break;
        }
        if (transform->needUpdate){
            dirty = count;
        }
        chain[count++] = current;
        current = transform->parent;
    }
    for (int i = dirty; i >= 0; i--){
        Transform& transform = scene->getComponent<Transform>(chain[i]);
        transform.needUpdate = true;
        updateTransform(transform, chain[i]);
    }
}

void RenderSystem::updateParentTransforms(Entity entity){
    // there, a parent moves only when the step is done
    if (Engine::isInFixedUpdate()){
        return;
    }
    if (Transform* transform = scene->findComponent<Transform>(entity)){
        updateTransformChain(transform->parent);
    }
}

void RenderSystem::updateBones2D(){
    auto bones = scene->getComponentArray<Bone2DComponent>();
    for (int i = 0; i < bones->size(); i++){
        Bone2DComponent& bone = bones->getComponentFromIndex(i);
        if (bone.hasRest){
            continue;
        }
        if (Transform* transform = scene->findComponent<Transform>(bones->getEntity(i))){
            bone.restPosition = transform->position;
            bone.restRotation = transform->rotation;
            bone.restScale = transform->scale;
            bone.hasRest = true;
        }
    }
}

void RenderSystem::updateSkins2D(){
    auto skins = scene->getComponentArray<Skin2DComponent>();
    for (int i = 0; i < skins->size(); i++){
        Skin2DComponent& skin2d = skins->getComponentFromIndex(i);
        if (!bones2DMoved && !skin2d.needUpdatePose && !skin2d.needUpdateSkin){
            continue;
        }
        Entity entity = skins->getEntity(i);
        SkinComponent* skin = scene->findComponent<SkinComponent>(entity);
        Transform* meshTransform = scene->findComponent<Transform>(entity);
        if (!skin || !meshTransform){
            continue;
        }

        Transform* skeleton = skin2d.skeleton != NULL_ENTITY ? scene->findComponent<Transform>(skin2d.skeleton) : NULL;
        if (skin2d.needUpdateSkin){
            // bones by name under the skeleton, itself included
            const std::string rootName = skeleton ? scene->getEntityName(skin2d.skeleton) : "";
            for (Skin2DBone& bone : skin2d.bones){
                bone.entity = NULL_ENTITY;
                if (skeleton && !bone.bone.empty()){
                    bone.entity = (bone.bone == rootName) ? skin2d.skeleton : scene->findEntity(bone.bone, skin2d.skeleton);
                }
            }
            skin2d.needUpdateSkin = false;
        }
        skin2d.needUpdatePose = false;

        const size_t numBones = std::min(skin2d.bones.size(), (size_t)(MAX_BONES - 1));
        // each bone carries its points by its move from the rest pose
        const Entity frame = skeleton ? MeshSystem::getSkin2DFrame(scene, skin2d.skeleton) : NULL_ENTITY;
        Transform* frameTransform = frame != NULL_ENTITY ? scene->findComponent<Transform>(frame) : NULL;
        const Matrix4 frameMatrix = frameTransform ? frameTransform->modelMatrix : Matrix4();
        // scaled to nothing, there is no frame to bend it in
        if (std::fabs(meshTransform->modelMatrix.determinant()) < 1e-12f || std::fabs(frameMatrix.determinant()) < 1e-12f){
            continue;
        }
        const Matrix4 toMesh = meshTransform->modelMatrix.inverse();
        const Matrix4 toFrame = frameMatrix.inverse() * meshTransform->modelMatrix;
        for (size_t b = 0; b <= numBones; b++){
            skin->bonesMatrix[b].identity();
            Transform* boneTransform = (skeleton && b < numBones) ? scene->findComponent<Transform>(skin2d.bones[b].entity) : NULL;
            if (!boneTransform){
                continue;
            }
            const Matrix4 rest = MeshSystem::getBone2DRestMatrix(scene, skin2d.bones[b].entity, frame);
            if (std::fabs(rest.determinant()) < 1e-12f){
                continue;
            }
            skin->bonesMatrix[b] = toMesh * boneTransform->modelMatrix * rest.inverse() * toFrame;
        }
        skin->needUpdateBones = true;
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)){
            mesh->needUpdateAABB = true;
        }
    }
    bones2DMoved = false;
}

namespace{
    const int IK2D_MAX_CHAIN = 16;

    Vector2 rotateAround(const Vector2& point, const Vector2& pivot, float angle){
        const float c = std::cos(angle);
        const float s = std::sin(angle);
        const Vector2 d = point - pivot;
        return Vector2(pivot.x + d.x * c - d.y * s, pivot.y + d.x * s + d.y * c);
    }

}

void RenderSystem::restoreIK(){
    // in reverse, so a bone two chains share gets its own pose,
    // unless something else moved it since
    for (auto pose = ikPoses.rbegin(); pose != ikPoses.rend(); ++pose){
        Transform* transform = scene->findComponent<Transform>(pose->bone);
        if (transform && transform->rotation == pose->solved){
            transform->rotation = pose->base;
            transform->needUpdate = true;
        }
    }
    ikPoses.clear();
}

void RenderSystem::clearIK(){
    ikPoses.clear();
}

// each frame starts from the pose under the IK, see restoreIK
void RenderSystem::updateIK2D(){
    auto iks = scene->getComponentArray<IK2DComponent>();
    for (int i = 0; i < iks->size(); i++){
        IK2DComponent& ik = iks->getComponentFromIndex(i);
        Entity tipEntity = iks->getEntity(i);
        Bone2DComponent* tipBone = scene->findComponent<Bone2DComponent>(tipEntity);
        Transform* targetTransform = ik.target != NULL_ENTITY ? scene->findComponent<Transform>(ik.target) : NULL;
        if (ik.weight <= 0.0f || ik.chainLength == 0 || !tipBone || !targetTransform){
            continue;
        }

        // the tip bone first, then the bones above it, bones only
        Transform* chain[IK2D_MAX_CHAIN];
        Entity chainBones[IK2D_MAX_CHAIN];
        int count = 0;
        for (Entity current = tipEntity; current != NULL_ENTITY && count < (int)ik.chainLength && count < IK2D_MAX_CHAIN; ){
            Transform* transform = scene->findComponent<Transform>(current);
            if (!transform || !scene->findComponent<Bone2DComponent>(current)){
                break;
            }
            chainBones[count] = current;
            chain[count++] = transform;
            current = transform->parent;
        }

        if (count == 0){
            continue;
        }
        const size_t first = ikPoses.size();
        for (int k = 0; k < count; k++){
            ikPoses.push_back({chainBones[k], chain[k]->rotation, chain[k]->rotation});
        }
        updateTransformChain(tipEntity);
        updateTransformChain(ik.target);

        // joints from the chain root down, then the end of the tip bone
        Vector2 joints[IK2D_MAX_CHAIN + 1];
        float turn[IK2D_MAX_CHAIN];
        float mirror[IK2D_MAX_CHAIN];
        for (int k = 0; k < count; k++){
            Transform* transform = chain[count - 1 - k];
            const Vector3 origin = transform->modelMatrix * Vector3::ZERO;
            joints[k] = Vector2(origin.x, origin.y);
            turn[k] = 0.0f;
            // under a mirrored parent a world turn is the opposite local one
            Transform* parent = transform->parent != NULL_ENTITY ? scene->findComponent<Transform>(transform->parent) : NULL;
            mirror[k] = (parent && parent->worldScale.x * parent->worldScale.y < 0.0f) ? -1.0f : 1.0f;
        }
        const Vector3 tip = chain[0]->modelMatrix * Vector3(tipBone->length, 0.0f, 0.0f);
        joints[count] = Vector2(tip.x, tip.y);
        const Vector2 target(targetTransform->worldPosition.x, targetTransform->worldPosition.y);

        if (count == 2){
            const float l1 = (joints[1] - joints[0]).length();
            const float l2 = (joints[2] - joints[1]).length();
            const Vector2 toTarget = target - joints[0];
            float d = toTarget.length();
            if (l1 < 1e-4f || l2 < 1e-4f || d < 1e-4f){
                continue;
            }
            const float base = std::atan2(toTarget.y, toTarget.x);
            d = std::min(std::max(d, std::fabs(l1 - l2) + 1e-4f), l1 + l2 - 1e-4f);
            const float cosine = (l1 * l1 + d * d - l2 * l2) / (2.0f * l1 * d);
            const float side = (ik.flip ? -1.0f : 1.0f) * mirror[0];
            const float upper = base + side * std::acos(std::min(std::max(cosine, -1.0f), 1.0f));

            const Vector2 first = joints[1] - joints[0];
            turn[0] = Angle::wrapRad(upper - std::atan2(first.y, first.x));
            const Vector2 elbow = joints[0] + Vector2(std::cos(upper), std::sin(upper)) * l1;
            const Vector2 reach = joints[0] + Vector2(std::cos(base), std::sin(base)) * d - elbow;
            const Vector2 second = joints[2] - joints[1];
            turn[1] = Angle::wrapRad(std::atan2(reach.y, reach.x) - (std::atan2(second.y, second.x) + turn[0]));
        }else{
            // cyclic coordinate descent, from the tip bone up
            for (unsigned int pass = 0; pass < ik.iterations; pass++){
                for (int k = count - 1; k >= 0; k--){
                    const Vector2 toTip = joints[count] - joints[k];
                    const Vector2 toTarget = target - joints[k];
                    if (toTip.squaredLength() < 1e-8f || toTarget.squaredLength() < 1e-8f){
                        continue;
                    }
                    const float delta = Angle::wrapRad(std::atan2(toTarget.y, toTarget.x) - std::atan2(toTip.y, toTip.x));
                    turn[k] += delta;
                    for (int j = k + 1; j <= count; j++){
                        joints[j] = rotateAround(joints[j], joints[k], delta);
                    }
                }
                if ((joints[count] - target).squaredLength() < 1e-4f){
                    break;
                }
            }
        }

        for (int k = 0; k < count; k++){
            const float angle = Angle::wrapRad(turn[k]) * std::min(ik.weight, 1.0f) * mirror[k];
            if (std::fabs(angle) < 1e-6f){
                continue;
            }
            Transform* transform = chain[count - 1 - k];
            transform->rotation = Quaternion(Angle::radToDefault(angle), Vector3(0.0f, 0.0f, 1.0f)) * transform->rotation;
            transform->needUpdate = true;
        }
        for (int k = 0; k < count; k++){
            ikPoses[first + k].solved = chain[k]->rotation;
        }
    }
}

namespace{
    const int IK3D_MAX_CHAIN = 32;

    // turns a bone by a world turn, carried into its parent's frame
    void turnBone3D(Scene* scene, Transform& transform, Vector3 axis, float angle){
        if (Transform* parent = transform.parent != NULL_ENTITY ? scene->findComponent<Transform>(transform.parent) : NULL){
            const Vector4 local = parent->modelMatrix.inverse() * Vector4(axis.x, axis.y, axis.z, 0.0f);
            axis = Vector3(local.x, local.y, local.z);
            // a mirrored parent turns it the other way
            if (parent->modelMatrix.determinant() < 0.0f){
                angle = -angle;
            }
        }
        if (axis.squaredLength() < 1e-12f || std::fabs(angle) < 1e-7f){
            return;
        }
        transform.rotation = Quaternion(Angle::radToDefault(angle), axis.normalized()) * transform.rotation;
        transform.needUpdate = true;
    }

    // the shortest turn between directions, fallback when opposite
    void turnBoneToward3D(Scene* scene, Transform& transform, const Vector3& from, const Vector3& to, const Vector3& fallback){
        if (from.squaredLength() < 1e-12f || to.squaredLength() < 1e-12f){
            return;
        }
        Vector3 axis = from.crossProduct(to);
        const float angle = std::atan2(axis.length(), from.dotProduct(to));
        if (axis.squaredLength() < 1e-12f * from.squaredLength() * to.squaredLength()){
            if (angle < 1.0f){
                return;
            }
            axis = fallback;
        }
        turnBone3D(scene, transform, axis, angle);
    }

    Vector3 matrixDirection(const Matrix4& matrix, const Vector3& direction){
        const Vector4 world = matrix * Vector4(direction.x, direction.y, direction.z, 0.0f);
        return Vector3(world.x, world.y, world.z);
    }

    Quaternion matrixRotation(const Matrix4& matrix){
        Vector3 position;
        Vector3 scale;
        Quaternion rotation;
        matrix.decompose(position, scale, rotation);
        return rotation;
    }

    // any direction at a right angle to this one, of any length
    Vector3 perpendicular(const Vector3& direction){
        const bool alongX = direction.x * direction.x > 0.81f * direction.squaredLength();
        return direction.crossProduct(alongX ? Vector3(0.0f, 1.0f, 0.0f) : Vector3(1.0f, 0.0f, 0.0f));
    }

}

// each frame starts from the pose under the IK, see restoreIK
void RenderSystem::updateIK3D(){
    auto iks = scene->getComponentArray<IK3DComponent>();
    for (int i = 0; i < iks->size(); i++){
        IK3DComponent& ik = iks->getComponentFromIndex(i);
        const Entity owner = iks->getEntity(i);
        for (IK3DChain& chain : ik.chains){
            Transform* targetTransform = chain.target != NULL_ENTITY ? scene->findComponent<Transform>(chain.target) : NULL;
            if (chain.weight <= 0.0f || !targetTransform || chain.bone.empty()){
                continue;
            }
            // by name under the entity, again once gone, renamed or moved out
            if (chain.entity == NULL_ENTITY || scene->getEntityName(chain.entity) != chain.bone || !scene->isParentOf(owner, chain.entity)){
                chain.entity = MeshSystem::findBone(scene, owner, chain.bone);
            }

            // the tip first, then the bones above it, under the entity
            const bool lookAt = chain.type == IK3DType::LOOK_AT;
            const int turned = lookAt ? 0 : (int)std::min(chain.chainLength, (unsigned int)IK3D_MAX_CHAIN);
            Transform* bones[IK3D_MAX_CHAIN + 1];
            Entity entities[IK3D_MAX_CHAIN + 1];
            int count = 0;
            for (Entity current = chain.entity; current != NULL_ENTITY && current != owner && count <= turned; ){
                Transform* transform = scene->findComponent<Transform>(current);
                if (!transform){
                    break;
                }
                entities[count] = current;
                bones[count++] = transform;
                current = transform->parent;
            }
            if (count == 0 || (!lookAt && count < 2)){
                continue;
            }

            updateTransformChain(chain.entity);
            updateTransformChain(chain.target);
            Transform* poleTransform = chain.pole != NULL_ENTITY ? scene->findComponent<Transform>(chain.pole) : NULL;
            if (poleTransform){
                updateTransformChain(chain.pole);
            }
            // scaled to nothing, there is no frame to turn it in
            bool flat = !lookAt && chain.matchRotation && std::fabs(targetTransform->modelMatrix.determinant()) < 1e-12f;
            for (int k = 0; k < count && !flat; k++){
                Transform* parent = bones[k]->parent != NULL_ENTITY ? scene->findComponent<Transform>(bones[k]->parent) : NULL;
                flat = std::fabs(bones[k]->modelMatrix.determinant()) < 1e-12f || (parent && std::fabs(parent->modelMatrix.determinant()) < 1e-12f);
            }
            if (flat){
                continue;
            }

            const size_t first = ikPoses.size();
            for (int k = 0; k < count; k++){
                ikPoses.push_back({entities[k], bones[k]->rotation, bones[k]->rotation});
            }

            // from the chain root down to the tip
            Transform* joints[IK3D_MAX_CHAIN + 1];
            Entity jointEntities[IK3D_MAX_CHAIN + 1];
            for (int k = 0; k < count; k++){
                joints[k] = bones[count - 1 - k];
                jointEntities[k] = entities[count - 1 - k];
            }
            const int n = count - 1;
            auto refresh = [&](int from){
                for (int k = from; k <= n; k++){
                    updateTransform(*joints[k], jointEntities[k]);
                }
            };
            const Vector3 target = targetTransform->worldPosition;

            if (lookAt){
                Transform& tip = *joints[0];
                const Vector3 aim = matrixDirection(tip.modelMatrix, chain.axis);
                turnBoneToward3D(scene, tip, aim, target - tip.worldPosition, perpendicular(aim));
            }else{
                // the tip keeps its world rotation, or takes the target's
                const Matrix4 tipParent = joints[n - 1]->modelMatrix;

                if (n == 2){
                    const Vector3 a = joints[0]->worldPosition;
                    const Vector3 b = joints[1]->worldPosition;
                    const Vector3 c = joints[2]->worldPosition;
                    const float lab = (b - a).length();
                    const float lcb = (c - b).length();
                    if (lab > 1e-6f && lcb > 1e-6f){
                        const float reach = lab + lcb;
                        const float lat = std::min(std::max((target - a).length(), std::fabs(lab - lcb) + reach * 1e-4f), reach * (1.0f - 1e-4f));

                        // bent at the middle joint around the bend it has
                        const Vector3 u = a - b;
                        const Vector3 v = c - b;
                        Vector3 bend = u.crossProduct(v);
                        if (bend.squaredLength() < 1e-8f * lab * lab * lcb * lcb){
                            // straight, to the pole's side, or around the middle bone's X
                            Vector3 hint = matrixDirection(joints[1]->modelMatrix, Vector3(1.0f, 0.0f, 0.0f));
                            if (poleTransform){
                                const Vector3 toPole = poleTransform->worldPosition - a;
                                const Vector3 poleBend = toPole.crossProduct(u);
                                if (poleBend.squaredLength() > 1e-8f * u.squaredLength() * toPole.squaredLength()){
                                    hint = poleBend;
                                }
                            }
                            bend = hint - u * (hint.dotProduct(u) / u.squaredLength());
                            if (bend.squaredLength() < 1e-12f * hint.squaredLength()){
                                bend = perpendicular(u);
                            }
                        }
                        bend.normalize();
                        const float current = std::atan2(u.crossProduct(v).dotProduct(bend), u.dotProduct(v));
                        const float wanted = std::acos(std::min(std::max((lab * lab + lcb * lcb - lat * lat) / (2.0f * lab * lcb), -1.0f), 1.0f));
                        turnBone3D(scene, *joints[1], bend, wanted - current);
                        refresh(1);

                        // the root aims the tip at the target
                        turnBoneToward3D(scene, *joints[0], joints[2]->worldPosition - a, target - a, bend);
                        refresh(0);

                        // turned around its reach so the middle joint faces the pole
                        if (poleTransform){
                            const Vector3 axis = (joints[2]->worldPosition - a).normalized();
                            const Vector3 toMiddle = joints[1]->worldPosition - a;
                            const Vector3 toPole = poleTransform->worldPosition - a;
                            const Vector3 middle = toMiddle - axis * toMiddle.dotProduct(axis);
                            const Vector3 pole = toPole - axis * toPole.dotProduct(axis);
                            if (middle.squaredLength() > 1e-12f && pole.squaredLength() > 1e-12f){
                                turnBone3D(scene, *joints[0], axis, std::atan2(axis.dotProduct(middle.crossProduct(pole)), middle.dotProduct(pole)));
                                refresh(0);
                            }
                        }
                    }
                }else{
                    // FABRIK, joints pulled to the target and back to the root
                    Vector3 points[IK3D_MAX_CHAIN + 1];
                    Vector3 rest[IK3D_MAX_CHAIN];
                    float lengths[IK3D_MAX_CHAIN];
                    float total = 0.0f;
                    for (int k = 0; k <= n; k++){
                        points[k] = joints[k]->worldPosition;
                    }
                    for (int k = 0; k < n; k++){
                        rest[k] = points[k + 1] - points[k];
                        lengths[k] = rest[k].length();
                        total += lengths[k];
                    }
                    auto toward = [&](const Vector3& direction, int k){
                        const float length = direction.length();
                        return length > 1e-9f ? direction / length : rest[k] / std::max(lengths[k], 1e-9f);
                    };
                    const Vector3 base = points[0];
                    if ((target - base).length() >= total){
                        const Vector3 direction = toward(target - base, 0);
                        for (int k = 0; k < n; k++){
                            points[k + 1] = points[k] + direction * lengths[k];
                        }
                    }else{
                        const float tolerance = total * 1e-4f;
                        for (unsigned int pass = 0; pass < chain.iterations; pass++){
                            points[n] = target;
                            for (int k = n - 1; k >= 0; k--){
                                points[k] = points[k + 1] - toward(points[k + 1] - points[k], k) * lengths[k];
                            }
                            points[0] = base;
                            for (int k = 0; k < n; k++){
                                points[k + 1] = points[k] + toward(points[k + 1] - points[k], k) * lengths[k];
                            }
                            if ((points[n] - target).squaredLength() < tolerance * tolerance){
                                break;
                            }
                        }
                    }
                    for (int k = 0; k < n; k++){
                        if (lengths[k] > 1e-9f){
                            const Vector3 origin = joints[k]->worldPosition;
                            turnBoneToward3D(scene, *joints[k], joints[k + 1]->worldPosition - origin, points[k + 1] - origin, perpendicular(rest[k]));
                            refresh(k);
                        }
                    }
                }

                Transform& tip = *joints[n];
                if (chain.matchRotation){
                    tip.rotation = matrixRotation(joints[n - 1]->modelMatrix).inverse() * matrixRotation(targetTransform->modelMatrix);
                }else{
                    tip.rotation = matrixRotation(joints[n - 1]->modelMatrix.inverse() * tipParent) * tip.rotation;
                }
                tip.needUpdate = true;
            }

            // from the pose under the IK
            const float weight = std::min(chain.weight, 1.0f);
            for (int k = 0; k < count; k++){
                IKPose& pose = ikPoses[first + k];
                if (weight < 1.0f){
                    bones[k]->rotation = Quaternion::slerp(weight, pose.base, bones[k]->rotation);
                }
                bones[k]->needUpdate = true;
                pose.solved = bones[k]->rotation;
            }
            refresh(0);
        }
    }
}

void RenderSystem::updateHierarchyState(Transform& transform){
    bool visibleInHierarchy = transform.visible;
    uint32_t layersInHierarchy = transform.layers ? transform.layers : 1;
    if (transform.parent != NULL_ENTITY){
        Transform* transformParent = scene->findComponent<Transform>(transform.parent);
        if (transformParent){
            if (transformParent->needUpdate){
                transform.needUpdate = true;
            }

            visibleInHierarchy = transform.visible && transformParent->visibleInHierarchy;
            if (!transform.layers){
                layersInHierarchy = transformParent->layersInHierarchy;
            }
        }
    }
    // a write only on change keeps the cache line clean
    if (transform.visibleInHierarchy != visibleInHierarchy){
        transform.visibleInHierarchy = visibleInHierarchy;
        transform.appeared = visibleInHierarchy;
    }
    if (transform.layersInHierarchy != layersInHierarchy){
        transform.layersInHierarchy = layersInHierarchy;
    }
}

// written only on change, like the hierarchy state
static void clearTransformChange(Transform& transform){
    if (transform.needUpdate) transform.needUpdate = false;
    if (transform.appeared) transform.appeared = false;
}

void RenderSystem::updateHierarchyChain(Entity entity){
    Entity chain[64];
    int count = 0;
    for (Entity current = entity; current != NULL_ENTITY && count < 64; ){
        Transform* transform = scene->findComponent<Transform>(current);
        if (!transform){
            break;
        }
        chain[count++] = current;
        current = transform->parent;
    }
    for (int i = count - 1; i >= 0; i--){
        updateHierarchyState(scene->getComponent<Transform>(chain[i]));
    }
}

void RenderSystem::updateTransforms(){
    auto transforms = scene->getComponentArray<Transform>();

    for (int i = 0; i < transforms->size(); i++){
        Transform& transform = transforms->getComponentFromIndex(i);

        updateHierarchyState(transform);
        if (transform.needUpdate){
            updateTransform(transform, transforms->getEntity(i));
        }
    }
}

void RenderSystem::updateTransforms(const std::vector<Entity>& entities){
    auto transforms = scene->getComponentArray<Transform>();

    // the array keeps parents before their children
    std::vector<size_t> indices;
    indices.reserve(entities.size());
    for (Entity entity : entities){
        const size_t index = transforms->findIndex(entity);
        if (index != SparseArray::NONE)
            indices.push_back(index);
    }
    std::sort(indices.begin(), indices.end());
    std::vector<Entity> listed(entities);
    std::sort(listed.begin(), listed.end());

    for (size_t index : indices){
        Transform& transform = transforms->getComponentFromIndex(index);
        // a parent outside the list may have changed since the update
        if (transform.parent != NULL_ENTITY && !std::binary_search(listed.begin(), listed.end(), transform.parent)){
            updateTransformChain(transform.parent);
            updateHierarchyChain(transform.parent);
        }

        updateHierarchyState(transform);
        if (transform.needUpdate){
            updateTransform(transform, transforms->getEntity(index));
        }
    }
}

void RenderSystem::updateCameras(){
    auto cameras = scene->getComponentArray<CameraComponent>();

    for (int i = 0; i < cameras->size(); i++){
        CameraComponent& camera = cameras->getComponentFromIndex(i);
        Transform* transform = scene->findComponent<Transform>(cameras->getEntity(i));

        if (transform && (camera.needUpdate || transform->needUpdate)){
            updateCamera(camera, *transform);
        }
    }
}

// vertex offsets reach past the bounds by their longest offset
static float meshOffsetReach(const MeshComponent& mesh){
    if (mesh.vertexOffsetMax <= 0.0f)
        return 0.0f;
    // the loaded shader file, the scene default included
    for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
        if (mesh.submeshes[s].customShaderId != 0)
            return mesh.vertexOffsetMax;
    }
    return 0.0f;
}

bool RenderSystem::isSoftBodyMesh(Entity entity){
#ifdef DORIAX_PHYSICS_3D
    // the skin draws it until its first simulated vertices
    SoftBody3DComponent* softBody = scene->findComponent<SoftBody3DComponent>(entity);
    return softBody && !softBody->body.IsInvalid() && softBody->written;
#else
    return false;
#endif
}

void RenderSystem::updateMeshBounds(Entity entity, Signature signature, MeshComponent& mesh, const Transform& transform, bool instanced){
    // Bones cancel out this mesh's model matrix, so the shader draws at
    // modelMatrix * bonesMatrix[b] * vertex and modelMatrix * aabb mis-sizes the box
    // once posed. Each bone bounds only its own share: the whole aabb per bone works
    // too, but unions body-sized boxes over the skeleton. Local space so the editor
    // draws the same box.
    mesh.skinnedAABB.setNull();
    // the palette only moves submeshes drawn with skinning
    SkinComponent* skin = findComponent<SkinComponent>(scene, entity, signature);
    bool skinned = false;
    for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
        skinned = skinned || mesh.submeshes[s].hasSkinning;
    }
    skinned = skinned && !isSoftBodyMesh(entity);
    if (!instanced && skin && skinned){
        const size_t boneBounds = std::min(skin->bonesAABB.size(), skin->bonesMatrix.size());
        for (size_t b = 0; b < boneBounds; b++){
            if (!skin->bonesAABB[b].isNull()){
                mesh.skinnedAABB.merge(skin->bonesMatrix[b] * skin->bonesAABB[b]);
            }
        }

        if (mesh.skinnedAABB.isNull()){ // no per-bone bounds to pose
            const Matrix4 identityMatrix;
            for (size_t b = 0; b < skin->bonesMatrix.size(); b++){
                const Matrix4& bone = skin->bonesMatrix[b];
                if (bone != identityMatrix){
                    mesh.skinnedAABB.merge(bone * mesh.aabb);
                }
            }
        }
    }
    // a vertex offset moves geometry up to offsetReach past its bounds
    auto worldBounds = [&](const AABB& box){
        AABB world = transform.modelMatrix * box;
        const float offset = meshOffsetReach(mesh);
        if (offset > 0.0f && box.isFinite() && box != AABB::ZERO){
            const Vector3 reach(offset, offset, offset);
            world.setExtents(world.getMinimum() - reach, world.getMaximum() + reach);
        }
        return world;
    };
    mesh.worldAABB = worldBounds(mesh.skinnedAABB.isNull() ? mesh.aabb : mesh.skinnedAABB);

    // Tilemap chunk bounds are refreshed with the mesh AABB: rebuilding a
    // tilemap recalculates that AABB, and MeshSystem updates before this
    // system, so new chunks are always current before draw().
    if (signature.test(scene->getComponentId<TilemapComponent>())){
        TilemapComponent& tilemap = scene->getComponent<TilemapComponent>(entity);
        for (TilemapChunk& chunk : tilemap.chunks){
            chunk.worldAABB = worldBounds(chunk.aabb);
        }
    }
}

void RenderSystem::updateWorldBox(Entity entity, MeshComponent& mesh){
    Signature signature = scene->getSignature(entity);
    Transform* transform = findComponent<Transform>(scene, entity, signature);
    // a settled sprite keeps its box with its copied vertices
    if (!transform || isSpriteSettled(entity) || !(mesh.needUpdateAABB || transform->needUpdate))
        return;
    // geometry still to be built or loaded, as a sprite sized by its texture: stays null
    if (mesh.aabb == AABB::ZERO && !MeshSystem::hasGeometry(mesh))
        return;
    // instances are boxed by the update, with the camera fade culling and billboards follow
    if (signature.test(scene->getComponentId<InstancedMeshComponent>()))
        return;

    updateMeshBounds(entity, signature, mesh, *transform, false);
}

void RenderSystem::updateWorldBounds(){
    auto meshes = scene->getComponentArray<MeshComponent>();
    for (int i = 0; i < meshes->size(); i++){
        updateWorldBox(meshes->getEntity(i), meshes->getComponentFromIndex(i));
    }
}

void RenderSystem::updateWorldBounds(const std::vector<Entity>& entities){
    for (Entity entity : entities){
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity))
            updateWorldBox(entity, *mesh);
    }
}

void RenderSystem::updateCamera(CameraComponent& camera, Transform& transform){
    //Update ProjectionMatrix
    if (camera.type == CameraType::CAMERA_UI){
        camera.projectionMatrix = Matrix4::orthoMatrix(camera.leftClip, camera.rightClip, camera.topClip, camera.bottomClip, camera.nearClip, camera.farClip);
    }else if (camera.type == CameraType::CAMERA_ORTHO) {
        camera.projectionMatrix = Matrix4::orthoMatrix(camera.leftClip, camera.rightClip, camera.bottomClip, camera.topClip, camera.nearClip, camera.farClip);
    }else if (camera.type == CameraType::CAMERA_PERSPECTIVE){
        Vector2 nearFar = getCameraNearFar(camera);
        camera.projectionMatrix = Matrix4::perspectiveMatrix(camera.yfov, camera.aspect, nearFar.x, nearFar.y);
    }

    if (camera.useTarget){
        camera.direction = (transform.position - camera.target).normalize();
        camera.right = (camera.up.crossProduct(camera.direction)).normalize();
        //camera.up = camera.direction.crossProduct(camera.right); // no need to align, keep "up" always same

        if (transform.parent != NULL_ENTITY){
            camera.worldTarget = transform.modelMatrix * (camera.target - transform.position);
            camera.worldUp = ((transform.modelMatrix * camera.up) - (transform.modelMatrix * Vector3(0,0,0))).normalize();
        }else{
            camera.worldTarget = camera.target;
            camera.worldUp = camera.up;
        }

        //Update ViewMatrix
        camera.viewMatrix = Matrix4::lookAtMatrix(transform.worldPosition, camera.worldTarget, camera.worldUp);
    }else{
        camera.direction = transform.rotation * Vector3(0, 0, 1);
        camera.right = transform.rotation * Vector3(1, 0, 0);

        camera.worldTarget = transform.worldPosition - (transform.worldRotation * Vector3(0, 0, 1));

        //Update ViewMatrix
        camera.viewMatrix = transform.worldRotation.inverse().getRotationMatrix();
        camera.viewMatrix.translateInPlace(-transform.worldPosition.x, -transform.worldPosition.y, -transform.worldPosition.z);
    }

    // planar reflection drives the view matrix directly (mainView * reflect);
    // projection above still comes from the copied perspective params
    if (camera.hasCustomViewMatrix){
        camera.viewMatrix = camera.customViewMatrix;
    }

    camera.worldRight = Vector3(camera.viewMatrix[0][0], camera.viewMatrix[1][0], camera.viewMatrix[2][0]);
    camera.worldUp = Vector3(camera.viewMatrix[0][1], camera.viewMatrix[1][1], camera.viewMatrix[2][1]);
    camera.worldDirection = Vector3(camera.viewMatrix[0][2], camera.viewMatrix[1][2], camera.viewMatrix[2][2]);

    // the world origin on a pixel corner
    camera.shownView = Vector4(1, 1, 0, 0);
    const bool smoothScroll = fixedResBorder > 0 && &camera == scene->findComponent<CameraComponent>(scene->getRenderCamera());
    const float width = camera.snapTarget.x;
    const float height = camera.snapTarget.y;
    if ((camera.snapToPixel || smoothScroll) && camera.type != CameraType::CAMERA_PERSPECTIVE && width > 0 && height > 0){
        const Vector4 origin = camera.projectionMatrix * camera.viewMatrix * Vector4(0, 0, 0, 1);
        const float x = (origin.x * 0.5f + 0.5f) * width;
        const float y = (origin.y * 0.5f + 0.5f) * height;
        const float dx = std::floor(x + 0.5f) - x;
        const float dy = std::floor(y + 0.5f) - y;
        Matrix4 snap = Matrix4::translateMatrix(2.0f * dx / width, 2.0f * dy / height, 0.0f);
        if (smoothScroll){
            // a pixel larger each side, the blit shifts it back
            const Vector2 scale(width / (width + 2.0f), height / (height + 2.0f));
            snap = Matrix4::scaleMatrix(Vector3(scale.x, scale.y, 1.0f)) * snap;
            // in whole screen pixels, no texel edge on a pixel center
            const float screenX = std::max(Engine::getViewRect().getWidth() / width, 1.0f);
            const float screenY = std::max(Engine::getViewRect().getHeight() / height, 1.0f);
            const float shownX = std::floor(dx * screenX + 0.5f) / screenX;
            const float shownY = std::floor(dy * screenY + 0.5f) / screenY;
            camera.shownView = Vector4(scale.x, scale.y, 2.0f * shownX / (width + 2.0f), 2.0f * shownY / (height + 2.0f));
        }
        camera.projectionMatrix = snap * camera.projectionMatrix;
    }

    //Update ViewProjectionMatrix
    camera.viewProjectionMatrix = camera.projectionMatrix * camera.viewMatrix;

    updateCameraFrustumPlanes(camera.viewProjectionMatrix, camera.frustumPlanes);
}

// Creates the internal render-to-texture camera a mirror (or a reflecting water)
// drives: a hidden system entity (not serialized, not shown in the editor) whose
// framebuffer feeds the mirror mesh base texture. Returns the camera entity.
Entity RenderSystem::createMirrorCamera(Entity mirrorEntity){
    const bool mirror = scene->findComponent<MirrorComponent>(mirrorEntity) != NULL;
    if (!mirror && !scene->findComponent<WaterComponent>(mirrorEntity))
        return NULL_ENTITY;

    const Entity existing = getMirrorCamera(mirrorEntity);
    if (existing != NULL_ENTITY && scene->isEntityCreated(existing))
        return existing;

    Entity camEntity = scene->createSystemEntity();
    scene->addComponent<Transform>(camEntity, {});
    scene->addComponent<CameraComponent>(camEntity, {});

    CameraComponent& cam = scene->getComponent<CameraComponent>(camEntity);
    cam.type = CameraType::CAMERA_PERSPECTIVE;
    cam.renderToTexture = true;
    cam.autoResize = false; // driven entirely by updateMirrors
    // ripples distort a water reflection, so half the canvas is enough there
    const int divisor = mirror ? 1 : 2;
    int w = (Engine::getCanvasWidth() > 0) ? std::max(Engine::getCanvasWidth() / divisor, 1) : 1024;
    int h = (Engine::getCanvasHeight() > 0) ? std::max(Engine::getCanvasHeight() / divisor, 1) : 1024;
    cam.framebuffer->setWidth(w);
    cam.framebuffer->setHeight(h);
    // keep authored fields in sync so RenderSystem::update doesn't resize it back
    cam.framebufferWidth = w;
    cam.framebufferHeight = h;

    mirrorCameras[mirrorEntity] = camEntity;
    return camEntity;
}

Entity RenderSystem::getMirrorCamera(Entity mirrorEntity) const{
    auto it = mirrorCameras.find(mirrorEntity);
    return it != mirrorCameras.end() ? it->second : NULL_ENTITY;
}

void RenderSystem::destroyMirrorCamera(Entity entity){
    // Ownership leaves the map before entity destruction dispatches removal callbacks.
    auto camera = mirrorCameras.extract(entity);
    if (camera.empty())
        return;

    const Entity cameraEntity = camera.mapped();
    if (cameraEntity == NULL_ENTITY || !scene->isEntityCreated(cameraEntity))
        return;

    // Detach the borrowed framebuffer before destroying the camera that owns it.
    if (CameraComponent* cameraComponent = scene->findComponent<CameraComponent>(cameraEntity)){
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)){
            if (mesh->numSubmeshes > 0){
                Texture& baseTexture = mesh->submeshes[0].material.baseColorTexture;
                if (baseTexture.getFramebuffer() == cameraComponent->framebuffer){
                    baseTexture = Texture();
                }
            }
        }
    }
    scene->destroyEntity(cameraEntity);
}

// Drives each mirror's reflection camera: its view = mainView * reflect(plane),
// so the reflected scene is rendered into that camera's framebuffer. Runs after
// the main camera is updated and before the draw pass. The handedness flip from
// the reflection is compensated by invertCulling on the reflection camera.
// Reflecting waters get the same camera, mirrored across their water level.
void RenderSystem::updateMirrors(Entity mainCameraEntity){
    auto mirrors = scene->getComponentArray<MirrorComponent>();
    auto waters = scene->getComponentArray<WaterComponent>();

    // a water that stopped reflecting the scene gives its camera back
    bool reflectingWater = false;
    for (size_t i = 0; i < waters->size(); i++){
        Entity entity = waters->getEntity(i);
        if (waters->getComponentFromIndex(i).planarReflection){
            reflectingWater = true;
        }else if (getMirrorCamera(entity) != NULL_ENTITY && !scene->findComponent<MirrorComponent>(entity)){
            destroyMirrorCamera(entity);
        }
    }

    if (mirrors->size() == 0 && !reflectingWater)
        return;

    CameraComponent* mainCameraPtr = scene->findComponent<CameraComponent>(mainCameraEntity);
    if (!mainCameraPtr)
        return;

    // copy main camera state before any camera creation: creating a reflection
    // camera below can reallocate the camera/transform arrays and dangle references
    const Matrix4 mainView = mainCameraPtr->viewMatrix;
    // main camera eye in world space (reflected per-mirror below); derived from the
    // view matrix so it doesn't depend on the (possibly dangling) camera component
    const Vector3 mainEye = mainView.inverse() * Vector3(0.0f, 0.0f, 0.0f);
    const CameraType mainType = mainCameraPtr->type;
    const float mYfov = mainCameraPtr->yfov, mAspect = mainCameraPtr->aspect;
    const float mNear = mainCameraPtr->nearClip, mFar = mainCameraPtr->farClip;
    const float mLeft = mainCameraPtr->leftClip, mRight = mainCameraPtr->rightClip;
    const float mBottom = mainCameraPtr->bottomClip, mTop = mainCameraPtr->topClip;
    const uint32_t mCullMask = mainCameraPtr->cullMask;
    // mainCameraPtr must not be used past here (may dangle after camera creation)

    // Creating a reflection camera appends to the camera/transform arrays but never
    // the mirror or water arrays, so indexed iteration over them stays valid. The plane
    // is copied, as the owner's transform may move.
    auto driveReflectionCamera = [&](Entity owner, Vector3 worldNormal, Vector3 worldPoint, uint32_t cullMask) -> CameraComponent* {
        Entity camEntity = getMirrorCamera(owner);
        if (camEntity == NULL_ENTITY || !scene->isEntityCreated(camEntity)){
            camEntity = createMirrorCamera(owner);
        }
        // the loop counting render-to-texture cameras has run, but draw() still
        // renders this one in the same frame, new or idle until now
        hasMultipleCameras = true;

        CameraComponent* refCam = scene->findComponent<CameraComponent>(camEntity);
        Transform* refCamTransform = scene->findComponent<Transform>(camEntity);
        if (!refCam || !refCamTransform)
            return NULL;

        Plane plane(worldNormal, worldPoint);

        // reflection view keeps the handedness flip (true mirror); winding is
        // restored by invertCulling so reflected geometry shows front faces
        Matrix4 reflectMat = Matrix4::reflectMatrix(plane);
        refCam->customViewMatrix = mainView * reflectMat;
        refCam->hasCustomViewMatrix = true;

        // Give the reflection camera the reflected eye position. The custom view
        // matrix overrides the view, but distance-based effects still read the
        // transform's worldPosition (terrain CDLOD detail + morph origin, transparent
        // sorting, per-camera lighting eye) — without this they'd key off the origin
        // and the reflected terrain would morph at the wrong LOD (visible cracks).
        refCamTransform->worldPosition = reflectMat * mainEye;
        refCam->invertCulling = true;
        refCam->renderToTexture = true;

        // match the main camera projection so the reflection lines up 1:1
        refCam->type = mainType;
        refCam->yfov = mYfov;
        refCam->aspect = mAspect;
        refCam->nearClip = mNear;
        refCam->farClip = mFar;
        refCam->leftClip = mLeft;
        refCam->rightClip = mRight;
        refCam->bottomClip = mBottom;
        refCam->topClip = mTop;
        refCam->cullMask = cullMask;

        // recompute the reflection camera matrices with the override applied
        updateCamera(*refCam, *refCamTransform);

        // oblique near-plane clipping: move the reflection camera's near plane onto
        // the mirror plane so geometry behind the mirror doesn't leak into the
        // reflection. The clip plane (mirror plane, normal toward the front/reflecting
        // side) is taken to the reflection camera's view space via inverse-transpose.
        // Applied ONLY to viewProjectionMatrix (used by meshes), NOT projectionMatrix:
        // the skybox renders from projectionMatrix and the oblique depth would clip it.
        // Only the depth row changes, so projective sampling (clip.xy/w) is unaffected.
        Vector4 worldClipPlane(worldNormal.x, worldNormal.y, worldNormal.z, plane.d);
        refCam->reflectionPlane = worldClipPlane;
        Vector4 viewClipPlane = refCam->viewMatrix.inverse().transpose() * worldClipPlane;
        Matrix4 obliqueProjection = refCam->projectionMatrix.obliqueNearClip(viewClipPlane);
        refCam->viewProjectionMatrix = obliqueProjection * refCam->viewMatrix;
        updateCameraFrustumPlanes(refCam->viewProjectionMatrix, refCam->frustumPlanes);

        return refCam;
    };

    // not drawn by the main camera: its camera waits with the last image
    auto idleUnseen = [&](Entity owner, const Transform& transform){
        if (transform.visibleInHierarchy && (transform.layersInHierarchy & mCullMask))
            return false;
        const Entity camEntity = getMirrorCamera(owner);
        if (camEntity != NULL_ENTITY && scene->isEntityCreated(camEntity)){
            scene->getComponent<CameraComponent>(camEntity).renderToTexture = false;
        }
        return true;
    };

    for (size_t i = 0; i < mirrors->size(); i++){
        Entity entity = mirrors->getEntity(i);

        Transform* mirrorTransform = scene->findComponent<Transform>(entity);
        if (!mirrorTransform || idleUnseen(entity, *mirrorTransform))
            continue;

        // mirror plane in world space (entity position, world-rotated normal)
        Vector3 worldNormal = (mirrorTransform->worldRotation * mirrors->getComponentFromIndex(i).normal).normalize();

        CameraComponent* refCam = driveReflectionCamera(entity, worldNormal, mirrorTransform->worldPosition, mirrors->getComponentFromIndex(i).cullMask);
        if (!refCam)
            continue;

        MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
        if (mesh && mesh->numSubmeshes > 0){
            // (re)bind the reflection framebuffer to the mesh base texture every frame.
            // Doing this per-frame (not just at camera creation) re-heals the mirror
            // after a play-stop snapshot restore, which clears the framebuffer binding
            // (framebuffer textures aren't serialized). One-shot: no rebind once matched.
            Texture& baseTex = mesh->submeshes[0].material.baseColorTexture;
            if (baseTex.getFramebuffer() != refCam->framebuffer){
                baseTex.setFramebuffer(refCam->framebuffer);
                mesh->needReload = true;
            }

            // hand the reflection VP to the mirror mesh for projective sampling
            // (USE_MIRROR shader); logical matrix, the shader handles the texture origin
            mesh->mirrorViewProjection = refCam->viewProjectionMatrix;
        }
    }

    for (size_t i = 0; i < waters->size(); i++){
        if (!waters->getComponentFromIndex(i).planarReflection)
            continue;

        Entity entity = waters->getEntity(i);
        Transform* waterTransform = scene->findComponent<Transform>(entity);
        if (!waterTransform || idleUnseen(entity, *waterTransform))
            continue;

        // mirrored across the water level
        CameraComponent* refCam = driveReflectionCamera(entity, Vector3(0.0f, 1.0f, 0.0f), waterTransform->worldPosition, waters->getComponentFromIndex(i).reflectionCullMask);
        if (!refCam)
            continue;

        // logical matrix for the projective lookup in water.frag
        waters->getComponentFromIndex(i).reflectionViewProjection = refCam->viewProjectionMatrix;
    }
}

void RenderSystem::updateSkyViewProjection(SkyComponent& sky, CameraComponent& camera){
    sky.skyViewProjectionMatrix = getSkyViewProjection(camera, sky.rotation);
    sky.needUpdateSky = false;
}

Matrix4 RenderSystem::getSkyViewProjection(const CameraComponent& camera, float rotation) const{
    Matrix4 skyViewMatrix = camera.viewMatrix;

    skyViewMatrix.set(3,0,0);
    skyViewMatrix.set(3,1,0);
    skyViewMatrix.set(3,2,0);
    skyViewMatrix.set(3,3,1);
    skyViewMatrix.set(2,3,0);
    skyViewMatrix.set(1,3,0);
    skyViewMatrix.set(0,3,0);

    Matrix4 rotationMatrix = Quaternion(0, rotation, 0).getRotationMatrix();

    Matrix4 viewProjection = camera.projectionMatrix * skyViewMatrix * rotationMatrix;

    if (isRenderingFlipped(camera)){
        static const Matrix4 flipYMatrix = Matrix4::scaleMatrix(Vector3(1, -1, 1));
        viewProjection = flipYMatrix * viewProjection;
    }

    return viewProjection;
}

void RenderSystem::updatePoints(PointsComponent& points, Transform& transform, CameraComponent& camera, Transform& camTransform){
    float worldScale = std::max(transform.worldScale.x, std::max(transform.worldScale.y, transform.worldScale.z));

    points.numVisible = 0;
    points.aabb.setNull();
    size_t pointsSize = (points.points.size() < points.maxPoints)? points.points.size() : points.maxPoints;
    if (points.renderPoints.size() < pointsSize){
        points.renderPoints.resize(pointsSize);
    }

    for (int i = 0; i < pointsSize; i++){
        if (points.points[i].visible){
            PointRenderData& renderPoint = points.renderPoints[points.numVisible];
            if (i < points.motions.size()){
                const auto& motion = points.motions[i];
                renderPoint.position = points.motionToLocal * (motion.origin + ActionSystem::pointDisplacement(motion));
            }else{
                renderPoint.position = points.points[i].position;
            }
            renderPoint.color = points.points[i].color;
            renderPoint.size = points.points[i].size;
            renderPoint.rotation = points.points[i].rotation;
            renderPoint.textureRect = points.points[i].textureRect;
            if (i < points.motions.size() && points.appearance.enabled)
                ActionSystem::applyPointAppearance(points.appearance, points.motions[i], renderPoint.color,
                    renderPoint.size, renderPoint.rotation, renderPoint.textureRect);
            renderPoint.size *= worldScale;
            points.aabb.merge(renderPoint.position);
            points.numVisible++;
        }
    }
    points.renderPoints.resize(points.numVisible);

    if (points.loaded)
        points.needUpdateBuffer = true;
}

void RenderSystem::sortPoints(PointsComponent& points, Transform& transform, CameraComponent& camera, Transform& camTransform){
    Vector3 camDir = (camTransform.worldPosition - camera.worldTarget).normalize();

    auto comparePoints = [&transform, &camDir](const PointRenderData& a, const PointRenderData& b) -> bool {
        return (transform.modelMatrix * a.position).dotProduct(camDir) < (transform.modelMatrix * b.position).dotProduct(camDir);
    };
    std::sort(points.renderPoints.begin(), points.renderPoints.end(), comparePoints);

    if (points.loaded)
        points.needUpdateBuffer = true;
}

void RenderSystem::updateTerrain(TerrainComponent& terrain, const MeshComponent& mesh, Transform& transform, CameraComponent& camera, Transform& cameraTransform, int viewIndex){
    if (terrain.heightMapLoaded){
        const float offsetReach = meshOffsetReach(mesh);
        for (int s = 0; s < 2; s++){
            terrain.views[viewIndex].nodesbuffer[s].clear();
        }

        for (int i = 0; i < (terrain.rootGridSize*terrain.rootGridSize); i++){
            terrainNodeLODSelect(terrain, transform, camera, cameraTransform, terrain.nodes[terrain.grid[i]], terrain.levels-1, viewIndex, offsetReach);
        }

        terrain.views[viewIndex].needUpdateNodesBuffer = true;

        terrain.views[viewIndex].nodesEyePos = Vector3(cameraTransform.worldPosition.x, cameraTransform.worldPosition.y, cameraTransform.worldPosition.z);
    }
}

AABB RenderSystem::getTerrainNodeAABB(Transform& transform, TerrainNode& terrainNode){
    float halfSize = terrainNode.size / 2.0f;
    Vector3 localMin(terrainNode.position.x - halfSize, terrainNode.minHeight, terrainNode.position.y - halfSize);
    Vector3 localMax(terrainNode.position.x + halfSize, terrainNode.maxHeight, terrainNode.position.y + halfSize);

    AABB box(localMin, localMax);
    box.transform(transform.modelMatrix);
    return box;
};

bool RenderSystem::isTerrainNodeInSphere(Vector3 position, float radius, const AABB& box) {
    float r2 = radius*radius;

    Vector3 c1 = box.getMinimum();
    Vector3 c2 = box.getMaximum();
    Vector3 distV;

    if (position.x < c1.x) distV.x = (position.x - c1.x);
    else if (position.x > c2.x) distV.x = (position.x - c2.x);
    if (position.y < c1.y) distV.y = (position.y - c1.y);
    else if (position.y > c2.y) distV.y = (position.y - c2.y);
    if (position.z < c1.z) distV.z = (position.z - c1.z);
    else if (position.z > c2.z) distV.z = (position.z - c2.z);

    float dist2 = distV.dotProduct(distV);

    return dist2 <= r2;
}

// appends one selected CDLOD node's per-instance data (position, size, range, resolution)
static void appendTerrainNode(InterleavedBuffer& buffer, const TerrainNode& node){
    buffer.addVector2(AttributeType::TERRAINNODEPOSITION, node.position);
    buffer.addFloat(AttributeType::TERRAINNODESIZE, node.size);
    buffer.addFloat(AttributeType::TERRAINNODERANGE, node.currentRange);
    buffer.addFloat(AttributeType::TERRAINNODERESOLUTION, node.resolution);
}

bool RenderSystem::terrainNodeLODSelect(TerrainComponent& terrain, Transform& transform, CameraComponent& camera, Transform& cameraTransform, TerrainNode& terrainNode, int lodLevel, int viewIndex, float offsetReach){
    // The root range only controls visibility. There is no coarser surface
    // to morph into, including for half-resolution children drawn in its place.
    terrainNode.currentRange = lodLevel == terrain.levels - 1 ? 0.0f : terrain.ranges[lodLevel];

    AABB box = getTerrainNodeAABB(transform, terrainNode);

    if (!isTerrainNodeInSphere(cameraTransform.worldPosition, terrain.ranges[lodLevel], box)) {
        // no node or child nodes were selected
        return false;
    }

    // the vertex offset moves the patch only after its level is chosen
    const Vector3 reach(offsetReach, offsetReach, offsetReach);
    const AABB reached(box.getMinimum() - reach, box.getMaximum() + reach);
    if (viewIndex == TERRAIN_SHADOW_VIEW ? !isInsideShadowMaps(&reached) : !isInsideCamera(camera, reached)) {
        // return true to parent node does not select itself over area
        return true;
    }

    if( lodLevel == 0 ) {
        //Full resolution
        terrainNode.resolution = terrain.resolution;
        appendTerrainNode(terrain.views[viewIndex].nodesbuffer[0], terrainNode);

        return true;
    } else {

        if( !isTerrainNodeInSphere(cameraTransform.worldPosition, terrain.ranges[lodLevel-1], box) ) {
            //Full resolution
            terrainNode.resolution = terrain.resolution;
            appendTerrainNode(terrain.views[viewIndex].nodesbuffer[0], terrainNode);
        } else {
            for (int i = 0; i < 4; i++) {
                TerrainNode& child = terrain.nodes[terrainNode.childs[i]];
                if (!terrainNodeLODSelect(terrain, transform, camera, cameraTransform, child, lodLevel-1, viewIndex, offsetReach)){
                    //Half resolution
                    child.resolution = terrain.resolution / 2;
                    child.currentRange = terrainNode.currentRange;
                    appendTerrainNode(terrain.views[viewIndex].nodesbuffer[1], child);
                }
            }
        }

        return true;
    }

}

// Fills tilemapDrawRanges with the index runs of a tilemap submesh that survive
// frustum culling, merging chunks that are adjacent in the index buffer so a visible
// region costs as few draw calls as it can. Returns false when nothing of the submesh
// is visible; an empty range list on success means "draw the submesh whole", the
// fallback for a submesh the chunk data does not cover.
bool RenderSystem::selectTilemapChunks(TilemapComponent& tilemap, unsigned int submeshIndex, const float cameraFar, const Plane frustumPlanes[6]){
    tilemapDrawRanges.clear();

    if ((submeshIndex + 1) >= tilemap.chunkStart.size())
        return true;

    const unsigned int begin = tilemap.chunkStart[submeshIndex];
    const unsigned int end = tilemap.chunkStart[submeshIndex + 1];

    for (unsigned int c = begin; c < end; c++){
        const TilemapChunk& chunk = tilemap.chunks[c];

        if (!isInsideCamera(cameraFar, frustumPlanes, chunk.worldAABB))
            continue;

        if (!tilemapDrawRanges.empty() && (tilemapDrawRanges.back().offset + tilemapDrawRanges.back().count) == chunk.offset){
            tilemapDrawRanges.back().count += chunk.count;
        }else{
            tilemapDrawRanges.push_back({chunk.offset, chunk.count});
        }
    }

    return !tilemapDrawRanges.empty();
}

void RenderSystem::updateCameraSize(Entity entity){
    Signature signature = scene->getSignature(entity);
    if (signature.test(scene->getComponentId<CameraComponent>())){
        CameraComponent& camera = scene->getComponent<CameraComponent>(entity);
        
        Rect rect;
        if (camera.renderToTexture) {
            rect = Rect(0, 0, camera.framebuffer->getWidth(), camera.framebuffer->getHeight());
        }else{
            rect = Rect(0, 0, Engine::getCanvasWidth(), Engine::getCanvasHeight());
        }

        if (camera.autoResize){
            float newWidth = rect.getWidth();
            float newHeight = rect.getHeight();
            if (newWidth <= 0.0f || newHeight <= 0.0f) return;
            float newAspect = newWidth / newHeight;

            float width = camera.rightClip - camera.leftClip;
            float height = camera.topClip - camera.bottomClip;

            if ((width != newWidth) || (height != newHeight) || (camera.aspect != newAspect)){
                // keeps where the camera sits in its view: bottom-left (2D) or centered (3D)
                float leftRatio = (width > 0.0f) ? camera.leftClip / width : 0.0f;
                float bottomRatio = (height > 0.0f) ? camera.bottomClip / height : 0.0f;

                camera.leftClip = leftRatio * newWidth;
                camera.rightClip = camera.leftClip + newWidth;
                camera.bottomClip = bottomRatio * newHeight;
                camera.topClip = camera.bottomClip + newHeight;
                camera.aspect = newAspect;

                camera.needUpdate = true;
            }
        }
    }
}

bool RenderSystem::isInsideCamera(const float cameraFar, const Plane frustumPlanes[6], const AABB& box){
    if (box.isNull() || box.isInfinite())
        return false;

    Vector3 centre = box.getCenter();
    Vector3 halfSize = box.getHalfSize();

    for (int plane = 0; plane < 6; ++plane){
        if (plane == FRUSTUM_PLANE_FAR && cameraFar == 0)
            continue;

        Plane::Side side = frustumPlanes[plane].getSide(centre, halfSize);
        if (side == Plane::Side::NEGATIVE_SIDE){
            return false;
        }
    }

    return true;
}

// whether a shadow map of this frame sees the box, or there is one when the box is null
bool RenderSystem::isInsideShadowMaps(const AABB* box){
    if (!hasShadows) return false;
    auto lights = scene->getComponentArray<LightComponent>();
    for (size_t l = 0; l < lights->size(); ++l){
        const auto& light = lights->getComponentFromIndex(l);
        if (!light.shadows || light.intensity <= 0 || light.shadowMapIndex < 0) continue;
        const bool point = light.type == LightType::POINT;
        if (point ? !hasShadowPointAtlas : !hasShadowAtlas) continue;
        const int views = point ? SHADOW_CUBE_FACES : (light.type == LightType::DIRECTIONAL ? getShadowCascades(light) : 1);
        for (int c = 0; c < views; ++c){
            if (light.shadowMapIndex + c >= (point ? MAX_POINT_SHADOW_ATLAS_SLOTS : shadowAtlasUsedSlots)) break;
            const auto& view = light.cameras[c];
            if (!box) return true;
            if (!isInsideCamera(view.nearFar.y, view.frustumPlanes, *box)) continue;
            if (point) return true;
            const ShadowReceivers& receivers = shadowReceivers[light.shadowMapIndex + c];
            if (isInsidePlanes(receivers.planes, receivers.count, *box)) return true;
        }
    }
    return false;
}

bool RenderSystem::isInsideCamera(CameraComponent& camera, const AABB& box){
    return isInsideCamera(camera.farClip, camera.frustumPlanes, box);
}

bool RenderSystem::isInsideCamera(CameraComponent& camera, const Vector3& point){
    for (int plane = 0; plane < 6; ++plane){
        if (plane == FRUSTUM_PLANE_FAR && camera.farClip == 0)
            continue;

        if (camera.frustumPlanes[plane].getSide(point) == Plane::Side::NEGATIVE_SIDE){
            return false;
        }
    }

    return true;
}

bool RenderSystem::isInsideCamera(CameraComponent& camera, const Vector3& center, const float& radius){
    return isInsideCamera(camera.farClip, camera.frustumPlanes, center, radius);
}

bool RenderSystem::isInsideCamera(const float cameraFar, const Plane frustumPlanes[6], const Vector3& center, const float& radius){
    for (int plane = 0; plane < 6; ++plane){
        if (plane == FRUSTUM_PLANE_FAR && cameraFar == 0)
            continue;

        if (frustumPlanes[plane].getDistance(center) < -radius){
            return false;
        }
    }

    return true;
}

void RenderSystem::needReloadPoints() {
    auto pointsArray = scene->getComponentArray<PointsComponent>();
    for (int i = 0; i < pointsArray->size(); i++) {
        PointsComponent& points = pointsArray->getComponentFromIndex(i);
        points.needReload = true;
    }
}

void RenderSystem::needReloadLines() {
    auto linesArray = scene->getComponentArray<LinesComponent>();
    for (int i = 0; i < linesArray->size(); i++) {
        LinesComponent& lines = linesArray->getComponentFromIndex(i);
        lines.needReload = true;
    }
}

void RenderSystem::needReloadMeshes() {
    unsettleSprites();
    auto meshes = scene->getComponentArray<MeshComponent>();
    for (int i = 0; i < meshes->size(); i++) {
        MeshComponent& mesh = meshes->getComponentFromIndex(i);
        mesh.needReload = true;
    }
}

void RenderSystem::needReloadUIs() {
    auto uis = scene->getComponentArray<UIComponent>();
    for (int i = 0; i < uis->size(); i++) {
        UIComponent& ui = uis->getComponentFromIndex(i);
        ui.needReload = true;
    }
}

void RenderSystem::needReloadSky() {
    auto skyArray = scene->getComponentArray<SkyComponent>();
    for (int i = 0; i < skyArray->size(); i++) {
        SkyComponent& sky = skyArray->getComponentFromIndex(i);
        sky.needReload = true;
    }
}

void RenderSystem::needReloadWater() {
    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++) {
        WaterComponent& water = waters->getComponentFromIndex(i);
        water.needReload = true;
    }
}

bool RenderSystem::hasPendingTextures() const{
    return waitingTextures;
}

bool RenderSystem::isAllLoaded() const{
    size_t loaded;
    size_t total;
    getLoadCount(loaded, total);

    return loaded == total;
}

void RenderSystem::getLoadCount(size_t& loaded, size_t& total) const{
    loaded = 0;
    total = 0;

    auto count = [&](bool isLoaded){
        total++;
        if (isLoaded)
            loaded++;
    };

#ifdef DORIAX_HEADLESS
    // a server draws nothing, its files only give entities and shapes
    auto readModels = scene->getComponentArray<ModelComponent>();
    for (int i = 0; i < readModels->size(); i++) {
        const ModelComponent& model = readModels->getComponentFromIndex(i);
        if (!model.filename.empty() && scene->findComponent<Transform>(readModels->getEntity(i)))
            count(!model.needUpdateModel);
    }
    auto terrains = scene->getComponentArray<TerrainComponent>();
    for (int i = 0; i < terrains->size(); i++) {
        const TerrainComponent& terrain = terrains->getComponentFromIndex(i);
        if (!terrain.heightMap.empty())
            count(terrain.heightMapLoaded);
    }
    return;
#endif

    // Check MeshComponents
    auto meshes = scene->getComponentArray<MeshComponent>();
    for (int i = 0; i < meshes->size(); i++) {
        const MeshComponent& mesh = meshes->getComponentFromIndex(i);
        // An empty tilemap never loads: loadMesh() has no buffers to create until a tile is added.
        if (!mesh.loaded) {
            Entity entity = meshes->getEntity(i);
            const TilemapComponent* tilemap = scene->findComponent<TilemapComponent>(entity);
            if (tilemap && tilemap->numTiles == 0)
                continue;
            // Nor does a mesh with no geometry and nothing to build it, until a script fills it
            const ModelComponent* model = scene->findComponent<ModelComponent>(entity);
            const bool empty = mesh.buffer.getSize() == 0 && mesh.indices.getSize() == 0 && mesh.numExternalBuffers == 0;
            if (empty && !tilemap && (!model || model->filename.empty() || !model->needUpdateModel) && !scene->findComponent<TerrainComponent>(entity) &&
                    !scene->findComponent<SpriteComponent>(entity) && !scene->findComponent<MeshPolygonComponent>(entity))
                continue;
        }
        count(mesh.loaded);
    }

    // Check models with no mesh of their own, their load builds the parts
    auto models = scene->getComponentArray<ModelComponent>();
    for (int i = 0; i < models->size(); i++) {
        const ModelComponent& model = models->getComponentFromIndex(i);
        Entity entity = models->getEntity(i);
        if (model.filename.empty() || !scene->findComponent<Transform>(entity) || scene->findComponent<MeshComponent>(entity))
            continue;
        count(!model.needUpdateModel);
    }

    // Check UIComponents
    auto uis = scene->getComponentArray<UIComponent>();
    for (int i = 0; i < uis->size(); i++) {
        const UIComponent& ui = uis->getComponentFromIndex(i);
        // An empty UI never loads: loadUI() retries each frame and nothing sets needReload.
        const size_t uiBufferSize = std::max(ui.buffer.getSize(),
                                             (size_t)ui.minBufferCount * ui.buffer.getStride());
        if (uiBufferSize > 0)
            count(ui.loaded);
    }

    // Check PointsComponents
    auto pointsArray = scene->getComponentArray<PointsComponent>();
    for (int i = 0; i < pointsArray->size(); i++) {
        const PointsComponent& points = pointsArray->getComponentFromIndex(i);
        count(points.loaded);
    }

    // Check LinesComponents
    auto linesArray = scene->getComponentArray<LinesComponent>();
    for (int i = 0; i < linesArray->size(); i++) {
        const LinesComponent& lines = linesArray->getComponentFromIndex(i);
        // An empty Lines never loads: addLine() only sets needReload when maxLines grows.
        if (!lines.lines.empty())
            count(lines.loaded);
    }

    // Check SkyComponents
    auto skyArray = scene->getComponentArray<SkyComponent>();
    for (int i = 0; i < skyArray->size(); i++) {
        const SkyComponent& sky = skyArray->getComponentFromIndex(i);
        count(sky.loaded);
    }

    // Check WaterComponents, one without a Transform never loads; the underwater pass
    // builds with its water, so the editor keeps drawing until it is in
    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++) {
        if (!scene->findComponent<Transform>(waters->getEntity(i)))
            continue;
        const WaterComponent& water = waters->getComponentFromIndex(i);
        count(water.loaded);
        if (water.underwater)
            count(water.underwaterLoaded);
    }
}

void RenderSystem::setEffectView(Entity cameraEntity, const CameraComponent& camera, const Transform& cameraTransform){
    effectView.eye = cameraTransform.worldPosition;
    // worldDirection is the camera's backward axis
    effectView.forward = -camera.worldDirection;
    effectView.perspective = camera.type == CameraType::CAMERA_PERSPECTIVE;
    effectView.pass = ShaderPass::COLOR;
    // the fog looks toward the sky as the pass does
    fs_fog.eye = Vector4(effectView.eye.x, effectView.eye.y, effectView.eye.z, effectView.perspective ? 1.0f : 0.0f);
    fs_fog.forward_skyBlend = Vector4(effectView.forward.x, effectView.forward.y, effectView.forward.z, fs_fog.forward_skyBlend.w);
    fs_fog.height.z = heightFogEnabled ? 1.0f : 0.0f;
    fs_fog.height.w = camera.nearClip;
    fs_fog.reflectionPlane = camera.reflectionPlane;
    fs_volume.range = Vector4(0, 0, 0, 0);
    effectView.viewMatrix = camera.viewMatrix;
    effectView.depthProjection = Vector4(camera.projectionMatrix[2][2], camera.projectionMatrix[2][3],
                                         camera.projectionMatrix[3][2], camera.projectionMatrix[3][3]);
    effectView.flipY = isRenderingFlipped(camera);
    effectView.viewProjection = camera.viewProjectionMatrix;
    effectView.sceneRect = Vector4(0.0f, 0.0f, 1.0f, 1.0f);
    // depth targets start at the corner, the color pass moves this to its own
    effectView.ditherOrigin = Vector2(0.0f, 0.0f);
    effectView.time = (float)animationTime;
    effectView.scene = &scene->getShaderParameterTable();
    scene->resolveViewShaderParameters(cameraEntity, viewParameters);
    effectView.view = &viewParameters;
}

void RenderSystem::updateCameraFrustumPlanes(const Matrix4 viewProjectionMatrix, Plane* frustumPlanes){

    frustumPlanes[FRUSTUM_PLANE_LEFT].normal.x = viewProjectionMatrix[0][3] + viewProjectionMatrix[0][0];
    frustumPlanes[FRUSTUM_PLANE_LEFT].normal.y = viewProjectionMatrix[1][3] + viewProjectionMatrix[1][0];
    frustumPlanes[FRUSTUM_PLANE_LEFT].normal.z = viewProjectionMatrix[2][3] + viewProjectionMatrix[2][0];
    frustumPlanes[FRUSTUM_PLANE_LEFT].d = viewProjectionMatrix[3][3] + viewProjectionMatrix[3][0];

    frustumPlanes[FRUSTUM_PLANE_RIGHT].normal.x = viewProjectionMatrix[0][3] - viewProjectionMatrix[0][0];
    frustumPlanes[FRUSTUM_PLANE_RIGHT].normal.y = viewProjectionMatrix[1][3] - viewProjectionMatrix[1][0];
    frustumPlanes[FRUSTUM_PLANE_RIGHT].normal.z = viewProjectionMatrix[2][3] - viewProjectionMatrix[2][0];
    frustumPlanes[FRUSTUM_PLANE_RIGHT].d = viewProjectionMatrix[3][3] - viewProjectionMatrix[3][0];

    frustumPlanes[FRUSTUM_PLANE_TOP].normal.x = viewProjectionMatrix[0][3] - viewProjectionMatrix[0][1];
    frustumPlanes[FRUSTUM_PLANE_TOP].normal.y = viewProjectionMatrix[1][3] - viewProjectionMatrix[1][1];
    frustumPlanes[FRUSTUM_PLANE_TOP].normal.z = viewProjectionMatrix[2][3] - viewProjectionMatrix[2][1];
    frustumPlanes[FRUSTUM_PLANE_TOP].d = viewProjectionMatrix[3][3] - viewProjectionMatrix[3][1];

    frustumPlanes[FRUSTUM_PLANE_BOTTOM].normal.x = viewProjectionMatrix[0][3] + viewProjectionMatrix[0][1];
    frustumPlanes[FRUSTUM_PLANE_BOTTOM].normal.y = viewProjectionMatrix[1][3] + viewProjectionMatrix[1][1];
    frustumPlanes[FRUSTUM_PLANE_BOTTOM].normal.z = viewProjectionMatrix[2][3] + viewProjectionMatrix[2][1];
    frustumPlanes[FRUSTUM_PLANE_BOTTOM].d = viewProjectionMatrix[3][3] + viewProjectionMatrix[3][1];

    frustumPlanes[FRUSTUM_PLANE_NEAR].normal.x = viewProjectionMatrix[0][3] + viewProjectionMatrix[0][2];
    frustumPlanes[FRUSTUM_PLANE_NEAR].normal.y = viewProjectionMatrix[1][3] + viewProjectionMatrix[1][2];
    frustumPlanes[FRUSTUM_PLANE_NEAR].normal.z = viewProjectionMatrix[2][3] + viewProjectionMatrix[2][2];
    frustumPlanes[FRUSTUM_PLANE_NEAR].d = viewProjectionMatrix[3][3] + viewProjectionMatrix[3][2];

    frustumPlanes[FRUSTUM_PLANE_FAR].normal.x = viewProjectionMatrix[0][3] - viewProjectionMatrix[0][2];
    frustumPlanes[FRUSTUM_PLANE_FAR].normal.y = viewProjectionMatrix[1][3] - viewProjectionMatrix[1][2];
    frustumPlanes[FRUSTUM_PLANE_FAR].normal.z = viewProjectionMatrix[2][3] - viewProjectionMatrix[2][2];
    frustumPlanes[FRUSTUM_PLANE_FAR].d = viewProjectionMatrix[3][3] - viewProjectionMatrix[3][2];

    for (int i=0; i<6; i++){
        float length = frustumPlanes[i].normal.normalizeL();
        frustumPlanes[i].d /= length;
    }
}

void RenderSystem::updateInstancedMesh(InstancedMeshComponent& instmesh, MeshComponent& mesh, Transform& transform, CameraComponent& camera){
    instmesh.renderInstances.clear();
    instmesh.renderInstances.reserve(instmesh.instances.size());
    instmesh.renderBounds.clear();
    instmesh.renderBounds.reserve(instmesh.instances.size());

    const bool hasBounds = !mesh.verticesAABB.isNull() && !mesh.verticesAABB.isInfinite();
    const Vector3 localCenter = hasBounds ? mesh.verticesAABB.getCenter() : Vector3::ZERO;
    const float localRadius = hasBounds ? mesh.verticesAABB.getHalfSize().length() : 0.0f;

    const float cullEnd = instanceFadeCullEnd(instmesh, mesh, *scene);
    const float cullNear = instanceCullNear(instmesh);
    instmesh.lastFadeCullEnd = cullEnd;
    instmesh.lastCullNear = cullNear;
    instmesh.lastFadeCullEye = instmesh.fadeEyeLocal;
    // Margins that let the eye move before the cuts are redone: past fadeEnd the shader has shrunk
    // instances to nothing, while the hard near cut gives up only a small share of its distance.
    const float slackFar = (cullEnd >= 0.0f) ? std::max(0.25f, 0.04f * (instmesh.fadeEnd - instmesh.fadeStart)) : 0.0f;
    const float slackNear = std::min(0.25f, 0.1f * cullNear);
    instmesh.lastCullSlack = (cullNear > 0.0f) ? slackNear : slackFar; // the near one is the tighter
    // small margin for CPU/GPU float differences at the edge
    const float cullRadius = cullEnd + slackFar + std::max(0.0001f, cullEnd * 0.00001f);
    const float cullRadiusSquared = cullRadius * cullRadius;
    const float cullNearRadius = cullNear - slackNear;
    const float cullNearSquared = cullNearRadius * cullNearRadius;

    Quaternion bRotation;
    if (instmesh.instancedBillboard){
        bRotation = transform.worldRotation.inverse() * getInstancedBillboardRotation(instmesh, camera);
    }

    // Not AABB::ZERO: that is a finite box at the origin, so merging into it stretches every
    // instanced mesh back to its own origin and defeats culling.
    mesh.aabb.setNull();
    instmesh.numVisible = 0;
    size_t instancesSize = (instmesh.instances.size() < instmesh.maxInstances)? instmesh.instances.size() : instmesh.maxInstances;
    for (int i = 0; i < instancesSize; i++){
        if (instmesh.instances[i].visible){
            // model-local XZ distance from the instance origin, as in mesh.vert
            const float dx = instmesh.instances[i].position.x - instmesh.fadeEyeLocal.x;
            const float dz = instmesh.instances[i].position.z - instmesh.fadeEyeLocal.z;
            if (cullEnd >= 0.0f && dx * dx + dz * dz > cullRadiusSquared){
                continue;
            }
            if (dx * dx + dz * dz < cullNearSquared){
                continue;
            }
            Matrix4 translateMatrix = Matrix4::translateMatrix(instmesh.instances[i].position);
            Matrix4 rotationMatrix;
            Matrix4 scaleMatrix = Matrix4::scaleMatrix(instmesh.instances[i].scale);

            if (instmesh.instancedBillboard){
                rotationMatrix = bRotation.getRotationMatrix();
            }else{
                rotationMatrix = instmesh.instances[i].rotation.getRotationMatrix();
            }

            Matrix4 instanceMatrix = translateMatrix * rotationMatrix * scaleMatrix;

            const Vector3& scale = instmesh.instances[i].scale;
            InstanceBounds bounds;
            bounds.scale = std::max(std::abs(scale.x), std::max(std::abs(scale.y), std::abs(scale.z)));
            bounds.center = instanceMatrix * localCenter;
            bounds.radius = localRadius * bounds.scale;
            instmesh.renderBounds.push_back(bounds);

            mesh.aabb.merge(instanceMatrix * mesh.verticesAABB);

            // the shaders put (0, 0, 0, 1) back
            const Vector4& custom = instmesh.instances[i].custom;
            instanceMatrix[0][3] = custom.x;
            instanceMatrix[1][3] = custom.y;
            instanceMatrix[2][3] = custom.z;
            instanceMatrix[3][3] = custom.w;

            instmesh.renderInstances.push_back({});
            instmesh.renderInstances[instmesh.numVisible].instanceMatrix = instanceMatrix;
            instmesh.renderInstances[instmesh.numVisible].color = instmesh.instances[i].color;
            instmesh.renderInstances[instmesh.numVisible].textureRect = instmesh.instances[i].textureRect;
            instmesh.numVisible++;
        }
    }

    mesh.needUpdateAABB = true;
    instanceViewsDirty = true;

    if (mesh.loaded)
        instmesh.needUpdateBuffer = true;
}

void RenderSystem::sortInstancedMesh(InstancedMeshComponent& instmesh, MeshComponent& mesh, Transform& transform, CameraComponent& camera, Transform& camTransform){
    Vector3 camDir = (camTransform.worldPosition - camera.worldTarget).normalize();

    auto comparePoints = [&transform, &camDir](const InstanceRenderData& a, const InstanceRenderData& b) -> bool {
        Vector3 positionA = Vector3(a.instanceMatrix[3][0], a.instanceMatrix[3][1], a.instanceMatrix[3][2]);
        Vector3 positionB = Vector3(b.instanceMatrix[3][0], b.instanceMatrix[3][1], b.instanceMatrix[3][2]);

        return (transform.modelMatrix * positionA).dotProduct(camDir) < (transform.modelMatrix * positionB).dotProduct(camDir);
    };

    // the bounds follow the sort so the instance views keep matching
    std::vector<unsigned int> order(instmesh.renderInstances.size());
    for (unsigned int i = 0; i < order.size(); i++)
        order[i] = i;
    std::sort(order.begin(), order.end(), [&](unsigned int a, unsigned int b){
        return comparePoints(instmesh.renderInstances[a], instmesh.renderInstances[b]);
    });
    std::vector<InstanceRenderData> sortedInstances(order.size());
    std::vector<InstanceBounds> sortedBounds(std::min(order.size(), instmesh.renderBounds.size()));
    for (unsigned int i = 0; i < order.size(); i++){
        sortedInstances[i] = instmesh.renderInstances[order[i]];
        if (order[i] < sortedBounds.size() && i < sortedBounds.size())
            sortedBounds[i] = instmesh.renderBounds[order[i]];
    }
    instmesh.renderInstances.swap(sortedInstances);
    instmesh.renderBounds.swap(sortedBounds);
    instanceViewsDirty = true;

    if (mesh.loaded)
        instmesh.needUpdateBuffer = true;
}

Quaternion RenderSystem::getInstancedBillboardRotation(const InstancedMeshComponent& instmesh, const CameraComponent& camera){
    Matrix4 m1 = camera.viewMatrix.inverse();
    if (instmesh.instancedCylindricalBillboard){
        // around Y only, to the camera's back, its right looking down
        Vector3 back(m1.get(2, 0), 0.0f, m1.get(2, 2));
        if (back.normalizeL() <= 0.0001f){
            back = Vector3(m1.get(0, 0), 0.0f, m1.get(0, 2)).normalized().crossProduct(Vector3(0, 1, 0));
        }
        return Quaternion(Vector3(0, 1, 0).crossProduct(back), Vector3(0, 1, 0), back);
    }

    Quaternion rotation;
    rotation.fromRotationMatrix(m1);

    return rotation;
}

Vector2 RenderSystem::getCameraNearFar(const CameraComponent& camera){
    if (camera.type != CameraType::CAMERA_PERSPECTIVE){
        return Vector2(camera.nearClip, camera.farClip);
    }

    float nearClip = std::max(camera.nearClip, 0.001f);
    float farClip = std::max(camera.farClip, nearClip + 0.001f);
    return Vector2(nearClip, farClip);
}

void RenderSystem::configureLightShadowNearFar(LightComponent& light, const CameraComponent& camera){
    if (light.automaticShadowCamera){
        Vector2 nearFar = getCameraNearFar(camera);
        light.shadowCameraNearFar.x = nearFar.x;
        if (light.range == 0.0){
            light.shadowCameraNearFar.y = nearFar.y;
        }else{
            light.shadowCameraNearFar.y = light.range;
        }
    }
}

float RenderSystem::lerp(float a, float b, float fraction) {
    return (a * (1.0f - fraction)) + (b * fraction);
}

Matrix4 RenderSystem::getDirLightProjection(const Matrix4& viewMatrix, const Matrix4& sceneCameraInv, float shadowMaxDistance, const Vector3& lightDirection, const Vector3& cameraPosition){
    // Calculate extended frustum bounds
    Matrix4 extendedSceneCameraInv = sceneCameraInv;

    // Extend the frustum backwards to include more geometry
    float extension = shadowMaxDistance * 0.5f;

    Matrix4 t = viewMatrix * extendedSceneCameraInv;
    std::vector<Vector4> frustumCorners = {
        t * Vector4(-1.f, 1.f, -1.f, 1.f),
        t * Vector4(1.f, 1.f, -1.f, 1.f),
        t * Vector4(1.f, -1.f, -1.f, 1.f),
        t * Vector4(-1.f, -1.f, -1.f, 1.f),
        t * Vector4(-1.f, 1.f, 1.f, 1.f),
        t * Vector4(1.f, 1.f, 1.f, 1.f),
        t * Vector4(1.f, -1.f, 1.f, 1.f),
        t * Vector4(-1.f, -1.f, 1.f, 1.f)
    };

    // Add additional points behind the camera
    Vector3 backwardOffset = -lightDirection * extension;
    Vector4 backPoint = viewMatrix * Vector4(cameraPosition + backwardOffset, 1.0f);
    frustumCorners.push_back(backPoint);

    float minX = std::numeric_limits<float>::max();
    float maxX = std::numeric_limits<float>::lowest();
    float minY = std::numeric_limits<float>::max();
    float maxY = std::numeric_limits<float>::lowest();
    float minZ = std::numeric_limits<float>::max();
    float maxZ = std::numeric_limits<float>::lowest();

    for (auto& p : frustumCorners){
        if (p.w != 0.0f) {
            p = p / p.w;
        }

        minX = std::min(minX, p.x);
        maxX = std::max(maxX, p.x);
        minY = std::min(minY, p.y);
        maxY = std::max(maxY, p.y);
        minZ = std::min(minZ, p.z);
        maxZ = std::max(maxZ, p.z);
    }

    float paddingX = (maxX - minX) * 0.05f;
    float paddingY = (maxY - minY) * 0.05f;
    float paddingZ = (maxZ - minZ) * 0.1f;

    minX -= paddingX;
    maxX += paddingX;
    minY -= paddingY;
    maxY += paddingY;
    minZ -= paddingZ;
    maxZ += paddingZ;

    return Matrix4::orthoMatrix(minX, maxX, minY, maxY, -maxZ, -minZ);
}

// Fits the cascade to the bounding sphere of its view slice, so its texel size does not change
// as the camera turns, and snaps it to whole texels so its edges do not swim as the camera moves.
Matrix4 RenderSystem::getStableDirLightProjection(const Matrix4& lightView, const Matrix4& cameraView, float fov, float ratio, float sliceNear, float sliceFar, float extension){
    // the smallest sphere around the slice is centered on the view axis
    float tanY = tanf(fov * 0.5f);
    float tanX = tanY * ratio;
    float diagonal2 = tanX * tanX + tanY * tanY;
    float centerDepth = std::min(sliceFar, 0.5f * (sliceNear + sliceFar) * (1.0f + diagonal2));
    float radius = std::sqrt((sliceFar - centerDepth) * (sliceFar - centerDepth) + diagonal2 * sliceFar * sliceFar);

    // margin for the widest PCF kernel, and a rounded radius that float noise cannot change
    const float pcfMarginTexels = 4.0f;
    float texels = (float)std::max(shadowAtlasSlotResolution, 1u);
    // a full margin would eat most of a small map
    radius /= 1.0f - 2.0f * pcfMarginTexels / std::max(texels, 64.0f);
    radius = std::ceil(radius * 16.0f) / 16.0f;
    float texel = 2.0f * radius / texels;

    Vector4 center = lightView * (cameraView.inverse() * Vector4(0.0f, 0.0f, -centerDepth, 1.0f));
    // texel grid anchored to the world origin, not to the light position
    Vector4 origin = lightView * Vector4(0.0f, 0.0f, 0.0f, 1.0f);
    float minX = std::floor((center.x - radius - origin.x) / texel) * texel + origin.x;
    float minY = std::floor((center.y - radius - origin.y) / texel) * texel + origin.y;
    float maxX = minX + 2.0f * radius;
    float maxY = minY + 2.0f * radius;

    // casters up to extension toward the light (+Z) can shadow the sphere
    float minZ = center.z - radius * 1.05f;
    float maxZ = center.z + radius + extension;

    return Matrix4::orthoMatrix(minX, maxX, minY, maxY, -maxZ, -minZ);
}

// Planes around the casters that can shadow a cascade's slice of the view: the slice extruded
// toward the light, widened by the normal offset and PCF reach. Returns 0 to skip culling.
int RenderSystem::getShadowReceiverPlanes(const CameraComponent& camera, const LightComponent& light, int cascade, Plane* planes){
    Matrix4 viewProjection = camera.viewProjectionMatrix;
    if (camera.type == CameraType::CAMERA_PERSPECTIVE){
        // each cascade shades its own slice and the blend band past it
        float fov = atanf(1.f / camera.projectionMatrix[1][1]) * 2.f;
        float ratio = camera.projectionMatrix[1][1] / camera.projectionMatrix[0][0];
        const Vector2& slice = light.cameras[cascade].nearFar;
        viewProjection = Matrix4::perspectiveMatrix(fov, ratio, slice.x, slice.y + light.cameras[cascade].splitBlend) * camera.viewMatrix;
    }

    Matrix4 inverse = viewProjection.inverse();
    const Matrix4& lightProjection = light.cameras[cascade].lightProjectionMatrix;
    float texel = 2.0f / (std::max(1u, shadowAtlasSlotResolution) * std::min(std::abs(lightProjection[0][0]), std::abs(lightProjection[1][1])));
    float margin = (std::abs(light.shadowNormalBias) + 8.0f) * texel;
    if (!inverse.isValid() || !std::isfinite(margin))
        return 0;

    Vector3 corners[8];
    Vector3 center = Vector3::ZERO;
    const Vector4 clipCorners[8] = {
        Vector4(-1, 1,-1, 1), Vector4( 1, 1,-1, 1), Vector4( 1,-1,-1, 1), Vector4(-1,-1,-1, 1),
        Vector4(-1, 1, 1, 1), Vector4( 1, 1, 1, 1), Vector4( 1,-1, 1, 1), Vector4(-1,-1, 1, 1)
    };
    for (int c = 0; c < 8; c++){
        Vector4 corner = inverse * clipCorners[c];
        if (std::abs(corner.w) < 0.000001f)
            return 0;
        corners[c] = Vector3(corner.x, corner.y, corner.z) / corner.w;
        center += corners[c] / 8.0f;
    }

    int count = 0;

    // the faces the light leaves through
    Plane frustum[6];
    updateCameraFrustumPlanes(viewProjection, frustum);
    for (int f = 0; f < 6; f++){
        if (frustum[f].normal.dotProduct(light.worldDirection) < -0.00001f){
            planes[count] = frustum[f];
            planes[count].d += margin;
            count++;
        }
    }

    // and planes along the light through the silhouette edges
    const int edges[12][2] = {{0,1},{1,2},{2,3},{3,0},{4,5},{5,6},{6,7},{7,4},{0,4},{1,5},{2,6},{3,7}};
    for (const auto& edge : edges){
        Vector3 normal = (corners[edge[1]] - corners[edge[0]]).crossProduct(light.worldDirection);
        if (normal.normalizeL() < 0.000001f)
            continue;
        if (normal.dotProduct(center - corners[edge[0]]) < 0.0f)
            normal = -normal;

        Plane plane(normal, corners[edge[0]]);
        bool silhouette = true;
        for (const Vector3& corner : corners){
            if (plane.getDistance(corner) < -0.001f){
                silhouette = false;
                break;
            }
        }
        if (silhouette){
            plane.d += margin + 0.001f;
            planes[count++] = plane;
        }
    }

    return count;
}

// Not when other cameras or probes reuse the maps, or a negative bias lets casters behind
// a receiver count
void RenderSystem::updateShadowReceivers(const CameraComponent* camera){
    int changed = 0;
    for (auto& receivers : shadowReceivers){
        changed += receivers.count;
        receivers.count = 0;
    }
    const bool cull = camera && hasShadows && hasShadowAtlas && !hasMultipleCameras && !hasReflectionProbes;
    auto lights = scene->getComponentArray<LightComponent>();
    for (size_t l = 0; cull && l < lights->size(); ++l){
        const auto& light = lights->getComponentFromIndex(l);
        if (light.type != LightType::DIRECTIONAL || !light.shadows || light.intensity <= 0 || light.shadowBias < 0.0f || light.shadowMapIndex < 0) continue;
        const int cascades = std::min<int>(getShadowCascades(light), shadowAtlasUsedSlots - light.shadowMapIndex);
        for (int c = 0; c < cascades; ++c){
            ShadowReceivers& receivers = shadowReceivers[light.shadowMapIndex + c];
            receivers.count = getShadowReceiverPlanes(*camera, light, c, receivers.planes);
            changed -= receivers.count;
        }
    }
    // the instance views leave casters out by them
    if (changed != 0) instanceViewsDirty = true;
}

void RenderSystem::updateLightFromScene(LightComponent& light, Transform& transform, CameraComponent& camera, Transform& cameraTransform){
    light.worldDirection = transform.worldRotation * light.direction;
    light.worldUp = (transform.worldRotation * light.getLocalSpotProjectionUp()).normalized();

    if (hasShadows && (light.intensity > 0)){
        
        Vector3 up = Vector3(0, 1, 0);
        if (light.worldDirection.crossProduct(up) == Vector3::ZERO){
            up = Vector3(0, 0, 1);
        }

        configureLightShadowNearFar(light, camera);

        //TODO: perspective aspect based on shadow map size
        if (light.type == LightType::DIRECTIONAL){

            float shadowSplitLogFactor = 0.7f;
            float shadowMaxDistance = light.shadowCameraNearFar.y;

            Matrix4 projectionMatrix[MAX_SHADOWCASCADES];
            Matrix4 viewMatrix;

            viewMatrix = Matrix4::lookAtMatrix(transform.worldPosition, light.worldDirection + transform.worldPosition, up);

            //TODO: light directional cascades is only considering main camera
            if (camera.type == CameraType::CAMERA_PERSPECTIVE) {

                float zNear = light.shadowCameraNearFar.x;
                float zFar = light.shadowCameraNearFar.y;
                float planeFarOffset = (zFar - zNear) * 0.05f;

                std::vector<float> splitFar;
                std::vector<float> splitNear;

                // Split perspective frustum to create cascades
                Matrix4 projection = camera.projectionMatrix;
                Matrix4 invProjection = projection.inverse();

                std::vector<Vector4> v1 = {
                    invProjection * Vector4(-1.f, 1.f, -1.f, 1.f),
                    invProjection * Vector4(1.f, 1.f, -1.f, 1.f),
                    invProjection * Vector4(1.f, -1.f, -1.f, 1.f),
                    invProjection * Vector4(-1.f, -1.f, -1.f, 1.f),
                    invProjection * Vector4(-1.f, 1.f, 1.f, 1.f),
                    invProjection * Vector4(1.f, 1.f, 1.f, 1.f),
                    invProjection * Vector4(1.f, -1.f, 1.f, 1.f),
                    invProjection * Vector4(-1.f, -1.f, 1.f, 1.f)
                };

                zFar = std::min(zFar, -(v1[4] / v1[4].w).z);
                zNear = -(v1[0] / v1[0].w).z;
                float fov = atanf(1.f / projection[1][1]) * 2.f;
                float ratio = projection[1][1] / projection[0][0];

                const unsigned int cascades = getShadowCascades(light);
                splitFar.resize(cascades);
                splitNear.resize(cascades);
                splitNear[0] = zNear;
                splitFar[cascades - 1] = zFar;

                float j = 1.f;
                for (auto i = 0u; i < cascades - 1; ++i, j += 1.f) {
                    splitFar[i] = lerp(
                        zNear + (j / (float)cascades) * (zFar - zNear),
                        zNear * powf(zFar / zNear, j / (float)cascades),
                        shadowSplitLogFactor
                    );
                    splitNear[i + 1] = splitFar[i];
                }

                // Get slice bounding sphere and create light ortho
                for (int ca = 0; ca < cascades; ca++) {
                    // the next cascade fades in over a band past the split
                    float splitBlend = (light.shadowCascadeBlend && ca + 1 < (int)cascades)
                        ? std::min(planeFarOffset, 0.2f * (splitFar[ca] - splitNear[ca])) : 0.0f;

                    projectionMatrix[ca] = getStableDirLightProjection(viewMatrix, camera.viewMatrix, fov, ratio, splitNear[ca], splitFar[ca] + splitBlend, shadowMaxDistance * 0.5f);

                    light.cameras[ca].lightViewMatrix = viewMatrix;
                    light.cameras[ca].lightProjectionMatrix = projectionMatrix[ca];
                    light.cameras[ca].lightViewProjectionMatrix = projectionMatrix[ca] * viewMatrix;
                    light.cameras[ca].nearFar = Vector2(splitNear[ca], splitFar[ca]);
                    light.cameras[ca].splitBlend = splitBlend;
                    updateCameraFrustumPlanes(light.cameras[ca].lightViewProjectionMatrix, light.cameras[ca].frustumPlanes);
                }

            } else {
                // see getShadowCascades()
                Matrix4 sceneCameraInv = camera.viewProjectionMatrix.inverse();

                projectionMatrix[0] = getDirLightProjection(viewMatrix, sceneCameraInv, shadowMaxDistance, light.worldDirection, cameraTransform.worldPosition);

                light.cameras[0].lightViewMatrix = viewMatrix;
                light.cameras[0].lightProjectionMatrix = projectionMatrix[0];
                light.cameras[0].lightViewProjectionMatrix = projectionMatrix[0] * viewMatrix;
                light.cameras[0].nearFar = Vector2(-shadowMaxDistance, shadowMaxDistance);
                updateCameraFrustumPlanes(light.cameras[0].lightViewProjectionMatrix, light.cameras[0].frustumPlanes);

            }

            // whatever stands toward the light casts, see nearClamp
            for (auto& lightCamera : light.cameras)
                lightCamera.frustumPlanes[FRUSTUM_PLANE_NEAR] = Plane();

        }else if (light.type == LightType::SPOT){
            Matrix4 projectionMatrix;
            Matrix4 viewMatrix;

            Vector3 projectionUp = light.spotMaskReady ? light.worldUp : up;
            float projectionAspect = light.spotMaskReady ? light.spotMaskAspect : 1.0f;
            viewMatrix = Matrix4::lookAtMatrix(transform.worldPosition, light.worldDirection + transform.worldPosition, projectionUp);

            projectionMatrix = Matrix4::perspectiveMatrix(
                acos(light.outerConeCos) * 2,
                projectionAspect,
                light.shadowCameraNearFar.x,
                light.shadowCameraNearFar.y);

            light.cameras[0].lightViewMatrix = viewMatrix;
            light.cameras[0].lightProjectionMatrix = projectionMatrix;
            light.cameras[0].lightViewProjectionMatrix = projectionMatrix * viewMatrix;
            light.cameras[0].nearFar = light.shadowCameraNearFar;
            updateCameraFrustumPlanes(light.cameras[0].lightViewProjectionMatrix, light.cameras[0].frustumPlanes);

        }else if (light.type == LightType::POINT){
            Matrix4 projectionMatrix;
            Matrix4 viewMatrix[6];

            viewMatrix[0] = Matrix4::lookAtMatrix(transform.worldPosition, Vector3( 1.f, 0.f, 0.f) + transform.worldPosition, Vector3(0.f, -1.f, 0.f));
            viewMatrix[1] = Matrix4::lookAtMatrix(transform.worldPosition, Vector3(-1.f, 0.f, 0.f) + transform.worldPosition, Vector3(0.f, -1.f, 0.f));
            viewMatrix[2] = Matrix4::lookAtMatrix(transform.worldPosition, Vector3( 0.f, 1.f, 0.f) + transform.worldPosition, Vector3(0.f,  0.f, 1.f));
            viewMatrix[3] = Matrix4::lookAtMatrix(transform.worldPosition, Vector3( 0.f,-1.f, 0.f) + transform.worldPosition, Vector3(0.f,  0.f,-1.f));
            viewMatrix[4] = Matrix4::lookAtMatrix(transform.worldPosition, Vector3( 0.f, 0.f, 1.f) + transform.worldPosition, Vector3(0.f, -1.f, 0.f));
            viewMatrix[5] = Matrix4::lookAtMatrix(transform.worldPosition, Vector3( 0.f, 0.f,-1.f) + transform.worldPosition, Vector3(0.f, -1.f, 0.f));

            projectionMatrix = Matrix4::perspectiveMatrix(Angle::degToRad(90), 1, light.shadowCameraNearFar.x, light.shadowCameraNearFar.y);

            Vector2 calculedNearFar;
            float nfsub = light.shadowCameraNearFar.y - light.shadowCameraNearFar.x;
            calculedNearFar.x = (light.shadowCameraNearFar.y + light.shadowCameraNearFar.x) / nfsub * 0.5f + 0.5f;
            calculedNearFar.y =-(light.shadowCameraNearFar.y * light.shadowCameraNearFar.x) / nfsub;

            for (int f = 0; f < 6; f++){
                light.cameras[f].lightViewMatrix = viewMatrix[f];
                light.cameras[f].lightProjectionMatrix = projectionMatrix;
                light.cameras[f].lightViewProjectionMatrix = projectionMatrix * viewMatrix[f];
                light.cameras[f].nearFar = calculedNearFar;
                updateCameraFrustumPlanes(light.cameras[f].lightViewProjectionMatrix, light.cameras[f].frustumPlanes);
            }
        }
        
        
    }
}

void RenderSystem::changeLoaded(void* data){
    if (!Engine::isViewLoaded())
        return;

    check_load_t* loadObj = (check_load_t*)data;

    Scene* scene = loadObj->scene;
    Entity entity = loadObj->entity;

    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<MeshComponent>())){
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);

        mesh.loaded = true;

    }else if (signature.test(scene->getComponentId<UIComponent>())){
        UIComponent& ui = scene->getComponent<UIComponent>(entity);

        ui.loaded = true;

    }else if (signature.test(scene->getComponentId<PointsComponent>())){
        PointsComponent& points = scene->getComponent<PointsComponent>(entity);

        points.loaded = true;

    }else if (signature.test(scene->getComponentId<LinesComponent>())){
        LinesComponent& lines = scene->getComponent<LinesComponent>(entity);

        lines.loaded = true;

    }else if (signature.test(scene->getComponentId<SkyComponent>())){
        SkyComponent& sky = scene->getComponent<SkyComponent>(entity);

        sky.loaded = true;
    }

    delete (check_load_t*)data;
}

void RenderSystem::changeDestroy(void* data){
    check_load_t* loadObj = (check_load_t*)data;

    Scene* scene = loadObj->scene;
    Entity entity = loadObj->entity;

    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<MeshComponent>())){
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);

        mesh.loaded = false;
        mesh.loadCalled = false;

    }else if (signature.test(scene->getComponentId<UIComponent>())){
        UIComponent& ui = scene->getComponent<UIComponent>(entity);

        ui.loaded = false;
        ui.loadCalled = false;

    }else if (signature.test(scene->getComponentId<PointsComponent>())){
        PointsComponent& points = scene->getComponent<PointsComponent>(entity);

        points.loaded = false;
        points.loadCalled = false;

    }else if (signature.test(scene->getComponentId<LinesComponent>())){
        LinesComponent& lines = scene->getComponent<LinesComponent>(entity);

        lines.loaded = false;
        lines.loadCalled = false;

    }else if (signature.test(scene->getComponentId<SkyComponent>())){
        SkyComponent& sky = scene->getComponent<SkyComponent>(entity);

        sky.loaded = false;
        sky.loadCalled = false;
    }

    delete (check_load_t*)data;
}

void RenderSystem::changeWaterLoaded(void* data){
    check_load_t* loadObj = (check_load_t*)data;

    if (Engine::isViewLoaded()){
        if (WaterComponent* water = loadObj->scene->findComponent<WaterComponent>(loadObj->entity)){
            water->loaded = true;
        }
    }

    delete loadObj;
}

void RenderSystem::changeWaterDestroy(void* data){
    check_load_t* loadObj = (check_load_t*)data;

    if (WaterComponent* water = loadObj->scene->findComponent<WaterComponent>(loadObj->entity)){
        water->loaded = false;
        water->loadCalled = false;
    }

    delete loadObj;
}

bool RenderSystem::usesAlphaMask(const Material& material, bool textureShadow){
    return material.alphaMode == MaterialAlphaMode::MASK ||
        (material.alphaMode == MaterialAlphaMode::AUTO && textureShadow);
}

// a texture cannot be sampled in the pass that renders into it; what shows the
// framebuffer a pass draws into must be skipped
bool RenderSystem::samplesTarget(const Framebuffer* target, const Submesh& submesh, bool depth){
    if (!target)
        return false;

    const Material& material = submesh.material;
    ShaderRender* shader = depth ? submesh.depthShader.get() : submesh.shader.get();
    // only the maps the shader has
    auto samples = [&](const Texture& texture, TextureShaderType type){
        return samplesTarget(target, texture) && shader && shader->shaderData.getTextureIndex(type).first != -1;
    };

    return samplesTarget(target, material.shaderTextures, shader) ||
        samples(material.baseColorTexture, depth ? TextureShaderType::DEPTHTEXTURE : TextureShaderType::BASECOLOR) ||
        samples(material.metallicRoughnessTexture, TextureShaderType::METALLICROUGHNESS) ||
        samples(material.normalTexture, TextureShaderType::NORMAL) ||
        samples(material.occlusionTexture, TextureShaderType::OCCULSION) ||
        samples(material.emissiveTexture, TextureShaderType::EMISSIVE);
}

bool RenderSystem::samplesTarget(const Framebuffer* target, const Texture& texture){
    return target && texture.getFramebuffer() == target;
}

// on a parameter the shader samples; any texture counts before it is built
bool RenderSystem::samplesTarget(const Framebuffer* target, const ShaderTextureValues& textures, ShaderRender* shader){
    for (const auto& texture : textures){
        if (samplesTarget(target, texture.second) && (!shader || shader->shaderData.samplesTexture(texture.first)))
            return true;
    }

    return false;
}

bool RenderSystem::isRenderingFlipped(const CameraComponent& camera) const{
    // Cubemap sampling follows one fixed convention on every API, and with the
    // classic capture table (renderReflectionProbeCapture) it expects GL-style
    // bottom-up face storage: flip only on the backends that natively rasterize
    // top-left. This is the inverse of the 2D RTT rule below, and its winding
    // pairs with PIP_RTT_INVERT (one reversal off PIP_RTT on every backend).
    if (capturingReflectionProbe)
        return !Engine::isOpenGL();
    // OpenGL offscreen targets are bottom-up; rendering them with a Y-flipped
    // projection makes framebuffer textures top-left origin on every backend.
    // Must match the PIP_RTT pipeline selection (its winding is reversed on GL).
    return (camera.renderToTexture || Engine::getFramebuffer() || isFixedResolutionActive() || swapchainRedirect) && Engine::isOpenGL();
}

bool RenderSystem::isFixedResolutionActive() const{
    return fixedResolutionActive;
}

void RenderSystem::updateFixedResolution(){
    // main scene only: layer scenes keep rendering at native resolution on top, a camera texture keeps its size
    CameraComponent* camera = scene->findComponent<CameraComponent>(scene->getRenderCamera());
    bool active = !disableFixedResolution && scene->isFixedResolutionEnabled() && Engine::getMainScene() == scene &&
        camera && !camera->renderToTexture && Engine::isViewLoaded() &&
        (scene->getFixedResolutionScale() > 0 || (scene->getFixedResolutionWidth() > 0 && scene->getFixedResolutionHeight() > 0));
    // smooth scroll draws a pixel around the view
    unsigned int border = (active && scene->isFixedResolutionSmoothScroll() && camera->type != CameraType::CAMERA_PERSPECTIVE) ? 1 : 0;
    // the draw takes the target as it is now, so a later change waits for the next update
    if (active){
        unsigned int width = scene->getFixedResolutionWidth();
        unsigned int height = scene->getFixedResolutionHeight();
        // with Integer Scale the scaling mode shapes it, in step with the view rect
        const Vector2 fitted = Engine::getIntegerScaleRenderSize();
        if (fitted.x > 0 && fitted.y > 0){
            width = (unsigned int)fitted.x;
            height = (unsigned int)fitted.y;
        }
        if (const float scale = scene->getFixedResolutionScale(); scale > 0){
            width = std::max(1u, (unsigned int)std::lround(Engine::getViewRect().getWidth() * scale));
            height = std::max(1u, (unsigned int)std::lround(Engine::getViewRect().getHeight() * scale));
        }
        loadBlit();
        active = blitLoaded && ensureFixedResFramebuffer(width + 2 * border, height + 2 * border, scene->getFixedResolutionFilter());
    }
    if (!active){
        border = 0;
    }
    // the blit pipeline is kept, it is cheap and may be turned on again
    if (!active && fixedResFramebuffer.isCreated()){
        fixedResFramebuffer.destroy();
        fixedResWidth = 0;
        fixedResHeight = 0;
    }

    if (active != fixedResolutionActive || border != fixedResBorder){
        fixedResolutionActive = active;
        fixedResBorder = border;
        // the flip and the border are baked in the matrices
        if (camera){
            camera->needUpdate = true;
        }
    }
}

void RenderSystem::updateSwapchainRedirect(){
    // SSR, the post-process chain and the scene copy of a water or a mesh need the scene in an offscreen
    // color buffer. Without a framebuffer destination (exported builds) the color pass is redirected
    // into it and the last pass targets the swapchain. Main scene only: a layer scene
    // composites over the scene below, and its own pass would clear it.
    Framebuffer* redirect = nullptr;

    // a camera drawing into a texture never reaches the swapchain
    const CameraComponent* camera = scene->findComponent<CameraComponent>(scene->getRenderCamera());
    if (!Engine::getFramebuffer() && !isFixedResolutionActive() && camera && !camera->renderToTexture
            && Engine::getMainScene() == scene && Engine::isViewLoaded()){
        unsigned int w = (unsigned int)Engine::getViewRect().getWidth();
        unsigned int h = (unsigned int)Engine::getViewRect().getHeight();

        // the meshes render with PIP_RTT (flipped on GL) while it is on, so the
        // redirect only starts once everything it needs exists
        if (scene->isSSREnabled()){
            loadSSR();
            if (ssrLoaded && ensureSSRFramebuffers(w, h) && ensureGBufferFramebuffer(w, h)){
                redirect = &sceneColorFramebuffer;
            }
        }
        if (!redirect && wantsPostProcess(*camera)){
            loadPostProcess();
            bool bloom = false;
            bool toneMapping = false;
            if (preparePostProcess(w, h, bloom, toneMapping)){
                redirect = &postProcessFramebuffer[0];
            }
        }

        bool copiesScene = !sceneColorReaders.empty();
        auto waters = scene->getComponentArray<WaterComponent>();
        for (int i = 0; i < waters->size(); i++){
            const WaterComponent& water = waters->getComponentFromIndex(i);
            copiesScene = copiesScene || water.refraction || water.underwater;
        }
        if (!redirect && copiesScene && ensureSceneColorFramebuffer(w, h)){
            redirect = &sceneColorFramebuffer;
        }

        // the draw can always present it with a blit, also when its effect is off by then
        if (redirect){
            loadBlit();
            if (!blitLoaded){
                redirect = nullptr;
            }
        }
    }

    if ((redirect != nullptr) != (swapchainRedirect != nullptr)){
        // the flip is baked in the MVP matrices
        scene->getComponent<CameraComponent>(scene->getRenderCamera()).needUpdate = true;
    }
    swapchainRedirect = redirect;
}

Vector2 RenderSystem::getCameraTarget(const CameraComponent& camera, bool isMain) const{
    if (camera.renderToTexture)
        return Vector2((float)camera.framebuffer->getWidth(), (float)camera.framebuffer->getHeight());
    if (isMain && isFixedResolutionActive())
        return Vector2((float)(fixedResWidth - 2 * fixedResBorder), (float)(fixedResHeight - 2 * fixedResBorder));

    return Vector2(Engine::getViewRect().getWidth(), Engine::getViewRect().getHeight());
}

// rounded per step from the root, a child keeps its pixels
Vector3 RenderSystem::getSnapOffset(Entity entity, const Transform& transform, const CameraComponent& camera){
    const Vector2 pixel = snapPixel(camera);
    float x = 0.0f;
    float y = 0.0f;
    auto addStep = [&](const Vector3& step){
        const float u = step.dotProduct(camera.worldRight) / pixel.x;
        const float v = step.dotProduct(camera.worldUp) / pixel.y;
        x += std::floor(u + 0.5f) - u;
        y += std::floor(v + 0.5f) - v;
    };

    // a sprite by its corner, the same shift flipped or turned
    if (scene->findComponent<SpriteComponent>(entity)){
        const MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
        if (mesh && mesh->aabb != AABB::ZERO && mesh->aabb.isFinite()){
            const Vector3 corner = mesh->aabb.getMinimum();
            const float u = corner.x * std::fabs(transform.worldScale.x) / pixel.x;
            const float v = corner.y * std::fabs(transform.worldScale.y) / pixel.y;
            x += std::floor(u + 0.5f) - u;
            y += std::floor(v + 0.5f) - v;
        }
    }
    // local offsets, a world difference flips exact halves
    const Transform* child = &transform;
    while (child->parent != NULL_ENTITY){
        const Transform* parent = scene->findComponent<Transform>(child->parent);
        if (!parent)
            break;
        addStep(parent->modelMatrix.linear() * child->position);
        child = parent;
    }
    addStep(child->worldPosition);

    return camera.worldRight * (x * pixel.x) + camera.worldUp * (y * pixel.y);
}

Matrix4 RenderSystem::getSnappedModel(Entity entity, const Transform& transform, const CameraComponent& camera){
    Matrix4 model = transform.modelMatrix;
    if (snapsTransforms(camera)){
        const Vector3 offset = getSnapOffset(entity, transform, camera);
        model[3][0] += offset.x;
        model[3][1] += offset.y;
        model[3][2] += offset.z;
    }

    return model;
}

// a fake billboard keeps only its scale in the view
static Matrix4 getBillboardModelView(const Transform& transform, const Matrix4& model, const Matrix4& viewMatrix){
    Matrix4 modelViewMatrix = viewMatrix * model;

    modelViewMatrix.set(0, 0, transform.worldScale.x);
    modelViewMatrix.set(0, 1, 0.0);
    modelViewMatrix.set(0, 2, 0.0);

    if (!transform.cylindricalBillboard) {
        modelViewMatrix.set(1, 0, 0.0);
        modelViewMatrix.set(1, 1, transform.worldScale.y);
        modelViewMatrix.set(1, 2, 0.0);
    }

    modelViewMatrix.set(2, 0, 0.0);
    modelViewMatrix.set(2, 1, 0.0);
    modelViewMatrix.set(2, 2, transform.worldScale.z);

    return modelViewMatrix;
}

void RenderSystem::updateMVP(size_t index, Transform& transform, CameraComponent& camera, Transform& cameraTransform){
    if (transform.billboard && !transform.fakeBillboard){

        Vector3 camPos = cameraTransform.worldPosition;

        if (transform.cylindricalBillboard)
            camPos.y = transform.worldPosition.y;

        Vector3 toCamera = camPos - transform.worldPosition;
        const float EPSILON = 1e-6f;

        if (toCamera.length() > EPSILON && toCamera.crossProduct(camera.worldUp).length() > EPSILON){ // check if not parallel
            Matrix4 m1 = Matrix4::lookAtMatrix(camPos, transform.worldPosition, camera.worldUp).inverse();

            Quaternion oldRotation = transform.rotation;

            if (m1.isValid()){
                transform.rotation.fromRotationMatrix(m1);
                transform.rotation = transform.rotation * transform.billboardRotation;
                if (transform.parent != NULL_ENTITY){
                    Transform* transformParent = scene->findComponent<Transform>(transform.parent);
                    if (transformParent){
                        transform.rotation = transformParent->worldRotation.inverse() * transform.rotation;
                    }
                }
            }

            if (transform.rotation != oldRotation){
                transform.needUpdate = true;

                std::vector<Entity> parentList;
                auto transforms = scene->getComponentArray<Transform>();
                for (int i = index; i < transforms->size(); i++){
                    Transform& childTransform = transforms->getComponentFromIndex(i);

                    // Finding childs
                    if (i > index){
                        if (std::find(parentList.begin(), parentList.end(), childTransform.parent) != parentList.end()){
                            childTransform.needUpdate = true;
                        }else{
                            break;
                        }
                    }

                    if (childTransform.needUpdate){
                        Entity entity = transforms->getEntity(i);
                        parentList.push_back(entity);
                        updateTransform(childTransform, entity);
                    }
                }
            }
        }

    }

    Matrix4 model = transform.modelMatrix;
    if (snapsTransforms(camera)){
        model = getSnappedModel(scene->getComponentArray<Transform>()->getEntity(index), transform, camera);
    }

    if (transform.billboard && transform.fakeBillboard){

        transform.modelViewProjectionMatrix = camera.projectionMatrix * getBillboardModelView(transform, model, camera.viewMatrix);

    }else{

        transform.modelViewProjectionMatrix = camera.viewProjectionMatrix * model;

    }

    if (isRenderingFlipped(camera)){
        // flip only the render matrix; camera.viewProjectionMatrix stays logical
        // (top-left screen origin) for frustum planes, rays and UI hit tests
        static const Matrix4 flipYMatrix = Matrix4::scaleMatrix(Vector3(1, -1, 1));
        transform.modelViewProjectionMatrix = flipYMatrix * transform.modelViewProjectionMatrix;
    }

    transform.distanceToCamera = (cameraTransform.worldPosition - transform.worldPosition).length();
}

uint16_t RenderSystem::getScenePipelines() const{
    // keeps the ones already baked, the destination can change back
    uint16_t pipelines = loadedPipelines;
    const bool bothTargets = Engine::canStackOffscreen();

    Entity mainCameraEntity = scene->getRenderCamera();
    auto cameras = scene->getComponentArray<CameraComponent>();

    for (int i = 0; i < cameras->size(); i++){
        CameraComponent& camera = cameras->getComponentFromIndex(i);
        Entity cameraEntity = cameras->getEntity(i);

        // no Transform means no pass
        if (!scene->findComponent<Transform>(cameraEntity))
            continue;

        // with an engine framebuffer (the editor) nothing draws to the swapchain
        if (cameraEntity == mainCameraEntity && !camera.renderToTexture && (!Engine::getFramebuffer() || bothTargets)){
            pipelines |= camera.depthTest ? PIP_DEFAULT : PIP_DEFAULT_NODEPTH;
        }

        // a reflection camera, waiting or not, takes only PIP_RTT_INVERT below
        if ((camera.renderToTexture && !camera.invertCulling) || Engine::getFramebuffer() || bothTargets || isFixedResolutionActive() || swapchainRedirect){
            pipelines |= camera.depthTest ? PIP_RTT : PIP_RTT_NODEPTH;
        }
    }

    // mirrors and probe capture render with reversed winding (see isRenderingFlipped)
    if (scene->getComponentArray<MirrorComponent>()->size() > 0 ||
            scene->getComponentArray<ReflectionProbeComponent>()->size() > 0){
        pipelines |= PIP_RTT_INVERT;
    }

    // and so does the mirrored camera of a reflecting water
    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++){
        if (waters->getComponentFromIndex(i).planarReflection){
            pipelines |= PIP_RTT_INVERT;
            break;
        }
    }

    return pipelines;
}

void RenderSystem::update(double dt){
    waitingTextures = false;

    if (paused) {
        return;
    }

    const double sceneDt = dt * scene->getTimeScale();

    // once a frame, as the MVPs bake its flip
    updateFixedResolution();

    spriteUpdates++;

    checkLightsAndShadow();

    // light types can change without adding or removing a light
    bool newOnlyDirectionalLights = hasLights && allLightsDirectional(scene);
    if (onlyDirectionalLights != newOnlyDirectionalLights){
        onlyDirectionalLights = newOnlyDirectionalLights;
        needReloadMeshes();
    }

    updateTransforms();

    auto transforms = scene->getComponentArray<Transform>();
    auto cameras = scene->getComponentArray<CameraComponent>();

    auto models = scene->getComponentArray<ModelComponent>();
    for (int i = 0; i < models->size(); i++) {
        ModelComponent& model = models->getComponentFromIndex(i);
        for (const ModelSkinBinding& binding : model.skinBindings) {
            MeshComponent* mesh = scene->findComponent<MeshComponent>(binding.mesh);
            SkinComponent* skin = scene->findComponent<SkinComponent>(binding.mesh);
            Transform* meshTransform = scene->findComponent<Transform>(binding.mesh);
            if (!mesh || !skin || !meshTransform)
                continue;

            // a soft body writes the posed vertices itself
            if (isSoftBodyMesh(binding.mesh)) {
                if (meshTransform->needUpdate) {
                    for (size_t b = 0; b < skin->bonesMatrix.size(); b++)
                        skin->bonesMatrix[b].identity();
                    skin->needUpdateBones = true;
                }
                continue;
            }

            bool dirty = meshTransform->needUpdate;
            for (Entity joint : binding.joints) {
                if (dirty)
                    break;
                Transform* jointTransform = scene->findComponent<Transform>(joint);
                dirty = jointTransform && jointTransform->needUpdate;
            }
            if (!dirty)
                continue;

            const Matrix4 inverseMeshTransform = meshTransform->modelMatrix.inverse();
            // Scale 0 makes this NaN; posing the skinned AABB with it trips setExtents.
            if (!inverseMeshTransform.isValid())
                continue;

            const size_t jointCount = std::min(binding.joints.size(), binding.inverseBindMatrices.size());
            for (size_t jointIndex = 0; jointIndex < jointCount &&
                    skin->bonesMatrix.validIndex(static_cast<int>(jointIndex)); jointIndex++) {
                Transform* jointTransform = scene->findComponent<Transform>(binding.joints[jointIndex]);
                if (jointTransform)
                    skin->bonesMatrix[jointIndex] = inverseMeshTransform * jointTransform->modelMatrix *
                        binding.inverseBindMatrices[jointIndex];
            }
            skin->needUpdateBones = true;
            mesh->needUpdateAABB = true;
        }
    }

    updateReflectionProbes(dt);

    // the pipeline mask below depends on the redirect
    updateSwapchainRedirect();

    Entity mainCameraEntity = scene->getRenderCamera();
    uint16_t pipelines = getScenePipelines();

    hasMultipleCameras = false;
    for (int i = 0; i < cameras->size(); i++){
        CameraComponent& camera = cameras->getComponentFromIndex(i);
        Entity cameraEntity = cameras->getEntity(i);
        Transform* cameraTransformPtr = scene->findComponent<Transform>(cameraEntity);
        if (!cameraTransformPtr)
            continue;
        Transform& cameraTransform = *cameraTransformPtr;

        if (camera.renderToTexture){
            // sync authored framebuffer settings (editor/serialized) into the live
            // framebuffer; recreate it when they change so edits take effect. A
            // non-positive size is ignored so an in-use framebuffer is never left
            // destroyed (meshes sampling an uncreated framebuffer would be invalid).
            bool validSize = camera.framebufferWidth > 0 && camera.framebufferHeight > 0;

            bool settingsChanged = validSize &&
                (camera.framebuffer->getWidth() != camera.framebufferWidth ||
                 camera.framebuffer->getHeight() != camera.framebufferHeight ||
                 camera.framebuffer->getMinFilter() != camera.framebufferFilter ||
                 camera.framebuffer->getMagFilter() != camera.framebufferFilter);

            if (settingsChanged){
                camera.framebuffer->setWidth(camera.framebufferWidth);
                camera.framebuffer->setHeight(camera.framebufferHeight);
                camera.framebuffer->setMinFilter(camera.framebufferFilter);
                camera.framebuffer->setMagFilter(camera.framebufferFilter);

                if (camera.framebuffer->isCreated()){
                    camera.framebuffer->destroy();
                }
            }

            bool created = false;
            if (!camera.framebuffer->isCreated() && validSize){
                camera.framebuffer->create();
                created = true;
            }

            // autoResize cameras derive clip/aspect from the framebuffer size;
            // reconcile on first creation and after any size change, otherwise the
            // camera keeps a stale (e.g. canvas) aspect and the RTT image is distorted
            if (settingsChanged || created){
                updateCameraSize(cameraEntity);
            }
        }

        if (camera.renderToTexture && cameraEntity != mainCameraEntity){
            hasMultipleCameras = true;
        }

        if (cameraTransform.needUpdate){
            camera.needUpdate = true;
        }

        // the pixels it snaps to move with the target size
        const bool isMain = (cameraEntity == mainCameraEntity);
        if (camera.snapToPixel || camera.snapTransformsToPixel || (isMain && fixedResBorder > 0)){
            const Vector2 target = getCameraTarget(camera, isMain);
            if (target != camera.snapTarget){
                camera.snapTarget = target;
                camera.needUpdate = true;
            }
        }
        // smooth scroll follows the view size and leaves other cameras
        if (isMain && fixedResBorder > 0){
            const Vector2 view(Engine::getViewRect().getWidth(), Engine::getViewRect().getHeight());
            if (view != smoothScrollView){
                smoothScrollView = view;
                camera.needUpdate = true;
            }
        }else if (camera.shownView != Vector4(1, 1, 0, 0)){
            camera.needUpdate = true;
        }
        
        if (camera.needUpdate){
            updateCamera(camera, cameraTransform);
        }
    }

    // drive mirror reflection cameras from the (now updated) main camera, so the
    // reflection passes render with current matrices in the draw step. This may
    // create reflection camera entities (reallocating the camera/transform arrays),
    // so fetch mainCamera/mainCameraTransform references AFTER it returns.
    updateMirrors(mainCameraEntity);

    // the rest of the frame is built from the main camera view
    CameraComponent* mainCameraPtr = scene->findComponent<CameraComponent>(mainCameraEntity);
    Transform* mainCameraTransformPtr = scene->findComponent<Transform>(mainCameraEntity);
    if (!mainCameraPtr || !mainCameraTransformPtr)
        return;

    CameraComponent& mainCamera = *mainCameraPtr;
    Transform& mainCameraTransform = *mainCameraTransformPtr;
    fadeEyePosition = mainCameraTransform.worldPosition;

    updateMainLodView(mainCamera, mainCameraTransform);
    if (mainCamera.needUpdate){
        instanceViewsDirty = true;
    }

    // while extra cameras render, draw() rewrites the shared MVP and sky matrices
    // per camera; removing the last of them (a mirror, a reflection probe) would
    // otherwise leave the scene on that camera's view until something turns dirty
    bool multiCameraDraw = hasMultipleCameras || hasReflectionProbes;
    if (lastMultiCameraDraw && !multiCameraDraw){
        mainCamera.needUpdate = true;
    }
    lastMultiCameraDraw = multiCameraDraw;

    // the batch order is baked into the shared render arrays, so a mode change has to
    // rebuild them from the authored instances and points
    bool batchSort = sortsByDistance(mainCamera);
    bool batchSortChanged = batchSort != lastBatchSort;
    lastBatchSort = batchSort;

    // levels exist only while the scene switch is on, so a change builds or frees them
    bool meshLodToggled = scene->isMeshLodEnabled() != lastMeshLodEnabled;
    lastMeshLodEnabled = scene->isMeshLodEnabled();

    // the destination is baked into the pipelines at load, so a scene entering a stack
    // (or fixed resolution switching) reloads the first time, with the new set
    if (pipelines != loadedPipelines){
        loadedPipelines = pipelines;

        needReloadMeshes();
        needReloadUIs();
        needReloadPoints();
        needReloadLines();
        needReloadSky();
        needReloadWater();
    }

    selectLights(mainCamera, mainCameraTransform.worldPosition, (float)dt);
    int numLights = (int)activeLights.size();
    loadLights(numLights);
    updateSpotMaskAtlas(numLights);
    loadLights2D();
    loadAndProcessFog();

    auto skys = scene->getComponentArray<SkyComponent>();
    bool newHasIBL = false;
    skyCaptureElapsed += (float)dt;
    if (skys->size() > 0){
        SkyComponent& sky = skys->getComponentFromIndex(0);
        Entity entity = skys->getEntity(0);
        if (mainCamera.needUpdate || sky.needUpdateSky){
            if (!hasMultipleCameras){
                updateSkyViewProjection(sky, mainCamera);
            }
        }

        if (sky.needUpdateTexture){
            if (sky.texture.empty()){
                sky.needReload = true;
            }
            if (!sky.visible || !isLoading(sky.texture)){
                sky.texture.releaseShown();
            }
            // texture changed: IBL environment maps must be regenerated (or destroyed)
            sky.needUpdateEnvironment = true;
        }

        // generate IBL maps before loadSky uploads (and releases) the texture pixels
        if (Engine::isViewLoaded()){
            updateSkyEnvironment(sky);
        }

        if (sky.loaded && sky.needReload){
            destroySky(entity, sky);
        }
        if (!sky.loadCalled){
            loadSky(entity, sky, pipelines);
        }

        // a shader sky has its maps from its first capture, black until then
        newHasIBL = sky.envMapsLoaded || isSkyCaptured(sky);
    }

    if (hasIBL != newHasIBL){
        hasIBL = newHasIBL;
        needReloadMeshes();
    }

    // before the meshes, so they reload with depth shaders in this same frame
    bool newHasWaterDepth = false;
    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++){
        WaterComponent& water = waters->getComponentFromIndex(i);
        Entity entity = waters->getEntity(i);
        Transform* transform = scene->findComponent<Transform>(entity);
        if (!transform)
            continue;

        if (water.depthEffects){
            newHasWaterDepth = true;
        }
        updateWater(entity, water, *transform, pipelines, sceneDt);
    }
    // the passes load first, so the meshes know whether to build depth shaders for them
    if (wantsPostProcess(mainCamera)){
        loadPostProcess();
    }else{
        // rebuilt by the update that wants it again, so a draw never runs a stale chain
        postProcessLoaded = false;
        postProcessNeedsDepth = false;
    }
    newHasWaterDepth = newHasWaterDepth || !sceneDepthReaders.empty() || postProcessNeedsDepth;

    if (hasWaterDepth != newHasWaterDepth){
        hasWaterDepth = newHasWaterDepth;
        needReloadMeshes();
    }

    updateWaterExclusions();

    // without depth, shadows or water every pass draws settled sprites from their copies,
    // which need no MVP; other cameras and probes update it for their own passes
    const bool settledWithoutMVP = !mainCamera.depthTest && !hasShadows && waters->size() == 0;
    // once that changes, the MVP they went without is updated before a pass reads it
    const bool settledMVPStale = settledSkippedMVP && !settledWithoutMVP;
    settledSkippedMVP = settledWithoutMVP;
    auto meshes = scene->getComponentArray<MeshComponent>();

    for (int i = 0; i < transforms->size(); i++){
        Transform& transform = transforms->getComponentFromIndex(i);

        Entity entity = transforms->getEntity(i);

        // a settled sprite only follows its transform, so one made a billboard or given a projective
        // matrix is drawn from its mesh again
        if ((transform.billboard || (transform.needUpdate && !hasAffineModel(transform))) && isSpriteSettled(entity)){
            unsettleSprite(entity);
        }
        if (isSpriteSettled(entity)){
            if (!settledWithoutMVP && !hasMultipleCameras && (settledMVPStale || mainCamera.needUpdate || transform.needUpdate)){
                updateMVP(i, transform, mainCamera, mainCameraTransform);
            }
            if (transform.needUpdate){
                const int settled = settledIndex(entity);
                SettledSprite& sprite = settledSprites[settled];
                SettledBounds& bounds = settledBounds[settled];
                placeSettledSprite(sprite, bounds, transform);
                // meshes seldom move in their array, so the last index is tried before a lookup
                if (sprite.meshIndex >= meshes->size() || meshes->getEntity(sprite.meshIndex) != entity){
                    sprite.meshIndex = meshes->getIndex(entity);
                }
                // the moved vertices give the box modelMatrix * mesh.aabb would
                meshes->getComponentFromIndex(sprite.meshIndex).worldAABB.setExtents(
                    bounds.lo[0], bounds.lo[1], bounds.lo[2], bounds.hi[0], bounds.hi[1], bounds.hi[2]);
            }
            clearTransformChange(transform);
            continue;
        }

        Signature signature = scene->getSignature(entity);

        if (signature.test(scene->getComponentId<MeshComponent>())){
            MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);

            TerrainComponent* terrain = findComponent<TerrainComponent>(scene, entity, signature);

            auto offsetReach = [&](){ return meshOffsetReach(mesh); };

            InstancedMeshComponent* instmesh = findComponent<InstancedMeshComponent>(scene, entity, signature);
            if (instmesh){
                const float cullNear = instanceCullNear(*instmesh);
                if (instmesh->distanceFade || cullNear > 0.0f){
                    // The range is a model-space distance, so the eye moves into that space
                    // instead: scaling the range into world space breaks on a scaled mesh.
                    const Matrix4 inverseModel = transform.modelMatrix.inverse();
                    instmesh->fadeEyeLocal = inverseModel.isValid() ?
                        (inverseModel * fadeEyePosition) : fadeEyePosition;
                }

                bool sortTransparentInstances = mesh.transparent && batchSort;

                const float cullEnd = instanceFadeCullEnd(*instmesh, mesh, *scene);
                // redone only once the eye moves past the slack the lists were cut with
                const float eyeDx = instmesh->fadeEyeLocal.x - instmesh->lastFadeCullEye.x;
                const float eyeDz = instmesh->fadeEyeLocal.z - instmesh->lastFadeCullEye.z;
                const bool eyeMoved = eyeDx * eyeDx + eyeDz * eyeDz > instmesh->lastCullSlack * instmesh->lastCullSlack;
                const bool fadeSelectionChanged = cullEnd != instmesh->lastFadeCullEnd || cullNear != instmesh->lastCullNear ||
                    ((cullEnd >= 0.0f || cullNear > 0.0f) && eyeMoved);
                bool instancesNeedUpdate = instmesh->needUpdateInstances || mesh.needUpdateAABB ||
                    batchSortChanged || fadeSelectionChanged || mesh.transparent != instmesh->viewSettings.transparent;

                if (instancesNeedUpdate && !instmesh->instancedBillboard){
                    updateInstancedMesh(*instmesh, mesh, transform, mainCamera);
                }

                // billboards face the camera, so like a transparent sort they follow it every move
                const bool followsCamera = sortTransparentInstances || instmesh->instancedBillboard;
                if (instancesNeedUpdate || ((mainCamera.needUpdate || transform.needUpdate) && followsCamera)){
                    // All cameras reuse the main camera's instance order.
                    if (instmesh->instancedBillboard){
                        updateInstancedMesh(*instmesh, mesh, transform, mainCamera);
                    }
                    if (sortTransparentInstances){
                        sortInstancedMesh(*instmesh, mesh, transform, mainCamera, mainCameraTransform);
                    }
                }

                instmesh->needUpdateInstances = false;

                InstanceViewSettings viewSettings = {instmesh->cullInstances, mesh.castShadows, mesh.lodEnabled,
                    mesh.lodBias, instmesh->cullDistance, instmesh->gpuCulling, mesh.transparent, offsetReach()};
                const bool settingsChanged = viewSettings != instmesh->viewSettings;
                if (instmesh->needUpdateBuffer || settingsChanged)
                    instmesh->gpuCullingFailed = false;
                if (transform.needUpdate || settingsChanged){
                    instmesh->viewSettings = viewSettings;
                    instanceViewsDirty = true;
                }
            }

            if (meshLodToggled && mesh.loadCalled && !mesh.needReload){
                updateMeshLods(entity, mesh, true);
            }else if (lastMeshLodEnabled && mesh.loaded && !mesh.needReload){
                for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
                    if (isMeshLodPending(mesh.submeshes[s])){
                        updateMeshLods(entity, mesh, false);
                        break;
                    }
                }
            }

            if (terrain && mesh.numSubmeshes > 1){
                for (unsigned int s = 1; s < mesh.numSubmeshes; s++){
                    const bool materialOutOfSync = mesh.submeshes[s].material != mesh.submeshes[0].material;
                    if (materialOutOfSync){
                        mesh.submeshes[s].material = mesh.submeshes[0].material;
                    }
                    if (mesh.submeshes[0].needUpdateTexture || materialOutOfSync){
                        mesh.submeshes[s].needUpdateTexture = true;
                    }
                }
            }

            // in the last frame; the others load as if they were new
            auto wasOnScreen = [&](){
                return wasVisible(transform) && (hasMultipleCameras || (hasShadows && mesh.castShadows) ||
                    !cullsBatch(mesh, instmesh) || isInsideCamera(mainCamera, mesh.worldAABB));
            };

            bool expectedTransparent = false;
            for (int s = 0; s < mesh.numSubmeshes; s++){
                const MaterialAlphaMode alphaMode = mesh.submeshes[s].material.alphaMode;
                const bool loading = mesh.loaded && !mesh.needReload && mesh.submeshes[s].shader && waitsTextures(mesh.submeshes[s]) &&
                    !areTexturesReady(mesh.submeshes[s].material, mesh.submeshes[s].shader->shaderData, terrain != NULL);
                // instances have their own rects, already of the new one
                if (loading && (!wasOnScreen() || (instmesh && mesh.submeshes[s].hasTextureRect))){
                    mesh.submeshes[s].hideUntilTexture = true;
                }
                const bool alphaBlend = loading ? mesh.submeshes[s].alphaBlend : usesAlphaBlend(mesh.submeshes[s].material);
                expectedTransparent = expectedTransparent || alphaBlend;

                if (mesh.submeshes[s].alphaBlend != alphaBlend){
                    mesh.needReload = true;
                }

                // Explicit alpha modes own the derived shadow-cutout state. AUTO
                // remains the compatibility path for setCastShadowsWithTexture().
                if (alphaMode != MaterialAlphaMode::AUTO){
                    const bool expectedTextureShadow = alphaMode == MaterialAlphaMode::MASK;
                    if (mesh.submeshes[s].textureShadow != expectedTextureShadow){
                        mesh.submeshes[s].textureShadow = expectedTextureShadow;
                        mesh.needReload = true;
                    }
                }

                // Alpha mode can be changed directly by scripts/generated code, so
                // shader variant reconciliation must not depend on a texture update.
                const bool shaderAlphaMask = (mesh.submeshes[s].shaderProperties & (1u << 24)) != 0;
                const bool shaderAlphaOpaque = (mesh.submeshes[s].shaderProperties & (1u << 25)) != 0;
                if (shaderAlphaMask != (alphaMode == MaterialAlphaMode::MASK) ||
                    shaderAlphaOpaque != (alphaMode == MaterialAlphaMode::ALPHA_OPAQUE)) {
                    mesh.needReload = true;
                }

                // A layer gains or loses its own surface from the editor, a script or an AI
                // action, and only a reload can swap the terrain variant that reads it
                if (terrain){
                    const bool shaderTerrainSurface = (mesh.submeshes[s].shaderProperties & (1u << 27)) != 0;
                    const bool shaderTerrainIndex = (mesh.submeshes[s].shaderProperties & ((uint64_t)1 << 32)) != 0; // 'Tmi'
                    const bool terrainSurface = hasTerrainSurfaceLayers(*terrain);
                    if (shaderTerrainSurface != terrainSurface ||
                        shaderTerrainIndex != (terrainSurface && hasTerrainMaterialIndex(*terrain))){
                        mesh.needReload = true;
                    }
                    // the first blend map brings texture coordinates
                    if (terrain->needUpdateTexture && changesVariant(mesh, s, terrain)){
                        mesh.needReload = true;
                    }
                }

                // Texture edits only rebind the color pass, but they select the G-buffer variant
                if (scene->isSSREnabled() && mesh.submeshes[s].gbufferShader){
                    const Material& material = mesh.submeshes[s].material;
                    const bool uv1 = (mesh.submeshes[s].shaderProperties & (1u << 1)) != 0; // 'Uv1'
                    const bool uv2 = (mesh.submeshes[s].shaderProperties & (1u << 2)) != 0; // 'Uv2'
                    const uint32_t textureProperties = ShaderPool::getGBufferMeshProperties(hasTexture(material.baseColorTexture), false, false, false, false, false, false, false,
                            hasTexture(material.metallicRoughnessTexture), false, !terrain && uv1 && hasTexture(material.occlusionTexture), uv2 && material.occlusionTexCoord == 1);
                    const uint32_t textureBits = (1u << 0) | (1u << 8) | (1u << 10) | (1u << 11); // Bct Mrt Occ Ou2
                    if ((mesh.submeshes[s].gbufferShaderProperties & textureBits) != textureProperties){
                        mesh.needReload = true;
                    }
                }

                // a recreated framebuffer is new for every pass
                if (!mesh.submeshes[s].needUpdateTexture && checkPBRFrabebufferUpdate(mesh.submeshes[s].material)){
                    mesh.submeshes[s].needUpdateTexture = true;
                }

                if (mesh.submeshes[s].needUpdateTexture){
                    if (terrain){
                        transform.needUpdate = true;
                    }
                    if (mesh.submeshes[s].textureShadow || (mesh.submeshes[s].depthShader && !mesh.submeshes[s].depthShader->shaderData.textureParameters.empty())){
                        mesh.submeshes[s].needUpdateDepthTexture = true;
                    }
                    if (mesh.submeshes[s].gbufferShader){
                        mesh.submeshes[s].needUpdateGBufferTexture = true;
                    }
                    if (changesVariant(mesh, s, terrain)){
                        mesh.needReload = true;
                    }
                    // also what no pass draws
                    if (mesh.loaded && !mesh.needReload && !loading && waitsTextures(mesh.submeshes[s])){
                        updateMaterialTextures(mesh, mesh.submeshes[s], terrain != NULL);
                    }
                }
            }

            if (mesh.autoTransparency && mesh.transparent != expectedTransparent){
                mesh.needReload = true;
            }

            if (mesh.loaded && mesh.needReload){
                destroyMesh(entity, mesh);
            }
            if (!mesh.loadCalled){
                loadMesh(entity, mesh, pipelines, instmesh, terrain);
            }
            for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
                if (mesh.submeshes[s].hasTextureRect && !mesh.submeshes[s].needUpdateTexture){
                    mesh.submeshes[s].shownRect = mesh.submeshes[s].textureRect;
                }
            }
            if (mesh.needUpdateAABB || transform.needUpdate){
                updateMeshBounds(entity, signature, mesh, transform, instmesh != nullptr);
                mesh.needUpdateAABB = false;
                // chooses its patches again, which reach as far
                if (terrain){
                    transform.needUpdate = true;
                }
            }

            settleSprite(entity, signature, mesh, transform);
        }else if (signature.test(scene->getComponentId<UIComponent>())){
            UIComponent& ui = scene->getComponent<UIComponent>(entity);

            bool isText = false;
            if (signature.test(scene->getComponentId<TextComponent>())){
                isText = true;
            }

            if (ui.needUpdateTexture){
                if (!isLoading(ui.texture)){
                    ui.texture.releaseShown();
                }else if (ui.loaded && !isText && !wasVisible(transform)){
                    ui.needReload = true;
                }
                uint32_t textureProperty = isText ? (1 << 1) : (1 << 0); // 'Ftx' for texts, 'Tex' otherwise
                if (hasTexture(ui.texture)){
                    if (!(ui.shaderProperties & textureProperty)){
                        ui.needReload = true;
                    }
                }else{
                    if (ui.shaderProperties & textureProperty){
                        ui.needReload = true;
                    }
                }
            }

            if (ui.loaded && ui.needReload){
                destroyUI(entity, ui);
            }
            if (!ui.loadCalled){
                loadUI(entity, ui, pipelines, isText);
            }
            if (ui.needUpdateAABB || transform.needUpdate){
                ui.worldAABB = transform.modelMatrix * ui.aabb;
                ui.needUpdateAABB = false;
            }
        }else if (signature.test(scene->getComponentId<PointsComponent>())){
            PointsComponent& points = scene->getComponent<PointsComponent>(entity);

            if (points.needUpdateTexture){
                // points have their own rects, already of the new one
                if (!isLoading(points.texture)){
                    points.texture.releaseShown();
                }else if (points.loaded && (points.hasTextureRect || !wasVisible(transform))){
                    points.needReload = true;
                }
                if (hasTexture(points.texture)){
                    if (!(points.shaderProperties & (1 << 0))){ // not 'Tex'
                        points.needReload = true;
                    }
                }else{
                    if (points.shaderProperties & (1 << 0)){ // 'Tex'
                        points.needReload = true;
                    }
                }
            }

            if (points.transparent != points.pipelineTransparent){
                points.needReload = true;
            }

            if (points.loaded && points.needReload){
                destroyPoints(entity, points);
            }
            if (!points.loadCalled){
                loadPoints(entity, points, pipelines);
            }

            const bool sortTransparentPoints = points.transparent && batchSort;
            const bool resort = sortTransparentPoints && (mainCamera.needUpdate || transform.needUpdate);
            if (batchSortChanged || (resort && !points.motions.empty())){
                points.needUpdate = true;
            }

            if (points.needUpdate){
                points.needMotionDispatch = !points.motions.empty() &&
                    points.motions.size() == points.points.size() && !points.motionFailed;
                if (!points.needMotionDispatch){
                    points.gpuMotionActive = false;
                    if (pointComputes.erase(entity))
                        points.render.replaceVertexBuffer(points.buffer.getRender(), points.buffer.getRender());
                    updatePoints(points, transform, mainCamera, mainCameraTransform);
                }
            }

            // CPU points share one upload across cameras. Compute points are
            // sorted in preparePointMotion before any camera draws.
            if (!points.needMotionDispatch && sortTransparentPoints && (points.needUpdate || resort)){
                sortPoints(points, transform, mainCamera, mainCameraTransform);
            }

            if (points.loaded){
                points.needUpdate = false;
            }
        }else if (signature.test(scene->getComponentId<LinesComponent>())){
            LinesComponent& lines = scene->getComponent<LinesComponent>(entity);
            if (lines.loaded && lines.needReload){
                destroyLines(entity, lines);
            }
            if (!lines.loadCalled){
                loadLines(entity, lines, pipelines);
            }

        }else if (signature.test(scene->getComponentId<LightComponent>())){
            LightComponent& light = scene->getComponent<LightComponent>(entity);

            if (mainCamera.needUpdate || transform.needUpdate || light.needUpdateShadowCamera){
                // need to be updated ONLY for main camera
                updateLightFromScene(light, transform, mainCamera, mainCameraTransform);

                light.needUpdateShadowCamera = false;
                instanceViewsDirty = true;
            }
        }

        if (mainCamera.needUpdate || transform.needUpdate){

            // per camera in draw; billboards face the main one for shadows
            if (!hasMultipleCameras || transform.billboard){
                updateMVP(i, transform, mainCamera, mainCameraTransform);
            }

            // its bounds were taken before it turned
            if (transform.billboard && !transform.fakeBillboard && signature.test(scene->getComponentId<MeshComponent>())){
                MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
                updateMeshBounds(entity, signature, mesh, transform, findComponent<InstancedMeshComponent>(scene, entity, signature) != nullptr);
            }

            // Select the main camera's CDLOD cut (view 0) once per frame. The shadow
            // maps and the render-to-texture cameras select their own during draw().
            if (signature.test(scene->getComponentId<TerrainComponent>()) && signature.test(scene->getComponentId<MeshComponent>())){
                TerrainComponent& terrain = scene->getComponent<TerrainComponent>(entity);

                updateTerrain(terrain, scene->getComponent<MeshComponent>(entity), transform, mainCamera, mainCameraTransform, 0);
            }
            
            if (signature.test(scene->getComponentId<SoundComponent>())){
                SoundComponent& audio = scene->getComponent<SoundComponent>(entity);

                audio.needUpdate = true;
            }

        }

        if (transform.needUpdate){

            if (signature.test(scene->getComponentId<ModelComponent>())){
                ModelComponent& model = scene->getComponent<ModelComponent>(entity);

                model.inverseDerivedTransform = transform.modelMatrix.inverse();
            }

            if (signature.test(scene->getComponentId<Bone2DComponent>())){
                bones2DMoved = true;
            }
            if (signature.test(scene->getComponentId<Skin2DComponent>())){
                scene->getComponent<Skin2DComponent>(entity).needUpdatePose = true;
            }

            if (signature.test(scene->getComponentId<BoneComponent>())){
                BoneComponent& bone = scene->getComponent<BoneComponent>(entity);

                if (bone.model != NULL_ENTITY && bone.index >= 0){
                    ModelComponent* model = scene->findComponent<ModelComponent>(bone.model);

                    if (model && model->skinBindings.empty()) {
                        Matrix4 skinning = model->inverseDerivedTransform * transform.modelMatrix * bone.offsetMatrix;

                        auto updateDrivenMesh = [&](Entity meshEntity) {
                            MeshComponent* drivenMesh = scene->findComponent<MeshComponent>(meshEntity);
                            SkinComponent* skin = scene->findComponent<SkinComponent>(meshEntity);
                            if (!drivenMesh || !skin || !skin->bonesMatrix.validIndex(bone.index))
                                return;
                            skin->bonesMatrix[bone.index] = skinning;
                            skin->needUpdateBones = true;
                            drivenMesh->needUpdateAABB = true;
                        };

                        // Single-mesh / flattened models keep their skinned geometry on the model
                        // entity's own mesh. Multi-node skinned models split each mesh node into a
                        // child entity (each with its own MeshComponent), so the same bone must drive
                        // every child mesh that shares this skeleton.
                        // A moved bone changes the skinned bounds, so flag the driven mesh(es)
                        // for a world-AABB rebuild. Bones are processed after their mesh in this
                        // loop, so this takes effect next frame with the fresh bonesMatrix.
                        updateDrivenMesh(bone.model);

                        for (auto const& meshNode : model->meshNodesMapping){
                            updateDrivenMesh(meshNode.second);
                        }
                    }
                }
            }

        }

        clearTransformChange(transform);
    }

    updateSkins2D();

    for (int i = 0; i < cameras->size(); i++){
        CameraComponent& camera = cameras->getComponentFromIndex(i);
        if (camera.needUpdate){
            camera.needUpdate = false;
        }
    }

    if (!animationPaused){
        animationTime += sceneDt;
    }
    scene->updateShaderParameters(sceneDt, animationPaused);

    updateWaterShores(dt, mainCameraTransform);
    updateWaterWakes(sceneDt, mainCamera, mainCameraTransform);

    processLights(numLights, mainCamera, mainCameraTransform);
    if (hasLights2D){
        processLights2D();
    }

    // build the merged occluder segment list once per frame (world transforms are
    // final here); draw() uploads it at most once, even when the same scene is
    // drawn multiple times per frame (e.g. open as a tab AND layered as a child scene)
    if (hasShadows2D && hasShadow2DAtlas){
        occluder2DVertexCount = buildOccluder2DSegments();
        occluder2DNeedUpdateBuffer = (occluder2DVertexCount > 0);
    }else{
        occluder2DVertexCount = 0;
        occluder2DNeedUpdateBuffer = false;
    }
}

bool RenderSystem::isClusteredLightingActive() const{
    return clustersActive;
}

void RenderSystem::prepareClusters(CameraComponent& camera, const Vector3& eye){
    if (!hasLights || clusterFailed || camera.type == CameraType::CAMERA_UI ||
        !ComputeRender::isSupported() || !TextureRender::supportsStorageImage(ColorFormat::RGBA) ||
        !camera.viewProjectionMatrix.isValid()) return;

    auto lights = scene->getComponentArray<LightComponent>();
    if (lights->size() <= activeLights.size()) return;

    // Keep the regular slots (including their shadow maps and spot masks) intact.
    std::vector<std::pair<float, size_t>> candidates;
    for (size_t i = 0; i < lights->size(); ++i){
        if (std::binary_search(activeLights.begin(), activeLights.end(), i)) continue;
        const auto& light = lights->getComponentFromIndex(i);
        if (light.type == LightType::DIRECTIONAL || light.intensity <= 0 || light.range <= 0 ||
            !std::isfinite(light.range) || (light.type == LightType::SPOT && !light.spotMask.empty())) continue;
        auto transform = scene->findComponent<Transform>(lights->getEntity(i));
        if (!transform || !isInsideCamera(camera, transform->worldPosition, light.range)) continue;
        float score = eye.squaredDistance(transform->worldPosition);
        // Match the 10% distance preference of the standard slots. Component
        // indices can change when lights are removed, so remember entity IDs.
        if (std::binary_search(previousClusterLights.begin(), previousClusterLights.end(), lights->getEntity(i)))
            score *= 0.81f;
        candidates.emplace_back(score, i);
    }
    if (candidates.empty()) return;

    const bool perspective = camera.type == CameraType::CAMERA_PERSPECTIVE;
    const float nearClip = perspective ? std::max(camera.nearClip, 0.001f) : camera.nearClip;
    const float farClip = camera.farClip == 0 ? nearClip + 1000.f : camera.farClip;
    if (farClip <= nearClip) return;

    if (!clusterReady){
        auto result = requestCompute(ShaderType::CLUSTER_LIGHTS);
        if (result.state == ResourceLoadState::Loading || result.state == ResourceLoadState::NotStarted) return;
        clusterReady = result.state == ResourceLoadState::Finished && clusterProgram.create(result.data) &&
            clusterMask.createStorageImage("Cluster lights", 16, 9 * 16, ColorFormat::RGBA) &&
            clusterData.createDynamicTexture("Cluster light data", 32, 3) && clusterData.isCreated();
        clusterFailed = !clusterReady;
        if (!clusterReady) return;
    }

    const size_t count = std::min<size_t>(32, candidates.size());
    std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end());
    previousClusterLights.clear();
    for (size_t j = 0; j < count; ++j){
        const size_t index = candidates[j].second;
        previousClusterLights.push_back(lights->getEntity(index));
        const auto& light = lights->getComponentFromIndex(index);
        const auto& pos = scene->findComponent<Transform>(lights->getEntity(index))->worldPosition;
        clusterLights.table.positionRange[j] = Vector4(pos, light.range);
        clusterLights.table.radianceOuter[j] = Vector4(light.color * light.intensity, light.type == LightType::SPOT ? light.outerConeCos : -2.f);
        clusterLights.table.directionInner[j] = Vector4(light.worldDirection, light.innerConeCos);
    }

    std::sort(previousClusterLights.begin(), previousClusterLights.end());
    // Share the three RGBA32F rows across all lit draws in this view.
    clusterData.updateTexture(&clusterLights.table, sizeof(clusterLights.table));

    // Use the same world-to-clip rows in both stages, independent of framebuffer origin.
    auto row = [](const Matrix4& matrix, int i){
        return Vector4(matrix[0][i], matrix[1][i], matrix[2][i], matrix[3][i]);
    };
    clusterLights.clipX = row(camera.viewProjectionMatrix, 0);
    clusterLights.clipY = row(camera.viewProjectionMatrix, 1);
    clusterLights.clipW = row(camera.viewProjectionMatrix, 3);
    clusterLights.depth = row(camera.viewMatrix, 2) * -1.f;
    const float scale = 16.f / (perspective ? std::log2(farClip / nearClip) : farClip - nearClip);
    clusterLights.params = Vector4(nearClip, scale, perspective ? 1.f : 0.f, float(count));
    // Only the prefix through positionRange is needed for sphere tests.
    clustersActive = clusterProgram.dispatch(2, 3, 4, {},
        {{"u_fs_clusters", &clusterLights, offsetof(ClusterLights, table) + sizeof(clusterLights.table.positionRange)}}, {{"masks", &clusterMask}});
    if (!clustersActive){
        clusterLights.params.w = 0;
        clusterFailed = true;
    }
}

void RenderSystem::draw(){
    clustersActive = false;
    clusterLights.params = Vector4(0.f);
    for (auto& entry : instanceComputes){
        auto& buffers = *entry.second;
        buffers.occluded = false;
        if (buffers.color){
            const auto* instances = scene->findComponent<InstancedMeshComponent>(entry.first);
            if (!instances || !instances->occlusionCulling || !instances->gpuCulling ||
                (buffers.color->failed && instances->needUpdateBuffer)) buffers.color.reset();
        }
    }
    ++froxelDraw;
    preparePointMotion();

    // sokol takes one image update per frame
    auto waters = scene->getComponentArray<WaterComponent>();
    for (int i = 0; i < waters->size(); i++){
        WaterComponent& water = waters->getComponentFromIndex(i);
        updateSpectrumTexture(water);
        updateShoreTexture(water);
        if (!water.wakeNeedUpload) continue;
        auto map = wakeMaps.find(waters->getEntity(i));
        if (map != wakeMaps.end()){
            if (!map->second->submit(wakeProgram, water)){
                Log::warn("Water wake compute failed, using CPU wakes");
                wakeFailed = true;
                wakeMaps.clear();
            }
        }else if (water.wakeTexture.isCreated()){
            water.wakeTexture.updateTexture(water.wakeTexels.data(), water.wakeTexels.size());
        }
        water.wakeNeedUpload = false;
    }

    std::priority_queue<TransparentRenderData, std::vector<TransparentRenderData>, TransparentRenderComparison> transparentRenders;
    // drawn before the water, which covers them
    decltype(transparentRenders) behindWaterRenders;

    auto transforms = scene->getComponentArray<Transform>();
    auto cameras = scene->getComponentArray<CameraComponent>();

    updateShadowBindings();
    updateAllTerrainRenderTextures();
    Entity mainCameraEntity = scene->getRenderCamera();
    updateShadowReceivers(scene->findComponent<CameraComponent>(mainCameraEntity));
    if (CameraComponent* mainCamera = scene->findComponent<CameraComponent>(mainCameraEntity)){
        if (Transform* mainCameraTransform = scene->findComponent<Transform>(mainCameraEntity)){
            buildInstanceViews(*mainCamera, *mainCameraTransform);
            // a hill behind the camera casts into its view
            if (hasShadows) updateGeometryBuffers(TERRAIN_SHADOW_VIEW, mainCamera, mainCameraTransform);
        }
    }
    updateGeometryBuffers();
    updateInstanceBuffers();
    updateSkinBuffers();

    // shadow maps are fitted to the main camera, so effect functions see it there too
    if (CameraComponent* effectCamera = scene->findComponent<CameraComponent>(mainCameraEntity)){
        if (Transform* effectTransform = scene->findComponent<Transform>(mainCameraEntity)){
            setEffectView(mainCameraEntity, *effectCamera, *effectTransform);
        }
    }

    //---------Depth shader----------
    if (hasShadows){
        auto lights = scene->getComponentArray<LightComponent>();
        auto meshes = scene->getComponentArray<MeshComponent>();

        // a projective slot has its own culled instance view; point faces draw everything
        auto drawShadowCasters = [&](LightComponent& light, int cameraIndex, PipelineType pipelineType, int instanceView){
            const LodView shadowLod = (instanceView >= 0) ? shadowLodView(light, cameraIndex, instanceView - 1) : LodView();
            const LodView* lodView = (instanceView >= 0) ? &shadowLod : nullptr;

            CameraComponent* receiverCamera = scene->findComponent<CameraComponent>(mainCameraEntity);
            const bool directional = light.type == LightType::DIRECTIONAL;
            const ShadowReceivers& receivers = shadowReceivers[directional ? light.shadowMapIndex + cameraIndex : 0];

            // billboard shadows face the light or the main camera
            const Matrix4& lightView = light.cameras[cameraIndex].lightViewMatrix;
            const Matrix4 lightViewInverse = lightView.inverse();
            const Matrix4 cameraViewInverse = receiverCamera ? receiverCamera->viewMatrix.inverse() : Matrix4();

            for (int i = 0; i < meshes->size(); i++){
                MeshComponent& mesh = meshes->getComponentFromIndex(i);
                Entity entity = meshes->getEntity(i);
                Signature signature = scene->getSignature(entity);
                Transform* transform = findComponent<Transform>(scene, entity, signature);

                // engine-only layers, such as editor gizmos, cast none
                if (!transform || !transform->visibleInHierarchy || !(transform->layersInHierarchy & DEFAULT_CULL_MASK)){
                    continue;
                }

                InstancedMeshComponent* instmesh = findComponent<InstancedMeshComponent>(scene, entity, signature);
                TerrainComponent* terrain = findComponent<TerrainComponent>(scene, entity, signature);
                TilemapComponent* tilemap = findComponent<TilemapComponent>(scene, entity, signature);

                if (directional && !transform->billboard && cullsBatch(mesh, instmesh) &&
                        !isInsidePlanes(receivers.planes, receivers.count, mesh.worldAABB)){
                    continue;
                }

                // a turning billboard already faces the main camera
                Matrix4 modelMatrix = transform->modelMatrix;
                if (transform->billboard && mesh.shadowsBillboard){
                    modelMatrix = lightViewInverse * getBillboardModelView(*transform, modelMatrix, lightView);
                }else if (transform->billboard && transform->fakeBillboard && receiverCamera){
                    modelMatrix = cameraViewInverse * getBillboardModelView(*transform, modelMatrix, receiverCamera->viewMatrix);
                }

                const Matrix4& lightVP = light.cameras[cameraIndex].lightViewProjectionMatrix;
                const Vector4 nearClamp(directional ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f);
                vs_depth_t vsDepthParams = {modelMatrix, lightVP, lightVP * modelMatrix, Vector4(), nearClamp, transform->normalMatrix};

                drawMeshDepth(
                    mesh,
                    *transform,
                    light.cameras[cameraIndex].nearFar.y,
                    light.cameras[cameraIndex].frustumPlanes,
                    vsDepthParams,
                    instmesh,
                    terrain,
                    tilemap,
                    false,
                    pipelineType,
                    instanceView,
                    lodView);
            }
        };

        // All projective slots share one pass: clear once, then viewport/scissor per slot.
        bool projectivePassStarted = false;
        for (size_t l = 0; l < lights->size(); l++){
            LightComponent& light = lights->getComponentFromIndex(l);
            if (light.type == LightType::POINT ||
                light.intensity <= 0 || !light.shadows ||
                light.shadowMapIndex < 0 || !hasShadowAtlas){
                continue;
            }

            int numShadowCameras =
                (light.type == LightType::DIRECTIONAL) ? (int)getShadowCascades(light) : 1;
            for (int c = 0; c < numShadowCameras; c++){
                int slotIndex = light.shadowMapIndex +
                    ((light.type == LightType::DIRECTIONAL) ? c : 0);
                if (slotIndex < 0 || slotIndex >= shadowAtlasUsedSlots){
                    continue;
                }

                if (!projectivePassStarted){
                    shadowAtlasPassRender.setClearDepth(1.0f);
                    shadowAtlasPassRender.startRenderPass(&shadowAtlasFramebuffer);
                    projectivePassStarted = true;
                }

                Rect slotRect = getShadowAtlasSlotRect(slotIndex);
                shadowAtlasPassRender.applyViewport(slotRect);
                shadowAtlasPassRender.applyScissor(slotRect);
                passResolution = Vector2(slotRect.getWidth(), slotRect.getHeight());
                drawShadowCasters(light, c, PIP_SHADOW_DEPTH, 1 + slotIndex);
            }
        }
        if (projectivePassStarted){
            shadowAtlasPassRender.endRenderPass();
        }

        // Point shadows keep the packed-color depth per-face pass (PIP_DEPTH).
        bool pointAtlasSlotWritten = false;
        for (size_t l = 0; l < lights->size(); l++){
            LightComponent& light = lights->getComponentFromIndex(l);
            if (light.type != LightType::POINT ||
                light.intensity <= 0 || !light.shadows ||
                light.shadowMapIndex < 0 || !hasShadowPointAtlas){
                continue;
            }

            for (int c = 0; c < SHADOW_CUBE_FACES; c++){
                int slotIndex = light.shadowMapIndex + c;
                if (slotIndex < 0 || slotIndex >= MAX_POINT_SHADOW_ATLAS_SLOTS){
                    continue;
                }

                if (!pointAtlasSlotWritten){
                    shadowPointAtlasPassRender.setClearColor(Vector4(1.0, 1.0, 1.0, 1.0));
                }else{
                    shadowPointAtlasPassRender.setLoadActionLoad();
                }

                Rect slotRect = getShadowPointAtlasSlotRect(slotIndex);
                shadowPointAtlasPassRender.startRenderPass(&shadowPointAtlasFramebuffer);
                shadowPointAtlasPassRender.applyViewport(slotRect);
                shadowPointAtlasPassRender.applyScissor(slotRect);
                pointAtlasSlotWritten = true;

                passResolution = Vector2(slotRect.getWidth(), slotRect.getHeight());
                drawShadowCasters(light, c, PIP_DEPTH, -1);
                shadowPointAtlasPassRender.endRenderPass();
            }
        }
    }

    //---------2D light shadow pass (1D polar rows)----------
    if (hasShadows2D && hasShadow2DAtlas){
        if (occluder2DVertexCount > 0 && (!occluder2DLoaded || occluder2DVertexCount > occluder2DBufferCapacity)){
            unsigned int capacity = std::max(occluder2DVertexCount * 2u, 256u);
            loadOccluder2DPass(capacity);
        }

        bool drawSegments = occluder2DLoaded && occluder2DVertexCount > 0;

        if (drawSegments && occluder2DNeedUpdateBuffer){
            // The first draw consumes the world-space segments prepared in update().
            occluder2DBuffer.setData((unsigned char*)occluder2DSegments.data(), occluder2DSegments.size() * sizeof(float));
            occluder2DBuffer.getRender()->updateBuffer(occluder2DBuffer.getSize(), occluder2DBuffer.getData());
            occluder2DNeedUpdateBuffer = false;
        }

        // rows are rendered (or at least cleared) every frame even with zero
        // segments: the rows are in light-relative polar space, so stale contents
        // would make old shadows follow the light around
        auto lights2d = scene->getComponentArray<Light2DComponent>();
        bool atlasRowWritten = false;

        for (int l = 0; l < numLights2D; l++){
            Light2DComponent& light = lights2d->getComponentFromIndex(l);
            if (!light.shadows || light.shadowMapIndex < 0 || light.intensity <= 0){
                continue;
            }
            Entity entity = lights2d->getEntity(l);
            Transform* lightTransform = scene->findComponent<Transform>(entity);
            if (!lightTransform){
                continue;
            }

            // first row of the frame clears the whole atlas to white (= far/unoccluded)
            if (!atlasRowWritten){
                shadow2DAtlasPassRender.setClearColor(Vector4(1.0, 1.0, 1.0, 1.0));
            }else{
                shadow2DAtlasPassRender.setLoadActionLoad();
            }
            Rect rowRect(0.0f, (float)light.shadowMapIndex, (float)shadow2DAtlasWidth, 1.0f);
            shadow2DAtlasPassRender.startRenderPass(&shadow2DAtlasFramebuffer);
            shadow2DAtlasPassRender.applyViewport(rowRect);
            shadow2DAtlasPassRender.applyScissor(rowRect);
            atlasRowWritten = true;

            if (drawSegments && occluder2DRender.beginDraw(PIP_DEPTH)){
                vs_shadow2d_t shadow2dParams;
                shadow2dParams.lightPos_range = Vector4(
                    lightTransform->worldPosition.x, lightTransform->worldPosition.y,
                    0.0f, std::max(light.range, 0.001f));

                // three passes at NDC x offsets -2/0/+2 so segments crossing the
                // theta = +-pi seam rasterize on both ends of the row
                for (int k = -1; k <= 1; k++){
                    shadow2dParams.offset = Vector4(2.0f * (float)k, 0.0f, 0.0f, 0.0f);
                    occluder2DRender.applyUniformBlock(shadow2DSlotParams, sizeof(vs_shadow2d_t), &shadow2dParams);
                    occluder2DRender.draw(0, occluder2DVertexCount, 1);
                }
            }

            shadow2DAtlasPassRender.endRenderPass();
        }
    }

    // the sky every pass draws this frame, and its lighting when it changed
    auto skys = scene->getComponentArray<SkyComponent>();
    if (skys->size() > 0){
        SkyComponent& sky = skys->getComponentFromIndex(0);
        updateSkyParams(sky);
        captureSky(sky);
    }
    updateFogSky();

    // Runtime-captured probes share a strict budget: one cubemap face total per
    // frame. Static probes without an authored cubemap capture once; dynamic
    // probes follow their configured update policy.
    refreshPartialProbes();
    renderReflectionProbeCapture();
    filterReflectionProbes();

    // assigns each rendering camera its own terrain CDLOD view slot this frame:
    // main camera = 0 (selected in update()), each render-to-texture camera = one after
    // the shadow maps'; cameras past the cap reuse the main view
    int terrainViewCounter = TERRAIN_SHADOW_VIEW;

    // render-to-texture cameras first, so the main camera samples this frame's reflections
    std::vector<int> cameraOrder;
    for (int i = 0; i < cameras->size(); i++){
        if (cameras->getEntity(i) != mainCameraEntity){
            cameraOrder.push_back(i);
        }
    }
    if (cameras->hasEntity(mainCameraEntity)){
        cameraOrder.push_back((int)cameras->getIndex(mainCameraEntity));
    }

    const fs_lighting_t mainLighting = fs_lighting;
    for (int i : cameraOrder){
        Entity cameraEntity = cameras->getEntity(i);
        CameraComponent& camera = cameras->getComponentFromIndex(i);
        Transform* cameraTransformPtr = scene->findComponent<Transform>(cameraEntity);
        if (!cameraTransformPtr)
            continue;
        Transform& cameraTransform = *cameraTransformPtr;

        bool isMainCamera = (cameraEntity == mainCameraEntity);

        if (!isMainCamera && !camera.renderToTexture){
            continue; // camera is not used
        }

        fs_lighting = mainLighting;
        if (!isMainCamera){
            applyViewLights(&camera, cameraTransform.worldPosition);
        }

        // effect functions see this camera, with its own view parameters
        setEffectView(cameraEntity, camera, cameraTransform);

        int terrainView = 0;
        if (!isMainCamera){
            terrainViewCounter++;
            terrainView = (terrainViewCounter < MAX_TERRAIN_VIEWS) ? terrainViewCounter : 0;
            if (terrainView) updateGeometryBuffers(terrainView, &camera, &cameraTransform);
        }

        depthPrePassRendered = false;
        currentSceneDepthTexture = NULL;
        currentSceneCopy = NULL;

        // Screen-space reflections (main camera only). The G-buffer geometry pass runs
        // FIRST so GTAO can share its depth (a single geometry pre-pass feeds both
        // effects). Further below the opaque color pass is redirected into an offscreen
        // buffer, then renderSSR() marches the G-buffer and composites reflections to the
        // real destination: a framebuffer (editor / render-to-texture / fixed resolution)
        // or the swapchain in exported builds (see updateSwapchainRedirect).
        // Fixed game resolution (main scene main camera only): the color pass is
        // redirected into fixedResFramebuffer at the scene's fixed size, and
        // renderFixedResolutionBlit() upscales it to the view rect afterwards.
        const bool useFixedRes = isMainCamera && !camera.renderToTexture && isFixedResolutionActive();

        // the size the color pass draws at, which the screen-space passes take
        unsigned int targetWidth = (unsigned int)Engine::getViewRect().getWidth();
        unsigned int targetHeight = (unsigned int)Engine::getViewRect().getHeight();
        if (useFixedRes){
            targetWidth = fixedResWidth;
            targetHeight = fixedResHeight;
        }else if (camera.renderToTexture){
            targetWidth = camera.framebuffer->getWidth();
            targetHeight = camera.framebuffer->getHeight();
        }
        const bool snapVertices = camera.snapVerticesToPixel && targetWidth > 0 && targetHeight > 0;
        pixelSnap = Vector4((float)targetWidth, (float)targetHeight, snapVertices ? 1.0f : 0.0f, isRenderingFlipped(camera) ? 1.0f : 0.0f);

        bool useSSR = false;
        FramebufferRender* ssrDestination = nullptr;
        if (isMainCamera && scene->isSSREnabled() && (Engine::getFramebuffer() || camera.renderToTexture || useFixedRes || swapchainRedirect)){
            loadSSR();
            if (ssrLoaded && ensureSSRFramebuffers(targetWidth, targetHeight) && ensureGBufferFramebuffer(targetWidth, targetHeight)){
                renderGBufferPass(camera);
                useSSR = true;
            }
        }

        // User post-process chain: like SSR it needs the scene color offscreen, so it
        // follows the same destination-capture rule. Main scene only: its last pass
        // writes every pixel, so a layer scene would erase the scene below it.
        bool usePostProcess = false;
        bool useBloom = false;
        bool useToneMapping = false;
        FramebufferRender* postDestination = nullptr;
        if (isMainCamera && !scene->isBloomEnabled() && bloomLevels > 0){
            destroyBloomFramebuffers();
        }
        // the passes as update loaded them, before the meshes picked their depth shaders
        if (isMainCamera && wantsPostProcess(camera)
                && (Engine::getFramebuffer() || camera.renderToTexture || useFixedRes || swapchainRedirect)){
            // only a swapchain destination ends the chain with a blit
            bool needsBlit = !(Engine::getFramebuffer() || camera.renderToTexture || useFixedRes);
            if (needsBlit){
                loadBlit();
            }
            if (!needsBlit || blitLoaded){
                usePostProcess = preparePostProcess(targetWidth, targetHeight, useBloom, useToneMapping);
            }
        }

        // Screen-space AO is produced once for the main camera before its color pass.
        // When SSR is active its G-buffer already holds the camera depth (color[0]), so
        // GTAO reuses it instead of running a second geometry pre-pass. Other cameras
        // sample empty white (AO = 1) so their USE_GTAO meshes are unaffected.
        currentGTAOTexture = &emptyWhite;
        if (isMainCamera && scene->isGTAOEnabled()){
            TextureRender* sharedDepth = useSSR ? &gbufferFramebuffer.getRender().getColorAttachmentTexture(0) : nullptr;
            renderGTAO(camera, sharedDepth);
        }else if (isMainCamera && gtaoFramebuffer.isCreated()){
            // switched off, so its buffers go
            gtaoFramebuffer.destroy();
            gtaoBlurFramebuffer.destroy();
            gtaoBlurImage.destroyTexture();
            gtaoWidth = 0;
            gtaoHeight = 0;
        }

        // scene depth from the SSR G-buffer, a pre-pass already drawn or its own pre-pass
        if (isMainCamera && hasWaterDepth){
            if (useSSR){
                currentSceneDepthTexture = &gbufferFramebuffer.getRender().getColorAttachmentTexture(0);
            }else{
                if (!depthPrePassRendered && ensureDepthPrePassFramebuffer(targetWidth, targetHeight)){
                    renderDepthPrePass(camera);
                }
                if (depthPrePassRendered){
                    currentSceneDepthTexture = &depthPrePassFramebuffer.getRender().getColorTexture();
                }
            }
        }
        clusterLights.params.w = 0;
        if (isMainCamera && scene->isClusteredLighting()){
            prepareClusters(camera, cameraTransform.worldPosition);
        }
        if (isMainCamera && (useSSR || depthPrePassRendered)){
            // Both sources store packed depth in color attachment zero. Hi-Z
            // tiles and projected bounds use its resolution, even when scaled.
            Framebuffer& source = useSSR ? gbufferFramebuffer : depthPrePassFramebuffer;
            cullOccludedInstances(camera, &source.getRender().getColorAttachmentTexture(0),
                                  source.getWidth(), source.getHeight());
        }
        // the SSR G-buffer has the depth, or nothing reads it
        if (isMainCamera && depthPrePassFramebuffer.isCreated() && (useSSR || (!scene->isGTAOEnabled() && !hasWaterDepth))){
            depthPrePassFramebuffer.destroy();
        }

        // SSR, post-process and fixed resolution draw into buffers of their own
        currentTarget = NULL;
        if (!useSSR && !usePostProcess && !useFixedRes){
            currentTarget = camera.renderToTexture ? camera.framebuffer : Engine::getFramebuffer();
        }

        // the waters this pass draws: transparencies across them go before them, the rest after
        std::vector<WaterRenderData> passWaters;
        std::vector<TransparentRenderData> afterWaterRenders; // in submission order
        bool refractingWater = false;
        for (int w = 0; w < waters->size(); w++){
            Entity waterEntity = waters->getEntity(w);
            WaterComponent& water = waters->getComponentFromIndex(w);
            Transform* waterTransform = scene->findComponent<Transform>(waterEntity);
            // a water cannot sample its own reflection while rendering it
            if (!water.loaded || water.needReload || !waterTransform || !isVisibleTo(*waterTransform, camera) ||
                    getMirrorCamera(waterEntity) == cameraEntity || !isInsideCamera(camera, water.worldAABB) ||
                    samplesTarget(currentTarget, water.normalTexture) || samplesTarget(currentTarget, water.foamTexture) ||
                    samplesTarget(currentTarget, water.shaderTextures, water.shaderRender.get()))
                continue;

            const Vector3& eye = cameraTransform.worldPosition;
            const bool eyeAbove = eye.y > waterTransform->worldPosition.y + getWaterSurfaceOffset(water, eye.x, eye.z).y;
            passWaters.push_back({waterEntity, &water, waterTransform, eyeAbove});
            refractingWater = refractingWater || water.refraction;
        }

        // the water the main camera is inside of, even with its surface out of view
        WaterComponent* underwater = (isMainCamera && !disableUnderwater) ? findUnderwater(cameraTransform.worldPosition, camera.cullMask) : NULL;
        // not through a fade that samples what the pass draws into
        const bool fades = underwater && loadUnderwater(*underwater) &&
            !samplesTarget(currentTarget, underwater->shaderTextures, underwater->underwaterShader.get());
        currentUnderwater = fades ? underwater : NULL;
        if (isMainCamera && froxelReady) drawFroxels(cameraEntity, camera);

        // the buffer update redirected the frame into, also when its effect was turned off since
        const bool useSceneTarget = isMainCamera && swapchainRedirect && !useSSR && !usePostProcess
                && !camera.renderToTexture && swapchainRedirect->isCreated();

        // whether this camera's color pass targets an offscreen framebuffer
        // (selects PIP_RTT pipelines and flipped rendering on GL)
        bool offscreenTarget = camera.renderToTexture || Engine::getFramebuffer() || useFixedRes || useSSR || usePostProcess || useSceneTarget;
        PipelineType colorPip = colorPipeline(camera, offscreenTarget);
        bool distanceSort = sortsByDistance(camera);

        // a mesh sampling the scene draws after a copy of it
        bool sceneColorMeshes = false;
        for (Entity reader : sceneColorReaders){
            const Transform* readerTransform = scene->findComponent<Transform>(reader);
            const MeshComponent* readerMesh = scene->findComponent<MeshComponent>(reader);
            if (!readerTransform || !readerMesh || !isVisibleTo(*readerTransform, camera))
                continue;
            const InstancedMeshComponent* readerInstances = scene->findComponent<InstancedMeshComponent>(reader);
            sceneColorMeshes = sceneColorMeshes || !cullsBatch(*readerMesh, readerInstances) || isInsideCamera(camera, readerMesh->worldAABB);
        }

        // the main camera copies its scene before the water: refraction and the underwater fade
        // sample the copy, and SSR composites into it first so the reflections stay under the water
        bool copyScene = isMainCamera && offscreenTarget && (refractingWater || currentUnderwater || (useSSR && !passWaters.empty()) || sceneColorMeshes);
        if (copyScene){
            loadBlit();
            copyScene = blitLoaded;
        }
        // the pass after the copy continues on this depth
        camera.render.setStoreDepth(copyScene);

        if (Engine::getMainScene() == scene || camera.renderToTexture){
            camera.render.setClearColor(scene->getBackgroundColor());
        } else {
            // When drawing a scene as an Engine layer, don't clear the color buffer.
            // Otherwise a scene that was previously the main scene would keep clearing
            // and hide the main scene when reused as a layer.
            camera.render.setLoadActionLoad();
        }

        // the space the UI scissor lives in
        Rect colorPassViewport;
        // the offscreen framebuffer the pass draws into, null for the swapchain
        Framebuffer* colorTarget = nullptr;

        if (useSSR || usePostProcess){
            // capture the real destination for the composite / post-process chain, then
            // redirect the scene into the offscreen color buffer
            FramebufferRender* destination = nullptr;
            if (camera.renderToTexture){
                if (!camera.framebuffer->isCreated()){
                    camera.framebuffer->create();
                }
                destination = &camera.framebuffer->getRender();
            }else if (useFixedRes){
                destination = &fixedResFramebuffer.getRender();
            }else if (Engine::getFramebuffer()){
                if (!Engine::getFramebuffer()->isCreated()){
                    Engine::getFramebuffer()->create();
                }
                destination = &Engine::getFramebuffer()->getRender();
            }

            // the chain samples its input, so whatever runs before it writes the first
            // ping-pong buffer and the chain writes the real destination
            if (usePostProcess){
                postDestination = destination;
                ssrDestination = &postProcessFramebuffer[0].getRender();
            }else{
                ssrDestination = destination;
            }

            if (useSSR){
                colorPassViewport = Rect(0, 0, (float)ssrWidth, (float)ssrHeight);
                colorTarget = &sceneColorFramebuffer;
            }else{
                colorPassViewport = Rect(0, 0, (float)postProcessWidth, (float)postProcessHeight);
                colorTarget = &postProcessFramebuffer[0];
            }
            camera.render.startRenderPass(&colorTarget->getRender());
            camera.render.applyViewport(colorPassViewport);
        }else if (useFixedRes){
            // full offscreen target; letterbox/upscale happens in the blit pass
            colorPassViewport = Rect(0, 0, (float)fixedResWidth, (float)fixedResHeight);
            colorTarget = &fixedResFramebuffer;
            camera.render.startRenderPass(&fixedResFramebuffer.getRender());
        }else if (!camera.renderToTexture){
            colorPassViewport = Engine::getViewRect();
            if (Engine::getFramebuffer()){
                if (!Engine::getFramebuffer()->isCreated()){
                    Engine::getFramebuffer()->create();
                }
                colorTarget = Engine::getFramebuffer();
                camera.render.startRenderPass(&Engine::getFramebuffer()->getRender());
            }else if (useSceneTarget){
                // presented by a blit once the pass is done
                colorPassViewport = Rect(0, 0, (float)swapchainRedirect->getWidth(), (float)swapchainRedirect->getHeight());
                colorTarget = swapchainRedirect;
                camera.render.startRenderPass(&swapchainRedirect->getRender());
            }else{
                camera.render.startRenderPass();
            }
            camera.render.applyViewport(colorPassViewport);
        }else{
            if (!camera.framebuffer->isCreated()){
                camera.framebuffer->create();
            }
            colorPassViewport = Rect(0, 0, (float)camera.framebuffer->getWidth(), (float)camera.framebuffer->getHeight());
            colorTarget = camera.framebuffer;
            camera.render.startRenderPass(&camera.framebuffer->getRender());
        }

        passResolution = Vector2(colorPassViewport.getWidth(), colorPassViewport.getHeight());
        // a flipped or offset color target dithers the pixels the depth passes do
        effectView.ditherOrigin = Vector2(colorPassViewport.getX(),
            colorPassViewport.getY() + (isRenderingFlipped(camera) ? colorPassViewport.getHeight() : 0.0f));
        // GTAO maps onto this pass; update() skips paused frames
        const float passWidth = colorPassViewport.getWidth();
        const float passHeight = colorPassViewport.getHeight();
        fs_lighting.viewportInfo = Vector4(passWidth > 0.0f ? 1.0f / passWidth : 0.0f, passHeight > 0.0f ? 1.0f / passHeight : 0.0f,
                                           (isMainCamera && scene->isGTAODebug()) ? 1.0f : 0.0f, isRenderingFlipped(camera) ? 1.0f : 0.0f);
        // bars are centered: same origin from the top or bottom
        fs_lighting.viewportOrigin.x = colorPassViewport.getX();
        fs_lighting.viewportOrigin.y = colorPassViewport.getY();


        //---------Draw opaque meshes and UI----------
        bool hasActiveScissor = false;
        Rect activeScissor;

        // only the main camera has a culled instance view and detail levels
        const int instanceView = isMainCamera ? 0 : -1;
        const LodView* lodView = isMainCamera ? &mainLodView : nullptr;

        const bool depthPrepass = isMainCamera && camera.depthTest && scene->isDepthPrepassEnabled();

        // left out by another camera: no MVP, unless children need it
        auto updatePassMVP = [&](int index, Transform& transform, bool uiLayout){
            if ((hasMultipleCameras || hasReflectionProbes) && (isMainCamera || transform.billboard || uiLayout || isVisibleTo(transform, camera))){
                updateMVP(index, transform, camera, cameraTransform);
            }
        };

        // a 3D pass draws opaque meshes nearest first so early depth rejects what nearer
        // surfaces cover; a 2D pass keeps the transform order, which is its layering, and
        // only lists them for the depth prepass
        std::vector<OpaqueRenderData> opaqueRenders;
        if (distanceSort || depthPrepass){
            for (int i = 0; i < transforms->size(); i++){
                Transform& transform = transforms->getComponentFromIndex(i);
                Entity entity = transforms->getEntity(i);
                Signature signature = scene->getSignature(entity);

                if (!signature.test(scene->getComponentId<MeshComponent>()) || signature.test(scene->getComponentId<CameraComponent>())){
                    continue;
                }

                updatePassMVP(i, transform, false);

                MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
                if (!isVisibleTo(transform, camera)){
                    continue;
                }

                InstancedMeshComponent* instmesh = findComponent<InstancedMeshComponent>(scene, entity, signature);
                TerrainComponent* terrain = findComponent<TerrainComponent>(scene, entity, signature);
                TilemapComponent* tilemap = findComponent<TilemapComponent>(scene, entity, signature);

                if (!mesh.transparent && !mesh.readsSceneColor && !mesh.readsSceneDepth){
                    // culled before the sort
                    if (cullsBatch(mesh, instmesh) && !isInsideCamera(camera, mesh.worldAABB))
                        continue;
                    const float distance = mesh.worldAABB.isNull() ? 0.0f : mesh.worldAABB.squaredDistance(cameraTransform.worldPosition);
                    opaqueRenders.push_back({entity, &mesh, instmesh, terrain, tilemap, &transform, distance, opaqueSortKey(mesh, distance, colorPip)});
                }else if (distanceSort){
                    auto& renders = isBehindWater(passWaters, mesh.worldAABB) ? behindWaterRenders : transparentRenders;
                    // bounds center; a billboard's bounds don't turn with it
                    const Vector3 center = transform.billboard ? transform.worldPosition : meshBoundsCenter(mesh, transform);
                    renders.push({TransparentRenderType::MESH, entity, &mesh, nullptr, instmesh, terrain, tilemap, &transform, viewDepth(camera, center, mesh.sortOffset), i});
                }
            }

            if (distanceSort){
                std::sort(opaqueRenders.begin(), opaqueRenders.end(), [](const OpaqueRenderData& a, const OpaqueRenderData& b){
                    if (a.sortKey != b.sortKey)
                        return a.sortKey < b.sortKey;
                    return a.distanceToCamera < b.distanceToCamera;
                });
            }
        }

        // the same draws, depth only, with the color pass's own MVP
        if (depthPrepass){
            const PipelineType prepassPip = offscreenTarget ? PIP_ZPREPASS_RTT : PIP_ZPREPASS;
            Matrix4 renderVP = camera.viewProjectionMatrix;
            if (isRenderingFlipped(camera)){
                renderVP = Matrix4::scaleMatrix(Vector3(1, -1, 1)) * renderVP;
            }
            for (const OpaqueRenderData& opaque : opaqueRenders){
                vs_depth_t params = {opaque.transform->modelMatrix, renderVP, opaque.transform->modelViewProjectionMatrix, pixelSnap, Vector4(), opaque.transform->normalMatrix};
                drawMeshDepth(*opaque.mesh, *opaque.transform, camera.farClip, camera.frustumPlanes, params, opaque.instmesh, opaque.terrain, opaque.tilemap, true, prepassPip, instanceView, lodView);
            }
        }

        //---------Draw sky----------
        auto skys = scene->getComponentArray<SkyComponent>();
        if (skys->size() > 0){
            SkyComponent& sky = skys->getComponentFromIndex(0);
            Entity entity = skys->getEntity(0);
            if (sky.visible && !samplesTarget(currentTarget, sky.shaderTextures, sky.shaderRender.get())){
                if (hasMultipleCameras || hasReflectionProbes){
                    updateSkyViewProjection(sky, camera);
                }

                drawSky(sky, colorPip);
            }
        }

        spriteBatch.active = true;
        spriteBatch.previous = nullptr;
        spriteBatch.depthPrepass = depthPrepass;
        spriteBatch.pipType = colorPip;
        spriteBatch.camera = &camera;
        spriteBatch.cameraTransform = &cameraTransform;
        // settled sprites keep their culling while the passes have the same planes
        if (spriteBatch.frustum == 0 || camera.farClip != spriteBatch.farClip ||
                std::memcmp(camera.frustumPlanes, spriteBatch.frustumPlanes, sizeof(spriteBatch.frustumPlanes)) != 0){
            std::copy(camera.frustumPlanes, camera.frustumPlanes + 6, spriteBatch.frustumPlanes);
            spriteBatch.farClip = camera.farClip;
            spriteBatch.frustum++;
            updateAxisPlanes(camera);
        }

        if (distanceSort){
            for (const OpaqueRenderData& opaque : opaqueRenders){
                drawMesh(opaque.entity, *opaque.mesh, *opaque.transform, camera, cameraTransform, colorPip, opaque.instmesh, opaque.terrain, opaque.tilemap, terrainView, instanceView, lodView);
            }
        }

        // the scene copy; SSR and the underwater fade replace the pass
        CameraRender* passRender = &camera.render;
        bool sceneCopied = false;
        auto takeSceneCopy = [&](){
            sceneCopied = true;
            flushSpriteBatch();
            // ended first, passes can't nest
            camera.render.endRenderPass();
            const bool copied = ensureSceneCopyFramebuffer(colorTarget->getWidth(), colorTarget->getHeight());
            if (copied){
                if (useSSR){
                    renderSSR(camera, &sceneCopyFramebuffer.getRender());
                }else{
                    renderSceneCopy(colorTarget);
                }

                // centered view rects, equal gaps above and below
                const float copyWidth = (float)colorTarget->getWidth();
                const float copyHeight = (float)colorTarget->getHeight();
                currentSceneCopy = &sceneCopyFramebuffer.getRender().getColorTexture();
                currentSceneCopyRect = Vector4(colorPassViewport.getX() / copyWidth, colorPassViewport.getY() / copyHeight,
                        colorPassViewport.getWidth() / copyWidth, colorPassViewport.getHeight() / copyHeight);
                effectView.sceneRect = currentSceneCopyRect;
            }

            passRender = &resumePassRender;
            // kept for another copy between scene readers
            resumePassRender.setStoreDepth(passWaters.size() > 1 || (!passWaters.empty() && sceneColorMeshes));
            resumePassRender.startRenderPass(&colorTarget->getRender());
            resumePassRender.applyViewport(colorPassViewport);
            if (copied){
                if (currentUnderwater){
                    drawUnderwater(*currentUnderwater, camera, cameraTransform);
                }else if (useSSR){
                    drawBlit(&sceneCopyFramebuffer.getRender().getColorTexture(), PIP_RTT_NODEPTH, false);
                }
            }
        };

        // a new copy for what was drawn after the last one
        bool copyOutdated = false;
        bool waterSinceCopy = false;
        auto refreshSceneCopy = [&](){
            resumePassRender.endRenderPass();
            renderSceneCopy(colorTarget);
            resumePassRender.startRenderPass(&colorTarget->getRender());
            resumePassRender.applyViewport(colorPassViewport);
            copyOutdated = false;
            waterSinceCopy = false;
        };

        // in transform order, the order the batch keeps
        const bool drawSettled = !distanceSort && !depthPrepass && passWaters.empty();

        for (int i = 0; i < transforms->size(); i++){
            Transform& transform = transforms->getComponentFromIndex(i);
            Entity entity = transforms->getEntity(i);

            const int settled = drawSettled ? settledIndex(entity) : -1;
            if (settled >= 0){
                if (isVisibleTo(transform, camera)){
                    drawSettledSprite(settled, i, transform);
                }
                continue;
            }

            Signature signature = scene->getSignature(entity);

            if (signature.test(scene->getComponentId<CameraComponent>())){
                continue;
            }

            if (distanceSort && signature.test(scene->getComponentId<MeshComponent>())){
                continue; // drawn above
            }

            const bool uiLayout = signature.test(scene->getComponentId<UILayoutComponent>());
            updatePassMVP(i, transform, uiLayout);

            // apply scissor on UI
            if (uiLayout){
                UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);

                Rect parentScissor;
                bool parentScissorActive = false;

                if (transform.parent != NULL_ENTITY){
                    Signature parentSignature = scene->getSignature(transform.parent);
                    if (parentSignature.test(scene->getComponentId<UILayoutComponent>())){
                        UILayoutComponent& parentLayout = scene->getComponent<UILayoutComponent>(transform.parent);

                        parentScissorActive = parentLayout.scissorActive;
                        parentScissor = parentLayout.scissor;

                        // the content stops at the bars
                        ScrollViewComponent* view = findComponent<ScrollViewComponent>(scene, transform.parent, parentSignature);
                        if (view && entity != view->verticalBar && entity != view->horizontalBar)
                            parentScissor = view->scissor;
                    }
                }

                // recomputed every pass, so children never get a stale rect
                layout.scissorActive = false;

                bool inheritsScissor = parentScissorActive && !layout.ignoreScissor;
                bool clippedAway = false;

                if (inheritsScissor){
                    layout.scissor = parentScissor;
                    layout.scissorActive = true;

                    if (parentScissor.getWidth() <= 0 || parentScissor.getHeight() <= 0){
                        // sokol widens a scissor to 1x1 on Metal, Vulkan and WebGPU, so an
                        // empty rect would leak a pixel: skip the draw instead
                        clippedAway = true;
                    }else{
                        flushSpriteBatch();
                        camera.render.applyScissor(parentScissor);

                        hasActiveScissor = true;
                        activeScissor = parentScissor;
                    }
                }

                // a scroll view clips without an image too
                ScrollViewComponent* view = findComponent<ScrollViewComponent>(scene, entity, signature);
                const ImageComponent* image = findComponent<ImageComponent>(scene, entity, signature);
                // buttons do not clip their label to the patch margins
                if (view || (image && !signature.test(scene->getComponentId<ButtonComponent>()))){
                    PatchBorder border = image ? image->getPatchBorder() : PatchBorder();
                    layout.scissor = getScissorRect(layout, border, transform, colorPassViewport);
                    // applied or not: a clipped away element still passes the empty rect down
                    if (inheritsScissor){
                        layout.scissor.fitOnRect(parentScissor);
                    }
                    layout.scissorActive = true;

                    if (view){
                        const Vector2 bars = scene->getSystem<UISystem>()->getScrollBarsSize(*view);
                        border.right += bars.x;
                        border.bottom += bars.y;
                        view->scissor = getCoveredPixels(getScissorRect(layout, border, transform, colorPassViewport).fitOnRect(layout.scissor));
                    }
                }

                if (clippedAway)
                    continue;
            }

            if (signature.test(scene->getComponentId<MeshComponent>())){
                MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);

                if (isVisibleTo(transform, camera)){

                    // All cameras reuse the instance order uploaded before the first pass.
                    InstancedMeshComponent* instmesh = findComponent<InstancedMeshComponent>(scene, entity, signature);

                    // Each camera's terrain cut is uploaded before its first pass.
                    TerrainComponent* terrain = findComponent<TerrainComponent>(scene, entity, signature);

                    // chunk bounds are view-independent, so every camera reuses the
                    // ones refreshed in update()
                    TilemapComponent* tilemap = findComponent<TilemapComponent>(scene, entity, signature);

                    // a transparency on the eye's side of a water waits for it
                    if (mesh.transparent && !passWaters.empty() && !isBehindWater(passWaters, mesh.worldAABB)){
                        afterWaterRenders.push_back({TransparentRenderType::MESH, entity, &mesh, nullptr, instmesh, terrain, tilemap, &transform, 0.0f, i});
                    }else{
                        if (mesh.readsSceneColor && copyScene && !sceneCopied){
                            takeSceneCopy();
                        }
                        drawMesh(entity, mesh, transform, camera, cameraTransform, colorPip, instmesh, terrain, tilemap, terrainView, instanceView, lodView);
                    }
                }

            }else if (signature.test(scene->getComponentId<UIComponent>())){
                UIComponent& ui = scene->getComponent<UIComponent>(entity);

                if (isVisibleTo(transform, camera) && !samplesTarget(currentTarget, ui.texture) && !samplesTarget(currentTarget, ui.shaderTextures, ui.shaderRender.get())){
                    // a transparency too, but the fade of an eye inside a water covers it
                    if (!passWaters.empty() && !currentUnderwater && !isBehindWater(passWaters, ui.worldAABB)){
                        afterWaterRenders.push_back({TransparentRenderType::UI, entity, nullptr, nullptr, nullptr, nullptr, nullptr, &transform, 0.0f, i, hasActiveScissor ? activeScissor : colorPassViewport});
                    }else{
                        drawUI(ui, transform, colorPip, findComponent<TextComponent>(scene, entity, signature));
                    }
                }

            }else if (signature.test(scene->getComponentId<PointsComponent>())){
                PointsComponent& points = scene->getComponent<PointsComponent>(entity);

                // All cameras reuse the main camera's point order.
                if (isVisibleTo(transform, camera) && !samplesTarget(currentTarget, points.texture) && !samplesTarget(currentTarget, points.shaderTextures, points.shaderRender.get())){
                    if (!points.transparent){
                        drawPoints(points, transform, camera, cameraTransform, colorPip);
                    }else{
                        const bool behindWater = !passWaters.empty() && isBehindWater(passWaters, transform.modelMatrix * points.aabb);
                        // the emitter, as the bounds of live points move every frame
                        const float depth = distanceSort ? viewDepth(camera, transform.worldPosition, 0.0f) : 0.0f;
                        const TransparentRenderData renderData = {TransparentRenderType::POINTS, entity, nullptr, &points, nullptr, nullptr, nullptr, &transform, depth, i};
                        if (distanceSort){
                            auto& renders = behindWater ? behindWaterRenders : transparentRenders;
                            renders.push(renderData);
                        }else if (!behindWater && !passWaters.empty()){
                            afterWaterRenders.push_back(renderData);
                        }else{
                            drawPoints(points, transform, camera, cameraTransform, colorPip);
                        }
                    }
                }

            }else if (signature.test(scene->getComponentId<LinesComponent>())){
                LinesComponent& lines = scene->getComponent<LinesComponent>(entity);

                if (isVisibleTo(transform, camera) && !samplesTarget(currentTarget, lines.shaderTextures, lines.shaderRender.get()))
                    drawLines(lines, transform, cameraTransform, colorPip);

            }

            if (hasActiveScissor){
                flushSpriteBatch();
                // screen pixels would overflow an offscreen SSR / post-process attachment
                camera.render.applyScissor(colorPassViewport);
                hasActiveScissor = false;
            }
        }

        // drawn after the copy a mesh took
        copyOutdated = currentSceneCopy != NULL;

        auto drawTransparent = [&](const TransparentRenderData& renderData){
            if (renderData.type == TransparentRenderType::MESH){
                // scene readers share a copy, renewed after a water
                if (renderData.mesh->readsSceneColor && copyScene){
                    if (!sceneCopied){
                        takeSceneCopy();
                    }else if (waterSinceCopy){
                        refreshSceneCopy();
                    }
                }
                drawMesh(renderData.entity, *renderData.mesh, *renderData.transform, camera, cameraTransform, colorPip, renderData.instmesh, renderData.terrain, renderData.tilemap, terrainView, instanceView, lodView);
            }else if (renderData.type == TransparentRenderType::POINTS){
                drawPoints(*renderData.points, *renderData.transform, camera, cameraTransform, colorPip);
            }else if (renderData.type == TransparentRenderType::UI){
                flushSpriteBatch();
                camera.render.applyScissor(renderData.scissor);
                drawUI(scene->getComponent<UIComponent>(renderData.entity), *renderData.transform, colorPip, scene->findComponent<TextComponent>(renderData.entity));
                camera.render.applyScissor(colorPassViewport);
            }
        };

        // the water writes depth, so the transparencies it covers go first
        while (!behindWaterRenders.empty()){
            drawTransparent(behindWaterRenders.top());
            behindWaterRenders.pop();
            copyOutdated = currentSceneCopy != NULL;
        }

        if (copyScene && !sceneCopied){
            takeSceneCopy();
        }

        //---------Draw water----------
        // farther first, so a refracting water sees the ones behind it in a new copy
        const float eyeY = cameraTransform.worldPosition.y;
        std::sort(passWaters.begin(), passWaters.end(), [eyeY](const WaterRenderData& a, const WaterRenderData& b){
            return std::abs(eyeY - a.transform->worldPosition.y) > std::abs(eyeY - b.transform->worldPosition.y);
        });
        for (const WaterRenderData& waterData : passWaters){
            if (copyOutdated && waterData.water->refraction){
                refreshSceneCopy();
            }
            if (drawWater(waterData.entity, *waterData.water, *waterData.transform, camera, cameraTransform, colorPip, isMainCamera) && currentSceneCopy){
                copyOutdated = true;
                waterSinceCopy = true;
            }
        }

        //---------Draw transparent renderers----------
        for (const TransparentRenderData& renderData : afterWaterRenders){
            drawTransparent(renderData);
        }
        while (!transparentRenders.empty()){
            drawTransparent(transparentRenders.top());
            transparentRenders.pop();
        }

        flushSpriteBatch();
        spriteBatch.active = false;
        passRender->endRenderPass();

        // SSR: march the offscreen scene color and composite reflections into the
        // real destination (the swapchain or the captured framebuffer). After a scene
        // copy it was composited already, and only the finished pass is left to present.
        if (useSSR){
            if (currentSceneCopy){
                // letterboxed into the swapchain or the engine framebuffer
                const Rect viewport = Engine::getViewRect();
                const bool toView = !ssrDestination || (Engine::getFramebuffer() && ssrDestination == &Engine::getFramebuffer()->getRender());
                renderBlit(&sceneColorFramebuffer.getRender().getColorTexture(), ssrDestination, toView ? &viewport : nullptr);
            }else{
                renderSSR(camera, ssrDestination);
            }
        }

        if (useSceneTarget){
            const Rect viewport = Engine::getViewRect();
            renderBlit(&swapchainRedirect->getRender().getColorTexture(), nullptr, &viewport);
        }

        // buffer 0 now holds the scene color (or the SSR composite)
        if (usePostProcess){
            renderPostProcess(postDestination, useBloom, useToneMapping);
        }

        // Fixed game resolution: upscale the offscreen scene color to the view
        // rect of the real destination. Layer scenes draw after this (load
        // action), so overlaid UI scenes stay at native resolution.
        if (useFixedRes){
            renderFixedResolutionBlit();
        }

    }
    clusterLights.params.w = 0;
    if (!clustersActive) previousClusterLights.clear();
    fs_lighting = mainLighting;
    pixelSnap = Vector4();
    currentTarget = NULL;

    // waves move after drawing, so Water::getHeight in the next update matches the next draw
    advanceWaters();

    //---------Missing some shaders----------
    if (ShaderPool::getMissingShaders().size() > 0){
        const std::string shaderSpecs = ShaderPool::getMissingShadersDisplayList();
        std::string shaderCliArgs = ShaderPool::getMissingShadersCliArgs();
        const std::string shaderOutputDir = System::instance().getShaderPath();
        const std::string shaderBackend = ShaderPool::getSuggestedCliBackend();

        if (shaderCliArgs.empty()) {
            shaderCliArgs = " --shader \"<shader-spec>\"";
        }

        const std::string shaderCommand = "doriax-editor shaders --out \"" + shaderOutputDir + "\" --backend " + shaderBackend + shaderCliArgs;

        Log::verbose(
            "\n"
            "-------------------\n"
            "Doriax is missing precompiled shaders in:\n"
            "%s\n"
            "\n"
            "Missing shaders:\n"
            "%s\n"
            "\n"
            "Bundle precompiled shaders for graphic backend: %s\n"
            "To generate them manually with Doriax Editor:\n"
            "\n"
            "> %s\n"
            "\n"
            "Current runtime shader format: %s\n"
            "-------------------"
            , shaderOutputDir.c_str(), shaderSpecs.c_str(), shaderBackend.c_str(), shaderCommand.c_str(), ShaderPool::getShaderLangStr().c_str());
        exit(1);
    }
}

void RenderSystem::onComponentAdded(Entity entity, ComponentId componentId) {
    unsettleSprite(entity);
    if (componentId == scene->getComponentId<LightComponent>()) {
        needReloadMeshes();
    } else if (componentId == scene->getComponentId<Light2DComponent>()) {
        // shader variant change (USE_LIGHT2D)
        needReloadMeshes();
    } else if (componentId == scene->getComponentId<MirrorComponent>()) {
        // a mirror enables the inverted-culling pipeline on meshes; reload so it bakes
        needReloadMeshes();
    } else if (componentId == scene->getComponentId<ReflectionProbeComponent>()) {
        hasReflectionProbes = true;
        needReloadMeshes();
    } else if (componentId == scene->getComponentId<SkinComponent>()) {
        // a loaded mesh binds the palette on reload, and its bounds take the pose
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)) {
            if (mesh->loaded)
                mesh->needReload = true;
            mesh->needUpdateAABB = true;
        }
    } else if (componentId == scene->getComponentId<Bone2DComponent>()) {
        // skins find bones by name, a new or undeleted one may be theirs
        auto skins = scene->getComponentArray<Skin2DComponent>();
        for (int i = 0; i < skins->size(); i++){
            skins->getComponentFromIndex(i).needUpdateSkin = true;
        }
    }
}

void RenderSystem::onComponentRemoved(Entity entity, ComponentId componentId) {
    if (componentId == scene->getComponentId<SkinComponent>())
        skinCaches.erase(entity);
    if (componentId == scene->getComponentId<InstancedMeshComponent>()){
        instanceComputes.erase(entity);
        scene->getComponent<InstancedMeshComponent>(entity).buffer.getRender()->destroyBuffer();
    }
    unsettleSprite(entity);
    if (componentId == scene->getComponentId<Transform>()) {
        // an entity gone, its id may be reused by one that is not it;
        // a stopped scene keeps its references, the editor's undo brings it back
        auto skins = scene->getComponentArray<Skin2DComponent>();
        for (int i = 0; i < skins->size(); i++){
            Skin2DComponent& skin = skins->getComponentFromIndex(i);
            if (skin.skeleton == entity && !animationPaused){
                skin.skeleton = NULL_ENTITY;
                skin.needUpdateSkin = true;
            }
            for (Skin2DBone& bone : skin.bones){
                if (bone.entity == entity){
                    bone.entity = NULL_ENTITY;
                    skin.needUpdateSkin = true;
                }
            }
        }
        auto iks = scene->getComponentArray<IK2DComponent>();
        for (int i = 0; i < iks->size(); i++){
            IK2DComponent& ik = iks->getComponentFromIndex(i);
            if (ik.target == entity && !animationPaused) ik.target = NULL_ENTITY;
        }
        auto iks3d = scene->getComponentArray<IK3DComponent>();
        for (int i = 0; i < iks3d->size(); i++){
            for (IK3DChain& chain : iks3d->getComponentFromIndex(i).chains){
                if (chain.entity == entity) chain.entity = NULL_ENTITY;
                if (chain.target == entity && !animationPaused) chain.target = NULL_ENTITY;
                if (chain.pole == entity && !animationPaused) chain.pole = NULL_ENTITY;
            }
        }
        for (IKPose& pose : ikPoses){
            if (pose.bone == entity) pose.bone = NULL_ENTITY;
        }
    } else if (componentId == scene->getComponentId<LightComponent>()) {
        LightComponent& light = scene->getComponent<LightComponent>(entity);
        destroyLight(light);
        needReloadMeshes();
    } else if (componentId == scene->getComponentId<Light2DComponent>()) {
        needReloadMeshes();
    } else if (componentId == scene->getComponentId<MeshComponent>()) {
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        // gone for good, nothing stays for a reload
        mesh.needReload = false;
        mesh.loadCalled = false;
        destroyMesh(entity, mesh);
        settleWaits.erase(entity);
    } else if (componentId == scene->getComponentId<UIComponent>()) {
        UIComponent& ui = scene->getComponent<UIComponent>(entity);
        ui.needReload = false;
        ui.loadCalled = false;
        destroyUI(entity, ui);
    } else if (componentId == scene->getComponentId<PointsComponent>()) {
        PointsComponent& points = scene->getComponent<PointsComponent>(entity);
        points.needReload = false;
        points.loadCalled = false;
        destroyPoints(entity, points);
    } else if (componentId == scene->getComponentId<LinesComponent>()) {
        LinesComponent& lines = scene->getComponent<LinesComponent>(entity);
        lines.needReload = false;
        lines.loadCalled = false;
        destroyLines(entity, lines);
    } else if (componentId == scene->getComponentId<SkyComponent>()) {
        SkyComponent& sky = scene->getComponent<SkyComponent>(entity);
        sky.needReload = false;
        sky.loadCalled = false;
        destroySky(entity, sky);
    } else if (componentId == scene->getComponentId<CameraComponent>()) {
        CameraComponent& camera = scene->getComponent<CameraComponent>(entity);
        destroyCamera(camera, true);
    } else if (componentId == scene->getComponentId<MirrorComponent>()) {
        destroyMirrorCamera(entity);

        // reload meshes so the surface drops the projective-mirror shader variant and
        // other meshes drop the now-unused inverted-culling pipeline
        needReloadMeshes();
    } else if (componentId == scene->getComponentId<ReflectionProbeComponent>()) {
        ReflectionProbeComponent& probe = scene->getComponent<ReflectionProbeComponent>(entity);
        destroyReflectionProbe(entity, probe);
        hasReflectionProbes = scene->getComponentArray<ReflectionProbeComponent>()->size() > 1;
        needReloadMeshes();
    } else if (componentId == scene->getComponentId<WaterComponent>()) {
        WaterComponent& water = scene->getComponent<WaterComponent>(entity);
        water.needReload = false;
        water.loadCalled = false;
        destroyWater(entity, water);
        // a mirror on the same entity recreates its camera next frame
        destroyMirrorCamera(entity);
    } else if (componentId == scene->getComponentId<SkinComponent>()) {
        SkinComponent& skin = scene->getComponent<SkinComponent>(entity);
        skin.bonesBuffer.destroyBuffer();
        skin.bonesTexture.destroyTexture();
        // a loaded mesh still binds the destroyed palette, and its bounds drop the pose
        if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)) {
            if (mesh->loaded)
                mesh->needReload = true;
            mesh->needUpdateAABB = true;
        }
    }
}

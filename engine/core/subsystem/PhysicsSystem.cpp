// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "PhysicsSystem.h"
#include "Scene.h"
#include "manager/SceneManager.h"
#include "subsystem/MeshSystem.h"
#include "subsystem/RenderSystem.h"
#include "util/Angle.h"

#ifdef DORIAX_PHYSICS_2D
#include "util/Box2DAux.h"
#endif
#ifdef DORIAX_PHYSICS_3D
#include "util/JoltPhysicsAux.h"
#include "Jolt/Geometry/ConvexHullBuilder.h"
#endif

#include <algorithm>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <utility>


using namespace doriax;

namespace {

    // Transform::worldScale is the entity's accumulated scale, resolved by
    // RenderSystem::updateTransform. Identity when there is no Transform, matching an
    // unscaled body.
    Vector3 entityWorldScale(Scene* scene, Entity entity){
        Transform* transform = scene->findComponent<Transform>(entity);
        return transform ? transform->worldScale : Vector3::UNIT_SCALE;
    }

    Vector2 entityWorldScale2D(Scene* scene, Entity entity){
        const Vector3 scale = entityWorldScale(scene, entity);
        return Vector2(scale.x, scale.y);
    }

    // world pose of a transform the render pass has not updated yet, parents first
    // also when only an ancestor moved since the render pass
    void resolveWorldPose(Scene* scene, Entity entity){
        scene->getSystem<RenderSystem>()->updateTransformChain(entity);
    }

    // in a fixed step its parents move when it ends, as those of a body
    void resolveCharacterPose(Scene* scene, Entity entity){
        Transform* transform = scene->findComponent<Transform>(entity);
        if (!Engine::isInFixedUpdate()){
            resolveWorldPose(scene, entity);
        }else if (transform && transform->needUpdate){
            scene->getSystem<RenderSystem>()->updateTransform(*transform, entity);
        }
    }

    // in slow motion more steps share the same turn
    float airControlInStep(float airControl, float timeScale){
        return 1.0f - std::pow(1.0f - std::clamp(airControl, 0.0f, 1.0f), timeScale);
    }

#ifdef DORIAX_PHYSICS_2D
    // the motor speed that ends a step inside the limits
    float getSpeedInLimits(float speed, float position, float lower, float upper, float step){
        const float fastest = std::abs(speed);
        return std::clamp(speed, std::clamp((lower - position) / step, -fastest, fastest), std::clamp((upper - position) / step, -fastest, fastest));
    }

    // moved since physics placed it, Box2D does not own Z
    bool movedXY(const Transform& transform, const Body2DComponent& body){
        return transform.worldPosition.x != body.syncedPosition.x || transform.worldPosition.y != body.syncedPosition.y;
    }
#endif

    // returns the pose RenderSystem derives, a NULL part stays
    void setTransformWorldPose(Scene* scene, Transform& transform, Vector3* position, Quaternion* rotation){
        Vector3 localPosition = transform.position;
        Quaternion localRotation = transform.rotation;

        Transform* parent = (transform.parent != NULL_ENTITY) ? scene->findComponent<Transform>(transform.parent) : NULL;
        if (position){
            localPosition = parent ? parent->modelMatrix.inverse() * *position : *position;
            if (parent){
                *position = parent->modelMatrix * localPosition;
            }
        }
        if (rotation){
            localRotation = parent ? parent->worldRotation.inverse() * *rotation : *rotation;
            if (parent){
                *rotation = parent->worldRotation * localRotation;
            }
        }

        if (transform.position != localPosition || transform.rotation != localRotation){
            transform.position = localPosition;
            transform.rotation = localRotation;
            transform.needUpdate = true;
        }
        // also when only the world pose was stale
        if (position){
            transform.worldPosition = *position;
        }
        if (rotation){
            transform.worldRotation = *rotation;
        }
    }

#ifdef DORIAX_PHYSICS_3D
    // Jolt's global allocator/factory/type registration is process-wide; run once
    // (the old per-constructor path re-created and leaked a Factory per scene).
    void ensureJoltGlobalInit(){
        static const bool done = [](){
            JPH::RegisterDefaultAllocator();
            JPH::Factory::sInstance = new JPH::Factory();
            JPH::RegisterTypes();
            return true;
        }();
        (void)done;
    }

    // One temp allocator + job pool shared by every scene's 3D world. Updates run
    // sequentially on the main thread, so a single pool avoids a per-scene thread pool
    // and temp buffer.
    // Intentionally leaked, like Jolt's Factory: the editor keeps its App (and every
    // Scene) in a static, so ~PhysicsSystem runs during static destruction and must not
    // find these already gone.
    // room for a step's contacts, malloc past it
    JPH::TempAllocator& sharedPhysicsTempAllocator(){
        static JPH::TempAllocatorImplWithMallocFallback* instance =
            new JPH::TempAllocatorImplWithMallocFallback(16 * 1024 * 1024);
        return *instance;
    }
    JPH::JobSystemThreadPool& sharedPhysicsJobSystem(){
        // hardware_concurrency() is unsigned and reports 0 when unknown, so clamp
        // instead of subtracting into a huge worker count on a single-core machine.
        const unsigned int cores = JPH::thread::hardware_concurrency();
        const int workers = (cores > 1) ? (int)(cores - 1) : 1;
        static JPH::JobSystemThreadPool* instance =
            new JPH::JobSystemThreadPool(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, workers);
        return *instance;
    }
    // waking the workers takes longer than a small step
    JPH::JobSystem& sharedPhysicsSmallJobSystem(){
        static JPH::JobSystemSingleThreaded* instance = new JPH::JobSystemSingleThreaded(JPH::cMaxPhysicsJobs);
        return *instance;
    }
    // where the workers begin to pay, in active bodies
    constexpr unsigned int MIN_BODIES_FOR_WORKERS = 48;
    constexpr unsigned int SOFT_BODY_COST = 10;
#endif

    // POSITION/INDEX buffers one submesh reads: component-level first, overridden by
    // any per-submesh attribute.
    struct MeshSourceView{
        Buffer* vertexBuffer = NULL;
        Attribute vertexAttr;
        Buffer* indexBuffer = NULL;
        Attribute indexAttr;
    };

    // Submeshes commonly share one POSITION buffer and differ only in their indices,
    // so a range is added once and its vertices reused.
    typedef std::tuple<const void*, size_t, size_t> VertexRange;

    VertexRange vertexRange(const MeshSourceView& view){
        return VertexRange(view.vertexBuffer->getData(), view.vertexAttr.getOffset(), view.vertexAttr.getCount());
    }

    std::vector<MeshSourceView> collectMeshSourceViews(MeshComponent* mesh){
        std::vector<MeshSourceView> views;
        if (!mesh) return views;

        std::map<std::string, Buffer*> buffers;
        if (mesh->buffer.getSize() > 0) buffers["vertices"] = &mesh->buffer;
        if (mesh->indices.getSize() > 0) buffers["indices"] = &mesh->indices;
        for (int i = 0; i < mesh->numExternalBuffers; i++) buffers[mesh->eBuffers[i].getName()] = &mesh->eBuffers[i];

        MeshSourceView view;
        for (auto const& buf : buffers){
            if (buf.second->getAttribute(AttributeType::POSITION)){
                view.vertexBuffer = buf.second;
                view.vertexAttr = *buf.second->getAttribute(AttributeType::POSITION);
            }
            if (buf.second->getAttribute(AttributeType::INDEX)){
                view.indexBuffer = buf.second;
                view.indexAttr = *buf.second->getAttribute(AttributeType::INDEX);
            }
        }

        // An empty name keeps the buffer already in view; an unknown one drops the
        // attribute, whose offset only means anything against its own buffer.
        auto resolveNamedBuffer = [&buffers](const std::string& bufferName, Buffer* current) -> Buffer* {
            if (bufferName.empty()) return current;
            auto named = buffers.find(bufferName);
            return named != buffers.end() ? named->second : NULL;
        };

        for (size_t i = 0; i < mesh->numSubmeshes; i++){
            for (auto const& attr : mesh->submeshes[i].attributes){
                if (attr.first == AttributeType::POSITION){
                    if (Buffer* resolved = resolveNamedBuffer(attr.second.getBufferName(), view.vertexBuffer)){
                        view.vertexBuffer = resolved;
                        view.vertexAttr = attr.second;
                    }
                }
                if (attr.first == AttributeType::INDEX){
                    if (Buffer* resolved = resolveNamedBuffer(attr.second.getBufferName(), view.indexBuffer)){
                        view.indexBuffer = resolved;
                        view.indexAttr = attr.second;
                    }
                }
            }

            if (view.vertexBuffer) views.push_back(view);
        }

        return views;
    }

    // A multi-node glTF root is only a hierarchy container, with the geometry living in
    // its mesh-node children, so a shape sourced from it falls back to those nodes.
    std::vector<Entity> meshSourceEntities(Scene* scene, Entity meshEntity){
        std::vector<Entity> sources;

        MeshComponent* mesh = scene->findComponent<MeshComponent>(meshEntity);
        if (mesh && mesh->numSubmeshes > 0){
            sources.push_back(meshEntity);
            return sources;
        }

        if (ModelComponent* model = scene->findComponent<ModelComponent>(meshEntity)){
            for (auto const& node : model->meshNodesMapping){
                MeshComponent* nodeMesh = scene->findComponent<MeshComponent>(node.second);
                if (nodeMesh && nodeMesh->numSubmeshes > 0){
                    sources.push_back(node.second);
                }
            }
        }

        return sources;
    }

    // Source vertices are in their own entity's space, which is the body's only when one
    // entity owns both. Brings them into body-local (rotation-free, world-scaled) space.
    Matrix4 meshToBodyMatrix(Scene* scene, Entity bodyEntity, Entity meshEntity){
        Transform* meshTransform = scene->findComponent<Transform>(meshEntity);
        Transform* bodyTransform = scene->findComponent<Transform>(bodyEntity);

        if (meshEntity == bodyEntity || !meshTransform || !bodyTransform){
            return Matrix4::scaleMatrix(entityWorldScale(scene, meshEntity));
        }

        return bodyTransform->worldRotation.inverse().getRotationMatrix() *
               Matrix4::translateMatrix(-bodyTransform->worldPosition) *
               meshTransform->modelMatrix;
    }

    // a mesh node into its model's space, through the local transforms between them
    Matrix4 meshToModelMatrix(Scene* scene, Entity model, Entity mesh){
        Matrix4 matrix;
        Entity current = mesh;
        for (int hops = 0; current != NULL_ENTITY && current != model && hops < 64; hops++){
            Transform* transform = scene->findComponent<Transform>(current);
            if (!transform)
                break;
            matrix = transform->localMatrix * matrix;
            current = transform->parent;
        }
        return matrix;
    }

#ifdef DORIAX_PHYSICS_3D
    // inside a volume keeping the water out that is not the body's own, like cargo in a boat
    bool isKeptDry(Scene* scene, Entity body, const Vector3& point){
        auto exclusions = scene->getComponentArray<WaterExclusionComponent>();
        for (int i = 0; i < exclusions->size(); i++){
            Entity entity = exclusions->getEntity(i);
            Transform* transform = scene->findComponent<Transform>(entity);
            if (!transform || !RenderSystem::isInsideWaterExclusion(exclusions->getComponentFromIndex(i), *transform, point))
                continue;

            // a volume on the body or on its children is the body's own
            Entity current = entity;
            for (int hops = 0; current != NULL_ENTITY && current != body && hops < 64; hops++){
                Transform* currentTransform = scene->findComponent<Transform>(current);
                current = currentTransform ? currentTransform->parent : NULL_ENTITY;
            }
            if (current != body)
                return true;
        }
        return false;
    }

    // characters collide as characters, not by inner bodies
    class CharacterBodyFilter3D : public JPH::BodyFilter{
    private:
        Scene* scene;
        Entity entity;

    public:
        CharacterBodyFilter3D(Scene* scene, Entity entity): scene(scene), entity(entity){
        }

        virtual bool ShouldCollideLocked(const JPH::Body &inBody) const override{
            // cloth gives way, the inner body pushes it
            if (inBody.IsSoftBody()){
                return false;
            }
            const Entity bodyEntity = static_cast<Entity>(inBody.GetUserData());
            // nor with the parts of their own ragdoll
            BoneComponent* bone = scene->findComponent<BoneComponent>(bodyEntity);
            if (bone && isRagdollBody3D(scene, inBody.GetID(), bodyEntity) && isEntityOrChild3D(scene, bone->model, entity)){
                return false;
            }
            Character3DComponent* character = scene->findComponent<Character3DComponent>(bodyEntity);
            return !character || !character->character || character->character->GetInnerBodyID() != inBody.GetID();
        }
    };

    // a model loaded again has other bones under the same names
    bool ragdollBonesChanged(Scene* scene, Entity entity, const Ragdoll3DComponent& ragdoll){
        ModelComponent* model = scene->findComponent<ModelComponent>(entity);
        for (const Ragdoll3DPart& part : ragdoll.parts){
            if (part.body < 0){
                continue;
            }
            if (!model){
                return true;
            }
            auto bone = model->bonesNameMapping.find(part.bone);
            if (bone == model->bonesNameMapping.end() || bone->second != part.entity){
                return true;
            }
        }
        return false;
    }

    // slip over speed where a tire holds the most, and what is left when it only slides
    constexpr float TIRE_PEAK_SLIP = 0.12f;
    constexpr float TIRE_SLIDING_GRIP = 0.85f;
    constexpr float GEAR_STEP = 1.38f;
    constexpr float GEAR_SHIFT_TIME = 0.15f; // s
    constexpr float ENGINE_IDLE_RPM = 1000.0f;
    constexpr float ENGINE_MAX_RPM = 6000.0f;
    constexpr float COASTING = 0.5f; // m/s2
    constexpr float BUMP_STOP = 8.0f; // times stiffer, a travel past the end
    constexpr float VEHICLE_YAW_ASSIST = 4.0f; // 1/s
    constexpr float VEHICLE_SLIDE_ASSIST = 5.0f; // 1/s

    float vehicle3DWheelRadius(const Vehicle3DComponent& vehicle, const Vehicle3DWheel& wheel, const Body3DComponent& body){
        return std::max(vehicle.axles[wheel.axle].wheelRadius * std::fabs(body.loadedScale.y), 0.01f);
    }

    // a destroyed one, or one moved out of the vehicle, is off its axle
    bool hasVehicleWheel(Scene* scene, Entity entity, Entity wheel){
        return wheel != NULL_ENTITY && scene->findComponent<Transform>(wheel) && scene->isParentOf(entity, wheel);
    }

    bool vehicleWheelsChanged(Scene* scene, Entity entity, const Vehicle3DComponent& vehicle){
        size_t wheels = 0;
        for (size_t a = 0; a < vehicle.axles.size(); a++){
            for (Entity wheel : {vehicle.axles[a].leftWheel, vehicle.axles[a].rightWheel}){
                if (!hasVehicleWheel(scene, entity, wheel)){
                    continue;
                }
                if (wheels >= vehicle.wheels.size() || vehicle.wheels[wheels].entity != wheel || vehicle.wheels[wheels].axle != a){
                    return true;
                }
                wheels++;
            }
        }
        // with no wheel left it cannot run
        return wheels == 0 || wheels != vehicle.wheels.size();
    }

    JPH::Vec3 toJoltVector(const Vector3& vector){
        return JPH::Vec3(vector.x, vector.y, vector.z);
    }

    JPH::Quat toJoltQuat(const Quaternion& rotation){
        return JPH::Quat(rotation.x, rotation.y, rotation.z, rotation.w).Normalized();
    }

    JPH::Mat44 toJoltMatrix(const Matrix4& matrix){
        return JPH::Mat44(JPH::Vec4(matrix[0][0], matrix[0][1], matrix[0][2], matrix[0][3]),
                          JPH::Vec4(matrix[1][0], matrix[1][1], matrix[1][2], matrix[1][3]),
                          JPH::Vec4(matrix[2][0], matrix[2][1], matrix[2][2], matrix[2][3]),
                          JPH::Vec4(matrix[3][0], matrix[3][1], matrix[3][2], matrix[3][3]));
    }

    // turns direction from onto direction to
    Quaternion rotationBetween(const Vector3& from, const Vector3& to){
        const float cosine = from.dotProduct(to);
        if (cosine < -0.9999f){
            const Vector3 axis = (std::fabs(from.x) < 0.9f ? Vector3(1, 0, 0) : Vector3(0, 1, 0)).crossProduct(from).normalized();
            return Quaternion(0.0f, axis.x, axis.y, axis.z);
        }
        const Vector3 axis = from.crossProduct(to);
        return Quaternion(1.0f + cosine, axis.x, axis.y, axis.z).normalized();
    }

    // a buffer a soft body reads: -1 mesh buffer, -2 indices
    Buffer* softBodyBuffer(MeshComponent& mesh, int index){
        if (index == -1){
            return &mesh.buffer;
        }
        if (index == -2){
            return &mesh.indices;
        }
        return (index >= 0 && index < (int)mesh.numExternalBuffers) ? &mesh.eBuffers[index] : NULL;
    }

    // a vertex attribute element of any type, as bone ids are
    float softBodyElement(Buffer* buffer, const Attribute& attribute, unsigned int index, unsigned int element){
        size_t size = 4;
        if (attribute.getDataType() == AttributeDataType::BYTE || attribute.getDataType() == AttributeDataType::UNSIGNED_BYTE){
            size = 1;
        }else if (attribute.getDataType() == AttributeDataType::SHORT || attribute.getDataType() == AttributeDataType::UNSIGNED_SHORT){
            size = 2;
        }

        const size_t pos = ((size_t)index * buffer->getStride()) + attribute.getOffset() + (element * size);
        if (element >= attribute.getElements() || pos + size > buffer->getSize()){
            return 0.0f;
        }

        const unsigned char* data = buffer->getData() + pos;
        if (attribute.getDataType() == AttributeDataType::UNSIGNED_BYTE){
            return (float)data[0];
        }else if (attribute.getDataType() == AttributeDataType::UNSIGNED_SHORT){
            uint16_t value; std::memcpy(&value, data, size); return (float)value;
        }else if (attribute.getDataType() == AttributeDataType::UNSIGNED_INT){
            uint32_t value; std::memcpy(&value, data, size); return (float)value;
        }else if (attribute.getDataType() == AttributeDataType::FLOAT){
            float value; std::memcpy(&value, data, size); return value;
        }

        return 0.0f;
    }

    // a mesh as a soft body sees it, seams and submeshes welded
    struct SoftBodyMesh{
        std::vector<SoftBody3DRange> ranges;
        std::vector<SoftBody3DAttribute> boneIds; // per range
        std::vector<SoftBody3DAttribute> boneWeights;
        std::vector<uint32_t> vertexMap;
        std::vector<uint32_t> faces;
        std::vector<Vector3> vertices; // welded, in mesh space
        std::vector<uint32_t> firstVertex; // a mesh vertex of each welded one
        std::vector<Vector3> normals; // per mesh vertex
        std::vector<Vector4> tangents;
    };

    bool buildSoftBodyMesh(MeshComponent& mesh, SoftBodyMesh& out){
        std::map<std::string, int> buffers;
        if (mesh.buffer.getSize() > 0) buffers["vertices"] = -1;
        if (mesh.indices.getSize() > 0) buffers["indices"] = -2;
        for (int i = 0; i < (int)mesh.numExternalBuffers; i++){
            buffers[mesh.eBuffers[i].getName()] = i;
        }

        // the submesh's own attribute, or the one of the mesh buffers
        auto findAttribute = [&](const Submesh& submesh, AttributeType type, SoftBody3DAttribute& attribute){
            attribute.used = false;
            for (auto const& buf : buffers){
                if (Attribute* meshAttribute = softBodyBuffer(mesh, buf.second)->getAttribute(type)){
                    attribute.buffer = buf.second;
                    attribute.attribute = *meshAttribute;
                    attribute.used = true;
                }
            }
            auto own = submesh.attributes.find(type);
            if (own != submesh.attributes.end()){
                const std::string& name = own->second.getBufferName();
                if (!name.empty()){
                    auto named = buffers.find(name);
                    attribute.used = named != buffers.end();
                    if (attribute.used){
                        attribute.buffer = named->second;
                    }
                }
                attribute.attribute = own->second;
            }
            return attribute.used;
        };

        // generated seams and poles are a rounding apart
        const Vector3 extent = mesh.verticesAABB.isNull() ? Vector3::ZERO : mesh.verticesAABB.getMaximum() - mesh.verticesAABB.getMinimum();
        const float tolerance = std::max(std::max(extent.x, std::max(extent.y, extent.z)) * 1.0e-5f, 1.0e-7f);
        std::map<std::tuple<int64_t, int64_t, int64_t>, std::vector<uint32_t>> cells;
        auto weld = [&](const Vector3& vertex, uint32_t meshVertex){
            const int64_t cx = (int64_t)std::floor(vertex.x / tolerance);
            const int64_t cy = (int64_t)std::floor(vertex.y / tolerance);
            const int64_t cz = (int64_t)std::floor(vertex.z / tolerance);
            for (int64_t x = cx - 1; x <= cx + 1; x++){
                for (int64_t y = cy - 1; y <= cy + 1; y++){
                    for (int64_t z = cz - 1; z <= cz + 1; z++){
                        auto cell = cells.find(std::make_tuple(x, y, z));
                        if (cell == cells.end()){
                            continue;
                        }
                        for (uint32_t welded : cell->second){
                            if ((out.vertices[welded] - vertex).squaredLength() <= tolerance * tolerance){
                                return welded;
                            }
                        }
                    }
                }
            }
            const uint32_t welded = (uint32_t)out.vertices.size();
            cells[std::make_tuple(cx, cy, cz)].push_back(welded);
            out.vertices.push_back(vertex);
            out.firstVertex.push_back(meshVertex);
            return welded;
        };

        std::map<std::tuple<int, size_t, unsigned int>, size_t> rangeIds;

        for (unsigned int s = 0; s < mesh.numSubmeshes; s++){
            const Submesh& submesh = mesh.submeshes[s];
            SoftBody3DAttribute position;
            if (submesh.primitiveType != PrimitiveType::TRIANGLES || !findAttribute(submesh, AttributeType::POSITION, position) ||
                    position.attribute.getDataType() != AttributeDataType::FLOAT){
                continue;
            }

            const auto rangeKey = std::make_tuple(position.buffer, position.attribute.getOffset(), position.attribute.getCount());
            auto rangeId = rangeIds.find(rangeKey);
            if (rangeId == rangeIds.end()){
                SoftBody3DRange range;
                range.position = position;
                range.first = (uint32_t)out.vertexMap.size();
                range.count = position.attribute.getCount();
                if (findAttribute(submesh, AttributeType::NORMAL, range.normal) && range.normal.attribute.getDataType() != AttributeDataType::FLOAT){
                    range.normal.used = false;
                }
                if (findAttribute(submesh, AttributeType::TANGENT, range.tangent) &&
                        (range.tangent.attribute.getDataType() != AttributeDataType::FLOAT || range.tangent.attribute.getElements() < 4)){
                    range.tangent.used = false;
                }

                Buffer* positions = softBodyBuffer(mesh, range.position.buffer);
                Buffer* normals = range.normal.used ? softBodyBuffer(mesh, range.normal.buffer) : NULL;
                Buffer* tangents = range.tangent.used ? softBodyBuffer(mesh, range.tangent.buffer) : NULL;
                for (uint32_t v = 0; v < range.count; v++){
                    out.vertexMap.push_back(weld(positions->getVector3(&range.position.attribute, v), range.first + v));
                    out.normals.push_back(normals ? normals->getVector3(&range.normal.attribute, v) : Vector3::ZERO);
                    out.tangents.push_back(tangents ? tangents->getVector4(&range.tangent.attribute, v) : Vector4(0.0f, 0.0f, 0.0f, 0.0f));
                }

                SoftBody3DAttribute boneIds;
                SoftBody3DAttribute boneWeights;
                findAttribute(submesh, AttributeType::BONEIDS, boneIds);
                findAttribute(submesh, AttributeType::BONEWEIGHTS, boneWeights);
                out.boneIds.push_back(boneIds);
                out.boneWeights.push_back(boneWeights);

                rangeId = rangeIds.emplace(rangeKey, out.ranges.size()).first;
                out.ranges.push_back(range);
            }
            const SoftBody3DRange& range = out.ranges[rangeId->second];

            // a plain triangle list without indices
            std::vector<uint32_t> corners;
            SoftBody3DAttribute index;
            if (findAttribute(submesh, AttributeType::INDEX, index)){
                Buffer* indices = softBodyBuffer(mesh, index.buffer);
                const AttributeDataType type = index.attribute.getDataType();
                if (type != AttributeDataType::UNSIGNED_INT && type != AttributeDataType::UNSIGNED_SHORT){
                    continue;
                }
                for (unsigned int i = 0; i < index.attribute.getCount(); i++){
                    corners.push_back(type == AttributeDataType::UNSIGNED_INT ? indices->getUInt32(&index.attribute, i) : indices->getUInt16(&index.attribute, i));
                }
            }else{
                for (uint32_t i = 0; i < range.count; i++){
                    corners.push_back(i);
                }
            }

            for (size_t c = 0; c + 2 < corners.size(); c += 3){
                if (corners[c] >= range.count || corners[c + 1] >= range.count || corners[c + 2] >= range.count){
                    continue;
                }
                const uint32_t a = out.vertexMap[range.first + corners[c]];
                const uint32_t b = out.vertexMap[range.first + corners[c + 1]];
                const uint32_t d = out.vertexMap[range.first + corners[c + 2]];
                if (a != b && b != d && a != d){
                    out.faces.push_back(a);
                    out.faces.push_back(b);
                    out.faces.push_back(d);
                }
            }
        }

        return !out.faces.empty();
    }

    // area weighted, of welded vertices
    void softBodyNormals(const std::vector<Vector3>& positions, const std::vector<uint32_t>& faces, std::vector<Vector3>& normals){
        normals.assign(positions.size(), Vector3::ZERO);
        for (size_t f = 0; f + 2 < faces.size(); f += 3){
            const Vector3& a = positions[faces[f]];
            const Vector3 normal = (positions[faces[f + 1]] - a).crossProduct(positions[faces[f + 2]] - a);
            normals[faces[f]] += normal;
            normals[faces[f + 1]] += normal;
            normals[faces[f + 2]] += normal;
        }
        for (Vector3& normal : normals){
            if (normal.squaredLength() > 0.0f){
                normal.normalize();
            }
        }
    }

    // each edge has one face on either side, as on a ball
    bool softBodyClosed(const std::vector<uint32_t>& faces){
        std::set<std::pair<uint32_t, uint32_t>> edges;
        for (size_t f = 0; f + 2 < faces.size(); f += 3){
            for (size_t i = 0; i < 3; i++){
                if (!edges.insert(std::make_pair(faces[f + i], faces[f + (i + 1) % 3])).second){
                    return false;
                }
            }
        }
        for (const std::pair<uint32_t, uint32_t>& edge : edges){
            if (edges.count(std::make_pair(edge.second, edge.first)) == 0){
                return false;
            }
        }

        return !edges.empty();
    }

    // the skin a mesh is drawn with, kept by its model
    const ModelSkinBinding* findSkinBinding(Scene* scene, Entity entity){
        if (!scene->findComponent<SkinComponent>(entity)){
            return NULL;
        }
        auto models = scene->getComponentArray<ModelComponent>();
        for (int i = 0; i < models->size(); i++){
            for (const ModelSkinBinding& binding : models->getComponentFromIndex(i).skinBindings){
                if (binding.mesh == entity){
                    return &binding;
                }
            }
        }
        return NULL;
    }

    // welded vertices of a soft body mesh where they are drawn
    bool softBodyWorldVertices(Scene* scene, Entity entity, const SoftBodyMesh& data, std::vector<Vector3>& positions){
        Transform* transform = scene->findComponent<Transform>(entity);
        MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
        if (!transform || !mesh){
            return false;
        }

        SkinComponent* skin = findSkinBinding(scene, entity) ? scene->findComponent<SkinComponent>(entity) : NULL;
        positions.resize(data.vertices.size());
        for (size_t i = 0; i < data.vertices.size(); i++){
            Vector3 vertex = data.vertices[i];
            const uint32_t first = data.firstVertex[i];
            for (size_t r = 0; skin && r < data.ranges.size(); r++){
                const SoftBody3DRange& range = data.ranges[r];
                if (first < range.first || first >= range.first + range.count || !data.boneIds[r].used || !data.boneWeights[r].used){
                    continue;
                }
                Buffer* ids = softBodyBuffer(*mesh, data.boneIds[r].buffer);
                Buffer* weights = softBodyBuffer(*mesh, data.boneWeights[r].buffer);
                Vector3 skinned = Vector3::ZERO;
                float total = 0.0f;
                for (unsigned int e = 0; e < 4; e++){
                    const float weight = softBodyElement(weights, data.boneWeights[r].attribute, first - range.first, e);
                    const int bone = (int)softBodyElement(ids, data.boneIds[r].attribute, first - range.first, e);
                    if (weight > 0.0f && skin->bonesMatrix.validIndex(bone)){
                        skinned += (skin->bonesMatrix[bone] * vertex) * weight;
                        total += weight;
                    }
                }
                if (total > 0.0f){
                    vertex = skinned / total;
                }
            }
            positions[i] = transform->modelMatrix * vertex;
        }

        return true;
    }

    // world pose of a bone in the pose its skin was bound in
    Matrix4 ragdollBindMatrix(Scene* scene, Entity model, Entity bone){
        if (ModelComponent* modelComponent = scene->findComponent<ModelComponent>(model)){
            for (const ModelSkinBinding& binding : modelComponent->skinBindings){
                Transform* meshTransform = scene->findComponent<Transform>(binding.mesh);
                for (size_t j = 0; meshTransform && j < binding.joints.size() && j < binding.inverseBindMatrices.size(); j++){
                    if (binding.joints[j] == bone){
                        return meshTransform->modelMatrix * binding.inverseBindMatrices[j].inverse();
                    }
                }
            }
        }
        Transform* transform = scene->findComponent<Transform>(bone);
        return transform ? transform->modelMatrix : Matrix4();
    }

    // world pose of a bone in the rest pose, without animation
    Matrix4 ragdollRestMatrix(Scene* scene, Entity model, Entity bone){
        Matrix4 matrix;
        Entity current = bone;
        for (int hops = 0; current != NULL_ENTITY && current != model && hops < 64; hops++){
            Transform* transform = scene->findComponent<Transform>(current);
            if (!transform){
                break;
            }
            if (BoneComponent* rest = scene->findComponent<BoneComponent>(current)){
                matrix = Matrix4::translateMatrix(rest->bindPosition) * rest->bindRotation.getRotationMatrix() * Matrix4::scaleMatrix(rest->bindScale) * matrix;
            }else{
                matrix = transform->localMatrix * matrix;
            }
            current = transform->parent;
        }

        Transform* modelTransform = scene->findComponent<Transform>(model);
        return modelTransform ? modelTransform->modelMatrix * matrix : matrix;
    }

    // the directions points spread along the most, longest first
    void principalAxes(const std::vector<Vector3>& points, const Vector3& center, Vector3 axes[3]){
        float covariance[3][3] = {};
        for (const Vector3& point : points){
            const Vector3 offset = point - center;
            for (int i = 0; i < 3; i++){
                for (int j = 0; j < 3; j++){
                    covariance[i][j] += offset[i] * offset[j];
                }
            }
        }
        auto spread = [&](const Vector3& v){
            return Vector3(covariance[0][0] * v.x + covariance[0][1] * v.y + covariance[0][2] * v.z,
                           covariance[1][0] * v.x + covariance[1][1] * v.y + covariance[1][2] * v.z,
                           covariance[2][0] * v.x + covariance[2][1] * v.y + covariance[2][2] * v.z);
        };

        axes[0] = Vector3(0.6f, 0.7f, 0.4f).normalized();
        axes[1] = Vector3(0.7f, -0.6f, 0.2f);
        for (int i = 0; i < 32; i++){
            const Vector3 first = spread(axes[0]);
            if (first.squaredLength() > 0.0f){
                axes[0] = first.normalized();
            }
            Vector3 second = spread(axes[1]);
            second = second - axes[0] * second.dotProduct(axes[0]);
            if (second.squaredLength() > 0.0f){
                axes[1] = second.normalized();
            }
        }
        // a seed along the first axis leaves nothing, any normal does
        Vector3 side = axes[1] - axes[0] * axes[1].dotProduct(axes[0]);
        if (side.squaredLength() < 1e-8f){
            side = axes[0].crossProduct(std::fabs(axes[0].x) < 0.9f ? Vector3(1.0f, 0.0f, 0.0f) : Vector3(0.0f, 1.0f, 0.0f));
        }
        axes[1] = side.normalized();
        axes[2] = axes[0].crossProduct(axes[1]);
    }

    // hops from a bone up to its model
    int boneDepth(Scene* scene, Entity model, Entity bone){
        int depth = 0;
        for (Entity current = bone; current != NULL_ENTITY && current != model && depth < 64; depth++){
            Transform* transform = scene->findComponent<Transform>(current);
            current = transform ? transform->parent : NULL_ENTITY;
        }
        return depth;
    }
#endif

    // joins rects in a line along the axis (0 = x, 1 = y) that share the other axis span
    std::vector<Rect> mergeRectsAlong(std::vector<Rect> rects, int axis){
        const int other = 1 - axis;
        // Rect [0..3] is x, y, width, height
        std::sort(rects.begin(), rects.end(), [&](const Rect& a, const Rect& b){
            return std::make_tuple(a[other], a[other + 2], a[axis]) < std::make_tuple(b[other], b[other + 2], b[axis]);
        });

        std::vector<Rect> merged;
        for (const Rect& rect : rects){
            if (!merged.empty()){
                Rect& last = merged.back();
                const float lastEnd = last[axis] + last[axis + 2];
                if (last[other] == rect[other] && last[other + 2] == rect[other + 2] && rect[axis] <= lastEnd){
                    last[axis + 2] = std::max(lastEnd, rect[axis] + rect[axis + 2]) - last[axis];
                    continue;
                }
            }
            merged.push_back(rect);
        }

        return merged;
    }

}

uint64_t PhysicsSystem::getMeshSignature(Scene* scene, Entity entity){
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](uint64_t value){
        for (int i = 0; i < 8; i++){
            hash ^= (value >> (i * 8)) & 0xFF;
            hash *= 1099511628211ull;
        }
    };
    auto mixFloat = [&mix](float value){
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        mix(bits);
    };

    for (Entity source : meshSourceEntities(scene, entity)){
        mix(source);
        const Matrix4 toModel = meshToModelMatrix(scene, entity, source);
        for (int i = 0; i < 16; i++){
            mixFloat(static_cast<const float*>(toModel)[i]);
        }
        MeshComponent& mesh = scene->getComponent<MeshComponent>(source);
        for (const MeshSourceView& view : collectMeshSourceViews(&mesh)){
            mix((uint64_t)(uintptr_t)view.vertexBuffer->getData());
            mix(view.vertexAttr.getOffset());
            mix(view.vertexAttr.getCount());
        }
        // a rebuild into the same buffer, like a resized box, still moves the bounds
        for (int c = 0; c < 3; c++){
            mixFloat(mesh.verticesAABB.getMinimum()[c]);
            mixFloat(mesh.verticesAABB.getMaximum()[c]);
        }
    }

    return hash;
}

bool PhysicsSystem::getMeshConvexHull(Scene* scene, Entity entity, std::vector<Vector4>& planes, std::vector<Vector3>& points){
    planes.clear();
    points.clear();

#ifdef DORIAX_PHYSICS_3D
    JPH::Array<JPH::Vec3> vertices;
    AABB bounds;
    for (Entity source : meshSourceEntities(scene, entity)){
        const Matrix4 toModel = meshToModelMatrix(scene, entity, source);
        std::set<VertexRange> addedRanges;

        for (MeshSourceView& view : collectMeshSourceViews(scene->findComponent<MeshComponent>(source))){
            if (!addedRanges.insert(vertexRange(view)).second) continue;

            int verticesize = int(view.vertexAttr.getCount());
            for (int i = 0; i < verticesize; i++){
                Vector3 vertice = toModel * view.vertexBuffer->getVector3(&view.vertexAttr, i);
                vertices.push_back(JPH::Vec3(vertice.x, vertice.y, vertice.z));
                bounds.merge(vertice);
            }
        }
    }

    // also while its model is still loading
    if (vertices.empty())
        return false;

    // vertices closer to the hull than a ten-thousandth of its size are left out
    JPH::ConvexHullBuilder builder(vertices);
    const char* error = nullptr;
    const JPH::ConvexHullBuilder::EResult result = builder.Initialize(INT_MAX, std::max(bounds.getSize().length() * 1.0e-4f, 1.0e-6f), error);
    if (result != JPH::ConvexHullBuilder::EResult::Success && result != JPH::ConvexHullBuilder::EResult::MaxVerticesReached){
        Log::warn("Cannot build a convex hull for entity %u: %s", entity, error ? error : "flat mesh");
        return false;
    }

    std::set<int> used;
    for (const JPH::ConvexHullBuilder::Face* face : builder.GetFaces()){
        if (face->mRemoved) continue;

        const JPH::Vec3 normal = face->mNormal.Normalized();
        planes.push_back(Vector4(normal.GetX(), normal.GetY(), normal.GetZ(), normal.Dot(face->mCentroid)));

        const JPH::ConvexHullBuilder::Edge* edge = face->mFirstEdge;
        do{
            used.insert(edge->mStartIdx);
            edge = edge->mNextEdge;
        }while (edge != face->mFirstEdge);
    }
    for (int index : used){
        points.push_back(Vector3(vertices[index].GetX(), vertices[index].GetY(), vertices[index].GetZ()));
    }

    return !planes.empty();
#else
    Log::warn("Cannot build a convex hull for entity %u without 3D physics", entity);
    return false;
#endif
}

void PhysicsSystem::getMeshTriangles(Scene* scene, Entity entity, const Matrix4& matrix, std::vector<Vector3>& corners){
    for (Entity source : meshSourceEntities(scene, entity)){
        const Matrix4 toTarget = matrix * meshToModelMatrix(scene, entity, source);

        for (MeshSourceView& view : collectMeshSourceViews(scene->findComponent<MeshComponent>(source))){
            const bool wide = view.indexBuffer && view.indexAttr.getDataType() == AttributeDataType::UNSIGNED_INT;
            const size_t count = view.indexBuffer ? view.indexAttr.getCount() : view.vertexAttr.getCount();
            for (size_t i = 0; i < count / 3 * 3; i++){
                size_t index = i;
                if (view.indexBuffer){
                    index = wide ? view.indexBuffer->getUInt32(&view.indexAttr, i) : view.indexBuffer->getUInt16(&view.indexAttr, i);
                }
                corners.push_back(toTarget * view.vertexBuffer->getVector3(&view.vertexAttr, index));
            }
        }
    }
}

std::vector<Rect> PhysicsSystem::getTilemapCollisionRects(const TilemapComponent& tilemap){
    std::vector<Rect> rects;
    for (unsigned int i = 0; i < tilemap.numTiles; i++){
        const TileData& tile = tilemap.tiles[i];
        if (tile.rectId < 0 || (unsigned int)tile.rectId >= tilemap.numTilesRect || !tilemap.tilesRect[tile.rectId].collision)
            continue;
        if (tile.width > 0 && tile.height > 0)
            rects.push_back(Rect(tile.position.x, tile.position.y, tile.width, tile.height));
    }

    // rows first, then rows of the same span on top of each other
    return mergeRectsAlong(mergeRectsAlong(rects, 0), 1);
}

#ifdef DORIAX_PHYSICS_3D
Vector3 PhysicsSystem::absScale(const Vector3& scale){
    return Vector3(std::fabs(scale.x), std::fabs(scale.y), std::fabs(scale.z));
}
#endif

#ifdef DORIAX_PHYSICS_2D
Vector2 PhysicsSystem::absScale2D(const Vector2& scale){
    return Vector2(std::fabs(scale.x), std::fabs(scale.y));
}

float PhysicsSystem::maxScaleXY(const Vector2& scale){
    return std::max(scale.x, scale.y);
}
#endif

#ifdef DORIAX_PHYSICS_3D
float PhysicsSystem::maxScaleXZ(const Vector3& scale){
    return std::max(scale.x, scale.z);
}

float PhysicsSystem::maxScaleXYZ(const Vector3& scale){
    return std::max(scale.x, std::max(scale.y, scale.z));
}

JPH::Quat PhysicsSystem::toValidatedJoltRotation(const Quaternion& rotation, Entity entity, int shapeIndex){
    const double w = rotation.w;
    const double x = rotation.x;
    const double y = rotation.y;
    const double z = rotation.z;
    const double lengthSquared = w * w + x * x + y * y + z * z;

    constexpr double minimumLengthSquared = 1.0e-12;
    if (!std::isfinite(lengthSquared) || lengthSquared <= minimumLengthSquared){
        if (reportedInvalidRotations.insert(entity).second){
            const std::string entityName = scene->getEntityName(entity);
            if (shapeIndex < 0){
                Log::error(
                    "Body3D entity %u (%s) has an invalid transform rotation quaternion "
                    "(w=%g, x=%g, y=%g, z=%g). Using identity before passing it to Jolt.",
                    entity, entityName.c_str(), w, x, y, z);
            }else{
                Log::error(
                    "Body3D entity %u (%s) has an invalid shape %d rotation quaternion "
                    "(w=%g, x=%g, y=%g, z=%g). Using identity before passing it to Jolt.",
                    entity, entityName.c_str(), shapeIndex, w, x, y, z);
            }
        }
        return JPH::Quat::sIdentity();
    }

    // Jolt requires rotation quaternions to have unit length. Normalize at the
    // integration boundary in every build so Release editor and Debug exports
    // behave consistently instead of relying on Jolt's debug-only assertion.
    // Jolt's tolerance is applied to squared length (Vec4::IsNormalized).
    constexpr double joltNormalizationTolerance = 1.0e-5;
    if (std::abs(lengthSquared - 1.0) > joltNormalizationTolerance
        && warnedNonNormalizedRotations.insert(entity).second){
        const std::string entityName = scene->getEntityName(entity);
        if (shapeIndex < 0){
            Log::warn(
                "Body3D entity %u (%s) has a non-normalized transform rotation quaternion "
                "(squared length=%g). Normalizing it before passing it to Jolt.",
                entity, entityName.c_str(), lengthSquared);
        }else{
            Log::warn(
                "Body3D entity %u (%s) has a non-normalized shape %d rotation quaternion "
                "(squared length=%g). Normalizing it before passing it to Jolt.",
                entity, entityName.c_str(), shapeIndex, lengthSquared);
        }
    }

    const double inverseLength = 1.0 / std::sqrt(lengthSquared);
    return JPH::Quat(
        static_cast<float>(x * inverseLength),
        static_cast<float>(y * inverseLength),
        static_cast<float>(z * inverseLength),
        static_cast<float>(w * inverseLength));
}

JPH::EMotionQuality PhysicsSystem::getBody3DMotionQualityToJolt(Body3DMotionQuality motionQuality){
    switch (motionQuality){
        case Body3DMotionQuality::LINEAR_CAST:
            return JPH::EMotionQuality::LinearCast;
        case Body3DMotionQuality::DISCRETE:
        default:
            return JPH::EMotionQuality::Discrete;
    }
}
#endif

PhysicsSystem::PhysicsSystem(Scene* scene): SubSystem(scene){
#ifdef DORIAX_PHYSICS_2D
	signature.set(scene->getComponentId<Body2DComponent>());
#endif

	this->scene = scene;

    // Default gravity comes from SceneSettings, the single source of truth for scene-setting
    // defaults. The live gravity value is then owned/mutated here (pushed to the Box2D/Jolt
    // worlds); serialization and the editor overwrite it via setGravity2D/3D.
    SceneSettings settingsDefaults;
    this->gravity2D = settingsDefaults.gravity2D;
    this->gravity3D = settingsDefaults.gravity3D;
#ifdef DORIAX_PHYSICS_2D
    this->pointsToMeterScale2D = 64.0;

    // The Box2D world is created lazily (see ensureWorld2D): Box2D's global b2_worlds[] pool is
    // capped at B2_MAX_WORLDS (128) and is not thread-safe. Editor preview/thumbnail/gizmo scenes
    // (and pure-3D scenes) have no 2D bodies, so they must not consume a world slot.
    world2D = b2_nullWorldId;
#endif

#ifdef DORIAX_PHYSICS_3D
    // https://github.com/jrouwe/JoltPhysics/issues/244
    // Jolt globals are initialized once per process (see helper).
    ensureJoltGlobalInit();

    // the Jolt world waits for its first use (see ensureWorld3D)
    broad_phase_layer_interface = new JoltBroadPhaseLayerInterface(MAX_BROADPHASELAYER_3D);
    object_vs_broadphase_layer_filter = new JoltObjectVsBroadPhaseLayerFilter(*broad_phase_layer_interface);
    object_vs_object_layer_filter = new JoltObjectLayerPairFilter();

    // Shared across all scenes (created once); physics updates are sequential on the main thread.
    temp_allocator = &sharedPhysicsTempAllocator();
    job_system = &sharedPhysicsJobSystem();

    activationListener3D = new JoltActivationListener(scene, this);
    contactListener3D = new JoltContactListener(scene, this);
    softBodyListener3D = new JoltSoftBodyContactListener(scene);
    characterCollision3D = new JoltCharacterCollision(scene);
    characterListener3D = new JoltCharacterListener(scene, this);

    lock3DBodies = true;
#endif
}

#ifdef DORIAX_PHYSICS_3D
void PhysicsSystem::ensureWorld3D(){
    if (world3DReady){
        return;
    }
    world3DReady = true;

    const unsigned int cNumBodyMutexes = 0;
    world3D.Init(MAX_BODIES_3D, cNumBodyMutexes, MAX_BODY_PAIRS_3D, MAX_CONTACT_CONSTRAINTS_3D, *broad_phase_layer_interface, *object_vs_broadphase_layer_filter, *object_vs_object_layer_filter);
    world3D.SetGravity(JPH::Vec3(gravity3D.x, gravity3D.y, gravity3D.z));
    world3D.SetBodyActivationListener(activationListener3D);
    world3D.SetContactListener(contactListener3D);
    world3D.SetSoftBodyContactListener(softBodyListener3D);
}
#endif

#ifdef DORIAX_PHYSICS_2D
void PhysicsSystem::ensureWorld2D(){
    if (b2World_IsValid(world2D)){
        return;
    }

    b2SetLogCallback(Box2DAux::LogMessage);

    b2WorldDef worldDef = b2DefaultWorldDef();
    worldDef.gravity = {this->gravity2D.x, this->gravity2D.y};
    world2D = b2CreateWorld(&worldDef);

    if (!b2World_IsValid(world2D)){
        Log::error("Could not create Box2D world: the global world pool is exhausted");
        return;
    }

    // a reused contact would skip preSolve2D and keep its old material
    b2World_SetContactRecycleDistance(world2D, 0.0f);

    b2World_SetPreSolveCallback(world2D, Box2DAux::PreSolve, Box2DAux::PreContinuous, scene);
    // TODO: could there be a performance issue by checking this often?
    b2World_SetCustomFilterCallback(world2D, Box2DAux::CollisionFilter, scene);
}

bool PhysicsSystem::isSteppingWorld2D() const{
    return steppingWorld2D;
}

void PhysicsSystem::flushPendingDestroys2D(){
    // joints first, a destroyed body takes its joints along
    for (const b2JointId& jointId : pendingJointDestroy2D){
        b2DestroyJoint(jointId);
    }
    pendingJointDestroy2D.clear();

    for (const b2BodyId& bodyId : pendingBodyDestroy2D){
        b2DestroyBody(bodyId);
    }
    pendingBodyDestroy2D.clear();
}
#endif

PhysicsSystem::~PhysicsSystem(){
#ifdef DORIAX_PHYSICS_3D
    flushPendingDestroys3D();
    for (JPH::CharacterVirtual* character : characterCollision3D->mCharacters){
        delete character;
    }
    for (JPH::Ragdoll* ragdoll : ragdolls3D){
        ragdoll->RemoveFromPhysicsSystem();
        delete ragdoll;
    }
#endif
#ifdef DORIAX_PHYSICS_2D
    if (b2World_IsValid(world2D)){
        b2DestroyWorld(world2D);
    }
    world2D = b2_nullWorldId;
#endif

#ifdef DORIAX_PHYSICS_3D
    delete activationListener3D;
    delete contactListener3D;
    delete softBodyListener3D;
    delete characterCollision3D;
    delete characterListener3D;

    //delete world3D;
    // temp_allocator and job_system are process-shared singletons (see constructor); not owned here.
    delete broad_phase_layer_interface;
    delete object_vs_broadphase_layer_filter;
    delete object_vs_object_layer_filter;

    //delete JPH::Factory::sInstance;
    //JPH::UnregisterTypes();
#endif
}

Vector2 PhysicsSystem::getGravity2D() const{
    return gravity2D;
}

void PhysicsSystem::setGravity2D(Vector2 gravity){
    if (this->gravity2D != gravity){
        this->gravity2D = gravity;
#ifdef DORIAX_PHYSICS_2D
        if (b2World_IsValid(world2D)){
            b2World_SetGravity(world2D, {gravity.x, gravity.y});
        }
#endif
    }
}

void PhysicsSystem::setGravity2D(float x, float y){
    setGravity2D(Vector2(x, y));
}

Vector3 PhysicsSystem::getGravity3D() const{
    return gravity3D;
}

void PhysicsSystem::setGravity3D(Vector3 gravity){
    if (this->gravity3D != gravity){
        this->gravity3D = gravity;
#ifdef DORIAX_PHYSICS_3D
        world3D.SetGravity(JPH::Vec3(gravity.x, gravity.y, gravity.z));
#endif
    }
}

void PhysicsSystem::setGravity3D(float x, float y, float z){
    setGravity3D(Vector3(x, y, z));
}

Vector3 PhysicsSystem::getGravity() const{
    return gravity3D;
}

void PhysicsSystem::setGravity(Vector3 gravity){
    setGravity2D(Vector2(gravity.x, gravity.y));
    setGravity3D(gravity);
}

void PhysicsSystem::setGravity(float x, float y){
    setGravity(Vector3(x, y, 0));
}

void PhysicsSystem::setGravity(float x, float y, float z){
    setGravity(Vector3(x, y, z));
}

void PhysicsSystem::clearSubscriptions(){
#ifdef DORIAX_PHYSICS_2D
    beginContact2D.clear();
    endContact2D.clear();
    beginSensorContact2D.clear();
    endSensorContact2D.clear();
    hitContact2D.clear();
    preSolve2D.clear();
    shouldCollide2D.clear();
#endif
#ifdef DORIAX_PHYSICS_3D
    onBodyActivated3D.clear();
    onBodyDeactivated3D.clear();
    onContactAdded3D.clear();
    onContactPersisted3D.clear();
    onContactRemoved3D.clear();
    shouldCollide3D.clear();
    // queued for the ones just cleared
    activationListener3D->clear();
    characterListener3D->clear();
#endif
}

void PhysicsSystem::removeSubscriptionsByTag(const std::string& substring){
#ifdef DORIAX_PHYSICS_2D
    beginContact2D.removeByTagSubstring(substring);
    endContact2D.removeByTagSubstring(substring);
    beginSensorContact2D.removeByTagSubstring(substring);
    endSensorContact2D.removeByTagSubstring(substring);
    hitContact2D.removeByTagSubstring(substring);
    preSolve2D.removeByTagSubstring(substring);
    shouldCollide2D.removeByTagSubstring(substring);
#endif
#ifdef DORIAX_PHYSICS_3D
    onBodyActivated3D.removeByTagSubstring(substring);
    onBodyDeactivated3D.removeByTagSubstring(substring);
    onContactAdded3D.removeByTagSubstring(substring);
    onContactPersisted3D.removeByTagSubstring(substring);
    onContactRemoved3D.removeByTagSubstring(substring);
    shouldCollide3D.removeByTagSubstring(substring);
#endif
}

void PhysicsSystem::setInterpolation(bool interpolation){
    this->interpolation = interpolation;
}

bool PhysicsSystem::isInterpolation() const{
    return interpolation;
}

#ifdef DORIAX_PHYSICS_2D
float PhysicsSystem::getPointsToMeterScale2D() const{
    return pointsToMeterScale2D;
}

void PhysicsSystem::setPointsToMeterScale2D(float pointsToMeterScale2D){
    this->pointsToMeterScale2D = pointsToMeterScale2D;
}

void PhysicsSystem::explode2D(Vector2 position, float radius, float falloff, float impulsePerLength){
    explode2D(position, radius, falloff, impulsePerLength, 0xFFFF);
}

void PhysicsSystem::explode2D(Vector2 position, float radius, float falloff, float impulsePerLength, uint16_t maskBits){
    if (!b2World_IsValid(world2D)){
        return;
    }

    if (steppingWorld2D){
        Log::error("Cannot explode while the 2D physics world is stepping");
        return;
    }

    b2ExplosionDef explosionDef = b2DefaultExplosionDef();
    explosionDef.maskBits = maskBits;
    explosionDef.position = {position.x / pointsToMeterScale2D, position.y / pointsToMeterScale2D};
    explosionDef.radius = radius / pointsToMeterScale2D;
    explosionDef.falloff = falloff / pointsToMeterScale2D;
    explosionDef.impulsePerLength = impulsePerLength;

    b2World_Explode(world2D, &explosionDef);
}

bool PhysicsSystem::applyWind2D(const Body2DComponent& body, int shapeIndex, b2Vec2 wind, float drag, float lift, bool wake){
    if (!b2IsValidVec2(wind) || !b2IsValidFloat(drag) || !b2IsValidFloat(lift)){
        return false;
    }
    // Box2D asserts on a disabled body, and the world is locked while stepping
    if (steppingWorld2D || !b2Body_IsValid(body.body) || !b2Body_IsEnabled(body.body)){
        return true;
    }
    if (b2Body_GetType(body.body) != b2_dynamicBody || (!wake && !b2Body_IsAwake(body.body))){
        return true;
    }

    size_t first = (shapeIndex < 0) ? 0 : (size_t)shapeIndex;
    size_t last = (shapeIndex < 0) ? body.numShapes : std::min(first + 1, body.numShapes);
    for (size_t i = first; i < last; i++){
        const Shape2D& shape = body.shapes[i];
        // sensors feel no air, Box2D skips segments and chains itself
        auto blow = [&](b2ShapeId shapeId){
            if (b2Shape_IsValid(shapeId) && !b2Shape_IsSensor(shapeId)){
                b2Shape_ApplyWind(shapeId, wind, drag, lift, wake);
            }
        };
        blow(shape.shape);
        for (b2ShapeId tileShape : shape.tileShapes){
            blow(tileShape);
        }
    }

    return true;
}

void PhysicsSystem::applySceneWind2D(){
    Vector2 velocity = scene->getWind2DVelocity();
    b2Vec2 wind = {velocity.x / pointsToMeterScale2D, velocity.y / pointsToMeterScale2D};

    auto bodies2d = scene->getComponentArray<Body2DComponent>();
    for (size_t i = 0; i < bodies2d->size(); i++){
        const Body2DComponent& body = bodies2d->getComponentFromIndex(i);
        if (body.affectedByWind){
            applyWind2D(body, -1, wind, body.windDrag, body.windLift, body.windWake);
        }
    }
}
#endif

#ifdef DORIAX_PHYSICS_3D
void PhysicsSystem::setLock3DBodies(bool lock3DBodies){
    this->lock3DBodies = lock3DBodies;
}

bool PhysicsSystem::isLock3DBodies() const{
    return this->lock3DBodies;
}

// The step wins over lock3DBodies: a script re-arming the flag from a callback would
// otherwise restore the deadlock. Activation and character callbacks too: Jolt may hold bodies.
bool PhysicsSystem::useLockedInterfaces3D() const{
    return lock3DBodies && !steppingWorld3D && !insideCallback3D;
}

JPH::BodyInterface& PhysicsSystem::getBodyInterface3D(){
    ensureWorld3D();
    return useLockedInterfaces3D() ? world3D.GetBodyInterface() : world3D.GetBodyInterfaceNoLock();
}

const JPH::BodyLockInterface& PhysicsSystem::getBodyLockInterface3D(){
    ensureWorld3D();
    return useLockedInterfaces3D() ? static_cast<const JPH::BodyLockInterface&>(world3D.GetBodyLockInterface())
                                   : static_cast<const JPH::BodyLockInterface&>(world3D.GetBodyLockInterfaceNoLock());
}

const JPH::NarrowPhaseQuery& PhysicsSystem::getNarrowPhaseQuery3D(){
    ensureWorld3D();
    return useLockedInterfaces3D() ? world3D.GetNarrowPhaseQuery() : world3D.GetNarrowPhaseQueryNoLock();
}

bool PhysicsSystem::isSteppingWorld3D() const{
    return steppingWorld3D;
}

bool PhysicsSystem::hasWorld3D() const{
    return world3DReady;
}

void PhysicsSystem::flushPendingDestroys3D(){
    if (!world3DReady){
        return;
    }
    for (const JPH::Ref<JPH::TwoBodyConstraint>& constraint : pendingJointDestroy3D){
        world3D.RemoveConstraint(constraint);
    }
    pendingJointDestroy3D.clear();

    for (const JPH::Ref<JPH::VehicleConstraint>& vehicle : pendingVehicleDestroy3D){
        world3D.RemoveStepListener(vehicle);
        world3D.RemoveConstraint(vehicle);
    }
    pendingVehicleDestroy3D.clear();

    JPH::BodyInterface& body_interface = getBodyInterface3D();
    for (const JPH::BodyID& bodyId : pendingBodyDestroy3D){
        if (body_interface.IsAdded(bodyId)){
            body_interface.RemoveBody(bodyId);
        }
        body_interface.DestroyBody(bodyId);
    }
    pendingBodyDestroy3D.clear();

    for (JPH::CharacterVirtual* character : pendingCharacterDestroy3D){
        delete character;
    }
    pendingCharacterDestroy3D.clear();

    for (JPH::Ragdoll* ragdoll : pendingRagdollDestroy3D){
        ragdoll->RemoveFromPhysicsSystem();
        delete ragdoll;
    }
    pendingRagdollDestroy3D.clear();
}
#endif

#ifdef DORIAX_PHYSICS_2D
void PhysicsSystem::updateTransformFromBody2D(Entity entity, Body2DComponent& body, float alpha, bool writePosition, bool writeRotation){
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!transform || !b2Body_IsValid(body.body) || (!writePosition && !writeRotation)){
        return;
    }

    b2Transform bTransform = b2Body_GetTransform(body.body);
    if (interpolation && alpha < 1.0f){
        const b2Transform& previous = body.previousTransform;
        bTransform.p = previous.p + (bTransform.p - previous.p) * alpha;
        if (previous.q.c != bTransform.q.c || previous.q.s != bTransform.q.s){
            bTransform.q = b2NLerp(previous.q, bTransform.q, alpha);
        }
    }

    // Box2D does not own Z, it is kept from the local position
    Transform* parent = (transform->parent != NULL_ENTITY) ? scene->findComponent<Transform>(transform->parent) : NULL;
    float z = parent ? (parent->modelMatrix * transform->position).z : transform->position.z;
    Vector3 position(bTransform.p.x * pointsToMeterScale2D, bTransform.p.y * pointsToMeterScale2D, z);
    Quaternion rotation(Angle::radToDefault(b2Rot_GetAngle(bTransform.q)), Vector3(0, 0, 1));

    setTransformWorldPose(scene, *transform, writePosition ? &position : NULL, writeRotation ? &rotation : NULL);
    if (writePosition){
        body.syncedPosition = position;
    }
    if (writeRotation){
        body.syncedRotation = rotation;
    }
}
#endif

#ifdef DORIAX_PHYSICS_3D
void PhysicsSystem::updateTransformFromBody3D(Entity entity, Body3DComponent& body, float alpha, bool writePosition, bool writeRotation){
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!transform || body.body.IsInvalid() || (!writePosition && !writeRotation)){
        return;
    }

    JPH::RVec3 jPosition;
    JPH::Quat jRotation;
    getBodyInterface3D().GetPositionAndRotation(body.body, jPosition, jRotation);
    if (std::isnan(jPosition.GetX()) || std::isnan(jPosition.GetY()) || std::isnan(jPosition.GetZ())){
        return;
    }

    Vector3 position(jPosition.GetX(), jPosition.GetY(), jPosition.GetZ());
    Quaternion rotation(jRotation.GetW(), jRotation.GetX(), jRotation.GetY(), jRotation.GetZ());
    if (interpolation && alpha < 1.0f){
        position = body.previousPosition.lerp(position, alpha);
        if (body.previousRotation != rotation){
            rotation = Quaternion::slerp(alpha, body.previousRotation, rotation);
        }
    }

    setTransformWorldPose(scene, *transform, writePosition ? &position : NULL, writeRotation ? &rotation : NULL);
    if (writePosition){
        body.syncedPosition = position;
    }
    if (writeRotation){
        body.syncedRotation = rotation;
    }
}

void PhysicsSystem::updateTransformFromCharacter3D(Entity entity, Character3DComponent& character, float alpha){
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!transform || !character.character){
        return;
    }

    JPH::RVec3 jPosition = character.character->GetPosition();
    Vector3 position(jPosition.GetX(), jPosition.GetY(), jPosition.GetZ());
    if (interpolation && alpha < 1.0f){
        position = character.previousPosition.lerp(position, alpha);
    }

    setTransformWorldPose(scene, *transform, &position, NULL);
    character.syncedPosition = position;
}
#endif

#ifdef DORIAX_PHYSICS_2D
void PhysicsSystem::updateBody2DPosition(Signature signature, Entity entity, Body2DComponent& body, float stepTime){
    if (signature.test(scene->getComponentId<Transform>())){
        Transform& transform = scene->getComponent<Transform>(entity);
        if (b2Body_IsValid(body.body)){

            if (body.newBody){
                resolveWorldPose(scene, entity);
            }

            // only what was moved or turned or is on its way, physics keeps the rest
            const bool positionChanged = body.newBody || body.followingPosition || movedXY(transform, body);
            const bool rotationChanged = body.newBody || body.followingRotation || transform.worldRotation != body.syncedRotation;

            b2Transform bTransform = b2Body_GetTransform(body.body);
            b2Transform bNew = bTransform;
            if (positionChanged){
                bNew.p = {transform.worldPosition.x / pointsToMeterScale2D, transform.worldPosition.y / pointsToMeterScale2D};
            }
            if (rotationChanged){
                bNew.q = b2MakeRot(Angle::defaultToRad(transform.worldRotation.getRoll()));
            }
            // compared as rotations, Box2D angles do not round trip
            bool moved = bTransform.p != bNew.p || bTransform.q.c != bNew.q.c || bTransform.q.s != bNew.q.s;
            const bool follow = moved && stepTime > 0.0f && body.type == BodyType::KINEMATIC && !body.newBody;

            if (follow){
                // a velocity carries and pushes other bodies, spread over the steps left in the frame
                float duration = stepTime * Engine::getFixedStepsLeft();
                if (positionChanged){
                    b2Body_SetLinearVelocity(body.body, (bNew.p - bTransform.p) * (1.0f / duration));
                }
                if (rotationChanged){
                    b2Body_SetAngularVelocity(body.body, b2RelativeAngle(bTransform.q, bNew.q) / duration);
                }
                b2Body_SetAwake(body.body, true);
            }else{
                if (moved){
                    b2Body_SetTransform(body.body, bNew.p, bNew.q);
                    b2Body_SetAwake(body.body, true);
                }
                // what the transform asked for is the body's now
                body.syncedPosition = transform.worldPosition;
                body.syncedRotation = transform.worldRotation;
            }

            // a part that stops following stops moving
            if (body.followingPosition && !(follow && positionChanged)){
                b2Body_SetLinearVelocity(body.body, b2Vec2_zero);
            }
            if (body.followingRotation && !(follow && rotationChanged)){
                b2Body_SetAngularVelocity(body.body, 0.0f);
            }
            body.followingPosition = follow && positionChanged;
            body.followingRotation = follow && rotationChanged;

            // drawn from here to the step's end, a moved part at once
            const b2Transform current = b2Body_GetTransform(body.body);
            if (stepTime > 0.0f || positionChanged){
                body.previousTransform.p = current.p;
            }
            if (stepTime > 0.0f || rotationChanged){
                body.previousTransform.q = current.q;
            }
        }
    }
}
#endif

#ifdef DORIAX_PHYSICS_3D
void PhysicsSystem::updateBody3DPosition(Signature signature, Entity entity, Body3DComponent& body, float stepTime){
    if (signature.test(scene->getComponentId<Transform>())){
        Transform& transform = scene->getComponent<Transform>(entity);
        if (!body.body.IsInvalid()){
            if (body.newBody){
                resolveWorldPose(scene, entity);
            }

            // only what was moved or turned or is on its way, physics keeps the rest
            const bool positionChanged = body.newBody || body.followingPosition || transform.worldPosition != body.syncedPosition;
            const bool rotationChanged = body.newBody || body.followingRotation || transform.worldRotation != body.syncedRotation;

            JPH::BodyInterface &body_interface = world3D.GetBodyInterfaceNoLock();
            JPH::Vec3 jPosition;
            JPH::Quat jQuat;
            body_interface.GetPositionAndRotation(body.body, jPosition, jQuat);
            JPH::Vec3 jNewPosition = jPosition;
            JPH::Quat jNewQuat = jQuat;
            if (positionChanged){
                jNewPosition = JPH::Vec3(transform.worldPosition.x, transform.worldPosition.y, transform.worldPosition.z);
            }
            if (rotationChanged){
                jNewQuat = toValidatedJoltRotation(transform.worldRotation, entity, -1);
            }
            bool moved = jPosition != jNewPosition || jQuat != jNewQuat;
            const bool follow = moved && stepTime > 0.0f && body.type == BodyType::KINEMATIC && !body.newBody;

            if (follow){
                // a velocity carries and pushes other bodies, spread over the steps left in the frame
                float fraction = 1.0f / Engine::getFixedStepsLeft();
                JPH::Vec3 angularVelocity = body_interface.GetAngularVelocity(body.body);
                // a turn alone keeps its velocity, turning around the origin
                if (positionChanged || body.followingPosition){
                    body.keptVelocity = Vector3::ZERO;
                }else if (!body.followingRotation){
                    JPH::Vec3 linearVelocity = body_interface.GetLinearVelocity(body.body);
                    body.keptVelocity = Vector3(linearVelocity.GetX(), linearVelocity.GetY(), linearVelocity.GetZ());
                }
                JPH::Vec3 keptVelocity(body.keptVelocity.x, body.keptVelocity.y, body.keptVelocity.z);
                JPH::Vec3 stepPosition = positionChanged ? jPosition + (jNewPosition - jPosition) * fraction : jPosition + keptVelocity * stepTime;
                JPH::Quat stepRotation = jQuat.SLERP(jNewQuat, fraction).Normalized();
                body_interface.MoveKinematic(body.body, stepPosition, stepRotation, stepTime);
                // a turn of its own goes on
                if (!rotationChanged && !body.followingRotation){
                    body_interface.SetAngularVelocity(body.body, angularVelocity);
                }
            }else{
                if (moved){
                    wakeRestingOn3D(body.body);
                    body_interface.SetPositionAndRotation(body.body, jNewPosition, jNewQuat, JPH::EActivation::Activate);
                }
                if (body.followingPosition || body.followingRotation){
                    body_interface.SetLinearVelocity(body.body, JPH::Vec3(body.keptVelocity.x, body.keptVelocity.y, body.keptVelocity.z));
                }
                if (body.followingRotation){
                    body_interface.SetAngularVelocity(body.body, JPH::Vec3::sZero());
                }
                // what the transform asked for is the body's now
                body.syncedPosition = transform.worldPosition;
                body.syncedRotation = transform.worldRotation;
            }
            body.followingPosition = follow && positionChanged;
            body.followingRotation = follow && rotationChanged;

            // drawn from here to the step's end, a moved part at once
            body_interface.GetPositionAndRotation(body.body, jPosition, jQuat);
            if (stepTime > 0.0f || positionChanged){
                body.previousPosition = Vector3(jPosition.GetX(), jPosition.GetY(), jPosition.GetZ());
            }
            if (stepTime > 0.0f || rotationChanged){
                body.previousRotation = Quaternion(jQuat.GetW(), jQuat.GetX(), jQuat.GetY(), jQuat.GetZ());
            }
        }
    }
}

// the water surface under the center of mass, with the waves of the frame about to be drawn
void PhysicsSystem::applyBuoyancy3D(float dt){
    auto waters = scene->getComponentArray<WaterComponent>();
    if (waters->size() == 0)
        return;

    JPH::BodyInterface &body_interface = world3D.GetBodyInterfaceNoLock();

    auto bodies3d = scene->getComponentArray<Body3DComponent>();
    for (int i = 0; i < bodies3d->size(); i++){
        Body3DComponent& body = bodies3d->getComponentFromIndex(i);
        if (body.buoyancy <= 0.0f || body.type != BodyType::DYNAMIC || body.body.IsInvalid())
            continue;

        const JPH::RVec3 center = body_interface.GetCenterOfMassPosition(body.body);
        const float x = center.GetX();
        const float y = center.GetY();
        const float z = center.GetZ();

        if (isKeptDry(scene, bodies3d->getEntity(i), Vector3(x, y, z)))
            continue;

        // where waters overlap the highest bottom wins, so a pool over a lake floats only its own bodies
        const WaterComponent* found = nullptr;
        float foundLevel = 0.0f;
        float foundBottom = 0.0f;
        for (int j = 0; j < waters->size(); j++){
            const WaterComponent& water = waters->getComponentFromIndex(j);
            Transform* transform = scene->findComponent<Transform>(waters->getEntity(j));
            const AABB& area = water.worldAABB;
            if (!water.buoyancy || !transform || x < area.getMinimum().x || x > area.getMaximum().x ||
                    z < area.getMinimum().z || z > area.getMaximum().z)
                continue;

            const float level = transform->worldPosition.y;
            const float bottom = (water.buoyancyDepth > 0.0f) ? level - water.buoyancyDepth : std::numeric_limits<float>::lowest();
            if (y < bottom || (found && bottom <= foundBottom))
                continue;

            found = &water;
            foundLevel = level;
            foundBottom = bottom;
        }
        if (!found)
            continue;

        Vector3 normal;
        const float height = foundLevel + RenderSystem::getWaterSurfaceOffset(*found, x, z, &normal).y;
        body_interface.ApplyBuoyancyImpulse(body.body, JPH::RVec3(x, height, z), JPH::Vec3(normal.x, normal.y, normal.z),
            body.buoyancy, body.waterDrag, body.waterAngularDrag, JPH::Vec3::sZero(), world3D.GetGravity(), dt);
    }
}
#endif

// The update loop retries what fails every step, so it only logs once
void PhysicsSystem::logRetry(bool& logged, Entity entity, const std::string& message){
    if (!logged){
        Log::error("Entity %u (%s): %s", entity, scene->getEntityName(entity).c_str(), message.c_str());
        logged = true;
    }
}

#ifdef DORIAX_PHYSICS_2D
bool PhysicsSystem::loadJoint2D(Entity entity, Joint2DComponent& joint){
    ensureWorld2D();
    if (!b2World_IsValid(world2D)){
        return false;
    }

    if (b2Joint_IsValid(joint.joint)){
        destroyJoint2D(joint);
    }

    if (joint.bodyA == NULL_ENTITY || joint.bodyB == NULL_ENTITY){
        return false;
    }

    // a body that's gone can come back, and the joint with it
    if (!scene->findComponent<Body2DComponent>(joint.bodyA) || !scene->findComponent<Body2DComponent>(joint.bodyB)){
        logRetry(joint.loggedWait, entity, "cannot create joint, bodyA or bodyB has no 2D Body");
        return false;
    }

    switch (joint.type){
        case Joint2DType::DISTANCE:
            return loadDistanceJoint2D(entity, joint, joint.bodyA, joint.bodyB, joint.anchorA, joint.anchorB, joint.autoAnchors, joint.rope);
        case Joint2DType::REVOLUTE:
            return loadRevoluteJoint2D(entity, joint, joint.bodyA, joint.bodyB, joint.anchorA);
        case Joint2DType::PRISMATIC:
            return loadPrismaticJoint2D(entity, joint, joint.bodyA, joint.bodyB, joint.anchorA, joint.axis);
        case Joint2DType::MOUSE:
            return loadMouseJoint2D(entity, joint, joint.bodyA, joint.bodyB, joint.target);
        case Joint2DType::WHEEL:
            return loadWheelJoint2D(entity, joint, joint.bodyA, joint.bodyB, joint.anchorA, joint.axis);
        case Joint2DType::WELD:
            return loadWeldJoint2D(entity, joint, joint.bodyA, joint.bodyB, joint.anchorA);
        case Joint2DType::MOTOR:
            return loadMotorJoint2D(entity, joint, joint.bodyA, joint.bodyB);
        default:
            return false;
    }
}
#endif

#ifdef DORIAX_PHYSICS_3D
static bool hasJointTargets3D(Scene* scene, const Joint3DComponent& joint){
    if (!scene->findComponent<Body3DComponent>(joint.bodyA) || !scene->findComponent<Body3DComponent>(joint.bodyB)){
        return false;
    }
    auto isType = [scene](Entity entity, Joint3DType type){
        const Joint3DComponent* target = scene->findComponent<Joint3DComponent>(entity);
        return target && target->type == type;
    };
    if (joint.type == Joint3DType::GEAR){
        return isType(joint.hingeA, Joint3DType::HINGE) && isType(joint.hingeB, Joint3DType::HINGE);
    }
    if (joint.type == Joint3DType::RACKANDPINON){
        return isType(joint.hinge, Joint3DType::HINGE) && isType(joint.slider, Joint3DType::PRISMATIC);
    }
    return true;
}

bool PhysicsSystem::loadJoint3D(Entity entity, Joint3DComponent& joint){
    // The step holds the constraint list; the update loop retries any joint without one.
    if (steppingWorld3D || insideCallback3D){
        Log::error("Cannot load a 3D joint during a physics step or callback, retrying next update");
        return false;
    }

    if (joint.joint){
        destroyJoint3D(joint);
    }

    if (joint.bodyA == NULL_ENTITY || joint.bodyB == NULL_ENTITY){
        return false;
    }

    // what's gone can come back, and the joint with it
    if (!hasJointTargets3D(scene, joint)){
        logRetry(joint.loggedWait, entity, "cannot create joint, a body or joint it needs is missing or of another type");
        return false;
    }

    if (!loadBody3D(joint.bodyA) || !loadBody3D(joint.bodyB)){
        logRetry(joint.loggedWait, entity, "cannot create joint, bodyA or bodyB has no valid shape");
        return false;
    }

    Body3DComponent& bodyAComp = scene->getComponent<Body3DComponent>(joint.bodyA);
    Body3DComponent& bodyBComp = scene->getComponent<Body3DComponent>(joint.bodyB);

    if (bodyAComp.body.IsInvalid() || bodyBComp.body.IsInvalid()){
        logRetry(joint.loggedWait, entity, "cannot create joint, bodyA or bodyB is invalid");
        return false;
    }

    if (joint.keptSettings && !joint.needUpdateJoint && loadKeptJoint3D(joint)){
        return true;
    }

    switch (joint.type){
        case Joint3DType::FIXED:
            return loadFixedJoint3D(joint, joint.bodyA, joint.bodyB);
        case Joint3DType::DISTANCE:
            return loadDistanceJoint3D(joint, joint.bodyA, joint.bodyB, joint.anchorA, joint.anchorB, joint.autoAnchors);
        case Joint3DType::POINT:
            return loadPointJoint3D(joint, joint.bodyA, joint.bodyB, joint.anchor);
        case Joint3DType::HINGE:
            return loadHingeJoint3D(joint, joint.bodyA, joint.bodyB, joint.anchor, joint.axis, joint.normal);
        case Joint3DType::CONE:
            return loadConeJoint3D(joint, joint.bodyA, joint.bodyB, joint.anchor, joint.twistAxis);
        case Joint3DType::PRISMATIC:
            return loadPrismaticJoint3D(joint, joint.bodyA, joint.bodyB, joint.axis, joint.limitsMin, joint.limitsMax);
        case Joint3DType::SWINGTWIST:
            return loadSwingTwistJoint3D(joint, joint.bodyA, joint.bodyB, joint.anchor, joint.twistAxis, joint.planeAxis, joint.normalHalfConeAngle, joint.planeHalfConeAngle, joint.twistMinAngle, joint.twistMaxAngle);
        case Joint3DType::SIXDOF:
            return loadSixDOFJoint3D(joint, joint.bodyA, joint.bodyB, joint.anchorA, joint.anchorB, joint.axisX, joint.axisY);
        case Joint3DType::PATH: {
            if (joint.pathPoints.size() < 2){
                logRetry(joint.loggedWait, entity, "cannot create path joint, it needs at least 2 path points");
                return false;
            }

            std::vector<Vector3> tangents;
            std::vector<Vector3> normals;
            tangents.reserve(joint.pathPoints.size());
            normals.reserve(joint.pathPoints.size());

            for (size_t i = 0; i < joint.pathPoints.size(); i++){
                size_t prev = (i == 0) ? (joint.isLooping ? joint.pathPoints.size() - 1 : 0) : i - 1;
                size_t next = (i + 1 >= joint.pathPoints.size()) ? (joint.isLooping ? 0 : joint.pathPoints.size() - 1) : i + 1;

                Vector3 tangent(
                    joint.pathPoints[next].x - joint.pathPoints[prev].x,
                    joint.pathPoints[next].y - joint.pathPoints[prev].y,
                    joint.pathPoints[next].z - joint.pathPoints[prev].z
                );

                float tangentLengthSq = tangent.x * tangent.x + tangent.y * tangent.y + tangent.z * tangent.z;
                if (tangentLengthSq < 1.0e-6f){
                    tangent = Vector3(1.0f, 0.0f, 0.0f);
                }else{
                    float invTangentLength = 1.0f / std::sqrt(tangentLengthSq);
                    tangent = Vector3(tangent.x * invTangentLength, tangent.y * invTangentLength, tangent.z * invTangentLength);
                }

                Vector3 normal = (std::fabs(tangent.y) < 0.999f) ? Vector3(0.0f, 1.0f, 0.0f) : Vector3(0.0f, 0.0f, 1.0f);
                float tangentDotNormal = tangent.x * normal.x + tangent.y * normal.y + tangent.z * normal.z;
                normal = Vector3(
                    normal.x - tangent.x * tangentDotNormal,
                    normal.y - tangent.y * tangentDotNormal,
                    normal.z - tangent.z * tangentDotNormal
                );

                float normalLengthSq = normal.x * normal.x + normal.y * normal.y + normal.z * normal.z;
                if (normalLengthSq < 1.0e-6f){
                    normal = Vector3(0.0f, 0.0f, 1.0f);
                }else{
                    float invNormalLength = 1.0f / std::sqrt(normalLengthSq);
                    normal = Vector3(normal.x * invNormalLength, normal.y * invNormalLength, normal.z * invNormalLength);
                }

                tangents.push_back(tangent);
                normals.push_back(normal);
            }

            return loadPathJoint3D(joint, joint.bodyA, joint.bodyB, joint.pathPoints, tangents, normals, joint.pathPosition, joint.isLooping);
        }
        case Joint3DType::GEAR:
            return loadGearJoint3D(joint, joint.bodyA, joint.bodyB, joint.hingeA, joint.hingeB, joint.numTeethGearA, joint.numTeethGearB);
        case Joint3DType::RACKANDPINON:
            return loadRackAndPinionJoint3D(joint, joint.bodyA, joint.bodyB, joint.hinge, joint.slider, joint.numTeethRack, joint.numTeethGear, joint.rackLength);
        case Joint3DType::PULLEY:
            return loadPulleyJoint3D(joint, joint.bodyA, joint.bodyB, joint.anchorA, joint.anchorB, joint.fixedPointA, joint.fixedPointB);
        default:
            return false;
    }
}
#endif

#ifdef DORIAX_PHYSICS_2D
bool PhysicsSystem::syncBody2DShapes(Entity entity, Body2DComponent& body){
    if (!b2Body_IsValid(body.body)){
        return false;
    }

    const Vector2 entityScale = entityWorldScale2D(scene, entity);
    const float radiusScale = maxScaleXY(absScale2D(entityScale));

    auto scaledPoint = [&](const Vector2& point){
        return point * entityScale;
    };

    auto toBox2DPoint = [&](const Vector2& point){
        return b2Vec2{point.x / pointsToMeterScale2D, point.y / pointsToMeterScale2D};
    };

    auto toBox2DRadius = [&](float radius){
        return radius * radiusScale / pointsToMeterScale2D;
    };

    auto logError = [&](size_t index, const char* type, const char* reason){
        Log::error("Entity %u (%s): cannot create 2D shape %zu, %s: %s", entity, scene->getEntityName(entity).c_str(), index, type, reason);
    };

    for (size_t i = 0; i < body.numShapes; i++){
        destroyShape2D(body, i);
    }

    for (size_t i = 0; i < body.numShapes; i++){
        Shape2D& shapeData = body.shapes[i];

        b2ShapeDef shapeDef = b2DefaultShapeDef();
        shapeDef.userData = reinterpret_cast<void*>(i);
        shapeDef.density = shapeData.density;
        shapeDef.material.friction = shapeData.friction;
        shapeDef.material.restitution = shapeData.restitution;
        shapeDef.material.rollingResistance = shapeData.rollingResistance;
        shapeDef.material.tangentSpeed = shapeData.tangentSpeed / pointsToMeterScale2D;
        shapeDef.isSensor = shapeData.sensor;
        shapeDef.enableCustomFiltering = true;
        shapeDef.enableHitEvents = shapeData.enableHitEvents;
        shapeDef.enableContactEvents = shapeData.contactEvents;
        shapeDef.enablePreSolveEvents = true; // the shape flag is checked in the callback
        shapeDef.enableSensorEvents = shapeData.sensorEvents || shapeData.sensor;
        shapeDef.filter.categoryBits = shapeData.categoryBits;
        shapeDef.filter.maskBits = shapeData.maskBits;
        shapeDef.filter.groupIndex = shapeData.groupIndex;

        shapeData.shape = b2_nullShapeId;
        shapeData.chain = b2_nullChainId;

        if (shapeData.type == Shape2DType::POLYGON && shapeData.source == Shape2DSource::ENTITY_TILEMAP){
            TilemapComponent* tilemap = scene->findComponent<TilemapComponent>(entity);
            if (!tilemap){
                logError(i, "polygon", "its source is a tilemap and the entity has none");
                continue;
            }

            for (const Rect& rect : getTilemapCollisionRects(*tilemap)){
                const Vector2 minPt(rect.getX(), rect.getY());
                const Vector2 maxPt(rect.getX() + rect.getWidth(), rect.getY() + rect.getHeight());
                b2Vec2 corners[4] = {
                    toBox2DPoint(scaledPoint(minPt)),
                    toBox2DPoint(scaledPoint(Vector2(maxPt.x, minPt.y))),
                    toBox2DPoint(scaledPoint(maxPt)),
                    toBox2DPoint(scaledPoint(Vector2(minPt.x, maxPt.y)))
                };

                // a zero scale or a tile smaller than Box2D's slop has no area
                b2Hull hull = b2ComputeHull(corners, 4);
                if (!b2ValidateHull(&hull)){
                    continue;
                }

                b2Polygon box = b2MakePolygon(&hull, 0.0f);
                shapeData.tileShapes.push_back(b2CreatePolygonShape(body.body, &shapeDef, &box));
            }
        }else if (shapeData.type == Shape2DType::POLYGON){
            std::vector<b2Vec2> b2vertices;

            if (shapeData.numVertices >= 3){
                b2vertices.resize(shapeData.numVertices);
                for (size_t j = 0; j < shapeData.numVertices; j++){
                    b2vertices[j] = toBox2DPoint(scaledPoint(shapeData.vertices[j]));
                }
            }else{
                const Vector2 pointA = scaledPoint(shapeData.pointA);
                const Vector2 pointB = scaledPoint(shapeData.pointB);
                const Vector2 minPt(std::min(pointA.x, pointB.x), std::min(pointA.y, pointB.y));
                const Vector2 maxPt(std::max(pointA.x, pointB.x), std::max(pointA.y, pointB.y));

                if (minPt == maxPt){
                    logError(i, "polygon", "less than 3 vertices and invalid pointA/pointB fallback");
                    continue;
                }

                b2vertices.resize(4);
                b2vertices[0] = toBox2DPoint(minPt);
                b2vertices[1] = toBox2DPoint(Vector2(maxPt.x, minPt.y));
                b2vertices[2] = toBox2DPoint(maxPt);
                b2vertices[3] = toBox2DPoint(Vector2(minPt.x, maxPt.y));
            }

            b2Hull hull = b2ComputeHull(&b2vertices[0], (int)b2vertices.size());
            if (!b2ValidateHull(&hull)){
                if (shapeData.numVertices >= 3){
                    Log::warn("Entity %u (%s): 2D shape %zu collides as a box, its points have no area or are more than %d", entity, scene->getEntityName(entity).c_str(), i, B2_MAX_POLYGON_VERTICES);
                }

                const Vector2 pointA = scaledPoint(shapeData.pointA);
                const Vector2 pointB = scaledPoint(shapeData.pointB);
                const Vector2 minPt(std::min(pointA.x, pointB.x), std::min(pointA.y, pointB.y));
                const Vector2 maxPt(std::max(pointA.x, pointB.x), std::max(pointA.y, pointB.y));

                if (minPt != maxPt){
                    b2vertices.resize(4);
                    b2vertices[0] = toBox2DPoint(minPt);
                    b2vertices[1] = toBox2DPoint(Vector2(maxPt.x, minPt.y));
                    b2vertices[2] = toBox2DPoint(maxPt);
                    b2vertices[3] = toBox2DPoint(Vector2(minPt.x, maxPt.y));
                    hull = b2ComputeHull(&b2vertices[0], (int)b2vertices.size());
                }

                if (!b2ValidateHull(&hull)){
                    logError(i, "polygon", "invalid hull");
                    continue;
                }
            }

            b2Polygon polygon = b2MakePolygon(&hull, std::max(0.0f, toBox2DRadius(shapeData.radius)));
            shapeData.shape = b2CreatePolygonShape(body.body, &shapeDef, &polygon);
        }else if (shapeData.type == Shape2DType::CIRCLE){
            float radius = toBox2DRadius(shapeData.radius);
            if (radius <= 0.0f){
                logError(i, "circle", "radius must be > 0");
                continue;
            }

            b2Circle circle = {0};
            circle.center = toBox2DPoint(scaledPoint(shapeData.pointA));
            circle.radius = radius;
            shapeData.shape = b2CreateCircleShape(body.body, &shapeDef, &circle);
        }else if (shapeData.type == Shape2DType::CAPSULE){
            float radius = toBox2DRadius(shapeData.radius);
            if (radius <= 0.0f){
                logError(i, "capsule", "radius must be > 0");
                continue;
            }

            Vector2 center1 = scaledPoint(shapeData.pointA);
            Vector2 center2 = scaledPoint(shapeData.pointB);
            if (center1 == center2){
                logError(i, "capsule", "pointA and pointB are equal");
                continue;
            }

            b2Capsule capsule = {0};
            capsule.center1 = toBox2DPoint(center1);
            capsule.center2 = toBox2DPoint(center2);
            capsule.radius = radius;
            shapeData.shape = b2CreateCapsuleShape(body.body, &shapeDef, &capsule);
        }else if (shapeData.type == Shape2DType::SEGMENT){
            Vector2 point1 = scaledPoint(shapeData.pointA);
            Vector2 point2 = scaledPoint(shapeData.pointB);
            if (point1 == point2){
                logError(i, "segment", "pointA and pointB are equal");
                continue;
            }

            b2Segment segment = {0};
            segment.point1 = toBox2DPoint(point1);
            segment.point2 = toBox2DPoint(point2);
            shapeData.shape = b2CreateSegmentShape(body.body, &shapeDef, &segment);
        }else if (shapeData.type == Shape2DType::CHAIN){
            if (shapeData.numVertices < 4){
                logError(i, "chain", "Box2D requires at least 4 vertices");
                continue;
            }

            std::vector<b2Vec2> b2vertices(shapeData.numVertices);
            for (size_t j = 0; j < shapeData.numVertices; j++){
                b2vertices[j] = toBox2DPoint(scaledPoint(shapeData.vertices[j]));
            }
            // mirroring flips the winding, which would swap the colliding side
            if (entityScale.x * entityScale.y < 0.0f){
                std::reverse(b2vertices.begin(), b2vertices.end());
            }

            b2ChainDef chainDef = b2DefaultChainDef();
            if (shapeData.loop){
                chainDef.points = &b2vertices[0];
                chainDef.pointCount = (int)b2vertices.size();
            }else{
                // the first and last vertices are ghosts
                chainDef.points = &b2vertices[1];
                chainDef.pointCount = (int)b2vertices.size() - 2;
                chainDef.ghost1 = b2vertices.front();
                chainDef.ghost2 = b2vertices.back();
            }
            chainDef.userData = shapeDef.userData;
            chainDef.isLoop = shapeData.loop;
            chainDef.materials = &shapeDef.material;
            chainDef.materialCount = 1;
            chainDef.filter.categoryBits = shapeData.categoryBits;
            chainDef.filter.maskBits = shapeData.maskBits;
            chainDef.filter.groupIndex = shapeData.groupIndex;

            shapeData.chain = b2CreateChain(body.body, &chainDef);
        }
    }

    body.needUpdateShapes = false;
    body.loadedScale = entityScale;

    return true;
}
#endif

#ifdef DORIAX_PHYSICS_3D
bool PhysicsSystem::createShape3DForIndex(Entity entity, Body3DComponent& body, size_t index, std::string& error){
    Shape3D& shapeData = body.shapes[index];
    shapeData.shape = NULL;
    const Vector3 entityScale = entityWorldScale(scene, entity);
    const Vector3 absEntityScale = absScale(entityScale);

    auto storeShape = [&](const JPH::ShapeSettings::ShapeResult& result){
        if (!result.IsValid()){
            error = result.GetError().c_str();
            return false;
        }
        shapeData.shape = result.Get();
        return true;
    };

    if (shapeData.type == Shape3DType::BOX){
        JPH::BoxShapeSettings shape_settings(JPH::Vec3(shapeData.width * absEntityScale.x / 2.0f, shapeData.height * absEntityScale.y / 2.0f, shapeData.depth * absEntityScale.z / 2.0f));
        if (!storeShape(shape_settings.Create())) return false;
    }else if (shapeData.type == Shape3DType::SPHERE){
        JPH::SphereShapeSettings shape_settings(shapeData.radius * maxScaleXYZ(absEntityScale));
        if (!storeShape(shape_settings.Create())) return false;
    }else if (shapeData.type == Shape3DType::CAPSULE){
        JPH::CapsuleShapeSettings shape_settings(shapeData.halfHeight * absEntityScale.y, shapeData.radius * maxScaleXZ(absEntityScale));
        if (!storeShape(shape_settings.Create())) return false;
    }else if (shapeData.type == Shape3DType::TAPERED_CAPSULE){
        const float radiusScale = maxScaleXZ(absEntityScale);
        JPH::TaperedCapsuleShapeSettings shape_settings(shapeData.halfHeight * absEntityScale.y, shapeData.topRadius * radiusScale, shapeData.bottomRadius * radiusScale);
        if (!storeShape(shape_settings.Create())) return false;
    }else if (shapeData.type == Shape3DType::CYLINDER){
        JPH::CylinderShapeSettings shape_settings(shapeData.halfHeight * absEntityScale.y, shapeData.radius * maxScaleXZ(absEntityScale));
        if (!storeShape(shape_settings.Create())) return false;
    }else if (shapeData.type == Shape3DType::CONVEX_HULL){
        if (shapeData.source == Shape3DSource::NONE){
            shapeData.source = Shape3DSource::ENTITY_MESH;
            if (shapeData.sourceEntity == NULL_ENTITY){
                shapeData.sourceEntity = entity;
            }
            Log::warn("Body3D entity %u has CONVEX_HULL with Source=None. Falling back to Entity Mesh source.", entity);
        }

        JPH::Array<JPH::Vec3> jvertices;

        if (shapeData.source == Shape3DSource::RAW_VERTICES){
            jvertices.resize(shapeData.numVertices);
            for (size_t i = 0; i < shapeData.numVertices; i++){
                Vector3 vertex = shapeData.vertices[i] * entityScale;
                jvertices[i] = JPH::Vec3(vertex.x, vertex.y, vertex.z);
            }
        }else if (shapeData.source == Shape3DSource::ENTITY_MESH){
            Entity meshEntity = shapeData.sourceEntity == NULL_ENTITY ? entity : shapeData.sourceEntity;
            std::vector<Entity> sourceEntities = meshSourceEntities(scene, meshEntity);
            if (sourceEntities.empty()){
                error = "no mesh geometry found in entity " + std::to_string(meshEntity);
                return false;
            }

            for (Entity sourceEntity : sourceEntities){
                const Matrix4 toBody = meshToBodyMatrix(scene, entity, sourceEntity);
                std::set<VertexRange> addedRanges;

                for (MeshSourceView& view : collectMeshSourceViews(scene->findComponent<MeshComponent>(sourceEntity))){
                    if (!addedRanges.insert(vertexRange(view)).second) continue;

                    int verticesize = int(view.vertexAttr.getCount());
                    for (int i = 0; i < verticesize; i++){
                        Vector3 vertice = toBody * view.vertexBuffer->getVector3(&view.vertexAttr, i);
                        jvertices.push_back(JPH::Vec3(vertice.x, vertice.y, vertice.z));
                    }
                }
            }
        }

        if (jvertices.empty()){
            error = "the convex hull has no vertices";
            return false;
        }

        JPH::ConvexHullShapeSettings shape_settings(jvertices);
        if (!storeShape(shape_settings.Create())) return false;
    }else if (shapeData.type == Shape3DType::MESH){
        if (shapeData.source == Shape3DSource::NONE){
            shapeData.source = Shape3DSource::ENTITY_MESH;
            if (shapeData.sourceEntity == NULL_ENTITY){
                shapeData.sourceEntity = entity;
            }
            Log::warn("Body3D entity %u has MESH with Source=None. Falling back to Entity Mesh source.", entity);
        }

        JPH::VertexList jvertices;
        JPH::IndexedTriangleList jindices;

        if (shapeData.source == Shape3DSource::RAW_MESH){
            const Shape3DMesh* large = shapeData.largeMesh.get();
            const Vector3* vertices = large ? large->vertices.data() : std::as_const(shapeData.vertices).data();
            const uint16_t* indices = large ? large->indices.data() : std::as_const(shapeData.indices).data();

            jvertices.resize(large ? large->vertices.size() : shapeData.numVertices);
            for (size_t i = 0; i < jvertices.size(); i++){
                Vector3 vertex = vertices[i] * entityScale;
                jvertices[i] = JPH::Float3(vertex.x, vertex.y, vertex.z);
            }

            jindices.resize((large ? large->indices.size() : shapeData.numIndices) / 3);
            for (size_t i = 0; i < jindices.size(); i++){
                for (int j = 0; j < 3; j++){
                    const uint16_t indice = indices[(3 * i) + j];
                    // Jolt would read past the end of the list
                    if (indice >= jvertices.size()){
                        error = "a triangle has vertex " + std::to_string(indice) + " of " + std::to_string(jvertices.size());
                        return false;
                    }
                    jindices[i].mIdx[j] = indice;
                }
            }
        }else if (shapeData.source == Shape3DSource::ENTITY_MESH){
            Entity meshEntity = shapeData.sourceEntity == NULL_ENTITY ? entity : shapeData.sourceEntity;
            std::vector<Entity> sourceEntities = meshSourceEntities(scene, meshEntity);
            if (sourceEntities.empty()){
                error = "no mesh geometry found in entity " + std::to_string(meshEntity);
                return false;
            }

            for (Entity sourceEntity : sourceEntities){
                const Matrix4 toBody = meshToBodyMatrix(scene, entity, sourceEntity);
                std::map<VertexRange, JPH::uint32> vertexBases;

                for (MeshSourceView& view : collectMeshSourceViews(scene->findComponent<MeshComponent>(sourceEntity))){
                    const VertexRange range = vertexRange(view);
                    const int verticesize = int(view.vertexAttr.getCount());

                    auto base = vertexBases.find(range);
                    if (base == vertexBases.end()){
                        base = vertexBases.emplace(range, (JPH::uint32)jvertices.size()).first;
                        for (int i = 0; i < verticesize; i++){
                            Vector3 vertice = toBody * view.vertexBuffer->getVector3(&view.vertexAttr, i);
                            jvertices.push_back(JPH::Float3(vertice.x, vertice.y, vertice.z));
                        }
                    }

                    // Indices are local to their submesh, rebase onto its vertices
                    const JPH::uint32 vertexBase = base->second;

                    if (!view.indexBuffer){
                        // No index buffer means a plain triangle list
                        for (int i = 0; i + 2 < verticesize; i += 3){
                            jindices.push_back(JPH::IndexedTriangle(vertexBase + i, vertexBase + i + 1, vertexBase + i + 2));
                        }
                        continue;
                    }

                    int numIdxTriangles = int(view.indexAttr.getCount() / 3);
                    for (int i = 0; i < numIdxTriangles; i++){
                        JPH::uint32 it[3];
                        for (int j = 0; j < 3; j++){
                            uint32_t indice = 0;
                            if (view.indexAttr.getDataType() == AttributeDataType::UNSIGNED_INT){
                                indice = view.indexBuffer->getUInt32(&view.indexAttr, (3 * i) + j);
                            }else if (view.indexAttr.getDataType() == AttributeDataType::UNSIGNED_SHORT){
                                indice = view.indexBuffer->getUInt16(&view.indexAttr, (3 * i) + j);
                            }
                            it[j] = vertexBase + indice;
                        }
                        jindices.push_back(JPH::IndexedTriangle(it[0], it[1], it[2]));
                    }
                }
            }
        }

        if (jvertices.empty() || jindices.empty()){
            error = "the mesh has no vertices or no indices";
            return false;
        }

        JPH::MeshShapeSettings shape_settings(jvertices, jindices);
        shape_settings.mBuildQuality = (shapeData.buildQuality == Shape3DBuildQuality::FAVOR_BUILD_SPEED)
            ? JPH::MeshShapeSettings::EBuildQuality::FavorBuildSpeed
            : JPH::MeshShapeSettings::EBuildQuality::FavorRuntimePerformance;
        if (!storeShape(shape_settings.Create())) return false;
    }else if (shapeData.type == Shape3DType::HEIGHTFIELD){
        if (shapeData.source == Shape3DSource::NONE){
            shapeData.source = Shape3DSource::ENTITY_HEIGHTFIELD;
            if (shapeData.sourceEntity == NULL_ENTITY){
                shapeData.sourceEntity = entity;
            }
            Log::warn("Body3D entity %u has HEIGHTFIELD with Source=None. Falling back to Entity Heightfield source.", entity);
        }

        Entity terrainEntity = shapeData.sourceEntity == NULL_ENTITY ? entity : shapeData.sourceEntity;
        TerrainComponent* terrain = scene->findComponent<TerrainComponent>(terrainEntity);
        // a height map whose file is missing has no pixels
        if (!terrain || !terrain->heightMapLoaded || !terrain->heightMap.hasData() || !terrain->heightMap.getData().getData()){
            error = "no height map found in entity " + std::to_string(terrainEntity);
            return false;
        }

        TextureData& textureData = terrain->heightMap.getData();
        unsigned int samplesSize = shapeData.samplesSize;
        if (samplesSize == 0){
            samplesSize = textureData.getMinNearestPowerOfTwo();
            if (samplesSize > std::min(textureData.getOriginalWidth(), textureData.getOriginalHeight())){
                samplesSize = samplesSize / 2;
            }
        }

        // samples span the terrain edge to edge, like the rendered surface
        const float sampleSpacing = terrain->terrainSize / static_cast<float>(samplesSize - 1);
        // Jolt takes no negative scale here, the samples are mirrored instead
        const Vector3 mirror(entityScale.x < 0.0f, entityScale.y < 0.0f, entityScale.z < 0.0f);
        JPH::Vec3 terrainOffset = JPH::Vec3(-terrain->terrainSize / 2.0, -terrain->maxHeight * mirror.y, -terrain->terrainSize / 2.0) * toJoltVector(absEntityScale);
        JPH::Vec3 terrainScale = JPH::Vec3(sampleSpacing, terrain->maxHeight, sampleSpacing) * toJoltVector(absEntityScale);

        const unsigned char* heightPixels = static_cast<const unsigned char*>(textureData.getData());
        const int heightChannels = textureData.getChannels();
        const int heightBytesPerChannel = TextureData::getBytesPerChannel(textureData.getColorFormat());
        const int texWidth = textureData.getWidth();
        const int texHeight = textureData.getHeight();

        auto texel = [&](int tx, int ty) -> float {
            tx = std::clamp(tx, 0, texWidth - 1);
            ty = std::clamp(ty, 0, texHeight - 1);
            const size_t texelIndex = (static_cast<size_t>(ty) * texWidth + tx);
            const size_t index = texelIndex * static_cast<size_t>(heightChannels) * static_cast<size_t>(heightBytesPerChannel);
            if (heightBytesPerChannel >= 2){
                const unsigned int raw = static_cast<unsigned int>(heightPixels[index]) |
                                         (static_cast<unsigned int>(heightPixels[index + 1]) << 8);
                return static_cast<float>(raw) / 65535.0f;
            }
            return heightPixels[index] / 255.0f;
        };

        float* samples = new float[samplesSize * samplesSize];
        for (unsigned int x = 0; x < samplesSize; x++){
            for (unsigned int y = 0; y < samplesSize; y++){
                // same lookup as the terrain vertex shader: linear filtering, texel centres at (i + 0.5) / size
                const float fx = std::fabs(mirror.x - static_cast<float>(x) / (samplesSize - 1)) * texWidth - 0.5f;
                const float fy = std::fabs(mirror.z - static_cast<float>(y) / (samplesSize - 1)) * texHeight - 0.5f;
                const int x0 = static_cast<int>(std::floor(fx));
                const int y0 = static_cast<int>(std::floor(fy));
                const float ax = fx - x0;
                const float ay = fy - y0;
                const float top = texel(x0, y0) * (1.0f - ax) + texel(x0 + 1, y0) * ax;
                const float bottom = texel(x0, y0 + 1) * (1.0f - ax) + texel(x0 + 1, y0 + 1) * ax;
                samples[x + (y * samplesSize)] = std::fabs(mirror.y - (top * (1.0f - ay) + bottom * ay));
            }
        }

        JPH::HeightFieldShapeSettings shape_settings(samples, terrainOffset, terrainScale, samplesSize);
        shape_settings.mBitsPerSample = std::clamp<unsigned int>(shapeData.bitsPerSample, 1, JPH::HeightFieldShapeConstants::cMaxBitsPerSample);
        const bool created = storeShape(shape_settings.Create());
        delete[] samples;

        if (!created) return false;

        JPH::StaticCompoundShapeSettings foliage;
        for (TerrainFoliageLayer& layer : terrain->foliageLayers){
            if (layer.collisionRadius <= 0.0f || layer.meshPath.empty()){
                continue;
            }
            std::vector<InstanceData> instances;
            scene->getSystem<MeshSystem>()->getFoliageInstances(*terrain, layer, Vector3::ZERO, terrain->terrainSize * 0.5f, instances);
            for (const InstanceData& instance : instances){
                Vector3 foot, top;
                const float radius = getFoliageCapsule(layer, instance, entityScale, foot, top);
                const JPH::ShapeSettings::ShapeResult solid = JPH::CapsuleShapeSettings(foot.distance(top) * 0.5f, radius).Create();
                if (solid.IsValid()){
                    solid.Get()->SetUserData(index);
                    foliage.AddShape(toJoltVector((foot + top) * 0.5f), JPH::Quat::sFromTo(JPH::Vec3::sAxisY(), toJoltVector(top - foot)), solid.Get());
                }
            }
        }

        if (!foliage.mSubShapes.empty()){
            const JPH::ShapeSettings::ShapeResult solids = foliage.Create();
            if (!solids.IsValid()) return storeShape(solids);

            // nested, as sub shape ids are too short for a wide height map with many siblings
            const_cast<JPH::Shape*>(shapeData.shape.GetPtr())->SetUserData(index);
            JPH::StaticCompoundShapeSettings terrainSettings;
            terrainSettings.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), shapeData.shape);
            terrainSettings.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), solids.Get());
            if (!storeShape(terrainSettings.Create())) return false;
        }
    }

    if (!shapeData.shape){
        return false;
    }

    JPH::Shape* mutableShape = const_cast<JPH::Shape*>(shapeData.shape.GetPtr());
    mutableShape->SetUserData(index);

    if (shapeData.shape->GetType() == JPH::EShapeType::Convex){
        JPH::ConvexShape* convexShape = (JPH::ConvexShape*)shapeData.shape.GetPtr();
        convexShape->SetDensity(shapeData.density);
    }

    return true;
}

// Hull, mesh and heightfield shapes read their geometry from an entity, and that geometry
// can land several frames after Scene::load: models are parsed on a worker thread and
// terrains wait on their heightmap. The parent walk covers multi-node models, whose child
// meshes are filled in by the ancestor holding the ModelComponent.
bool PhysicsSystem::isShapeSourceLoading(Entity entity, const Shape3D& shapeData) const{
    if (shapeData.type != Shape3DType::CONVEX_HULL && shapeData.type != Shape3DType::MESH && shapeData.type != Shape3DType::HEIGHTFIELD){
        return false;
    }
    if (shapeData.source == Shape3DSource::RAW_VERTICES || shapeData.source == Shape3DSource::RAW_MESH){
        return false;
    }

    Entity current = shapeData.sourceEntity == NULL_ENTITY ? entity : shapeData.sourceEntity;

    while (current != NULL_ENTITY){
        ModelComponent* model = scene->findComponent<ModelComponent>(current);
        if (model && !model->filename.empty() && model->needUpdateModel){
            return true;
        }

        TerrainComponent* terrain = scene->findComponent<TerrainComponent>(current);
        if (terrain && !terrain->heightMap.empty() && terrain->needUpdateTerrain){
            return true;
        }
        if (terrain){
            for (TerrainFoliageLayer& layer : terrain->foliageLayers){
                if (layer.collisionRadius > 0.0f && !scene->getSystem<MeshSystem>()->loadFoliageDensity(layer)){
                    return true;
                }
            }
        }

        Transform* transform = scene->findComponent<Transform>(current);
        current = transform ? transform->parent : NULL_ENTITY;
    }

    return false;
}

bool PhysicsSystem::syncBody3DShapes(Entity entity, Body3DComponent& body){
    // a source still loading is not a failure: fixedUpdate retries the body every step
    for (size_t i = 0; i < body.numShapes; i++){
        if (isShapeSourceLoading(entity, body.shapes[i])){
            shapesLoading3D = true;
            // the shapes it has stay until the new ones are ready
            if (body.needReloadBody){
                destroyBody3D(body);
            }
            return false;
        }
    }

    if (!body.body.IsInvalid()){
        destroyBody3D(body);
        body.body = JPH::BodyID();
    }

    for (size_t i = 0; i < body.numShapes; i++){
        std::string error;
        if (!createShape3DForIndex(entity, body, i, error)){
            logRetry(body.loggedWait, entity, "cannot create 3D body, shape " + std::to_string(i) + ": " + error);
            return false;
        }
    }

    if (body.numShapes == 0){
        return false;
    }

    if (body.numShapes > 1){
        const Vector3 entityScale = entityWorldScale(scene, entity);
        JPH::StaticCompoundShapeSettings compound_shape;
        for (size_t i = 0; i < body.numShapes; i++){
            Vector3 scaledPosition = body.shapes[i].position * entityScale;
            JPH::Vec3 jPosition(scaledPosition.x, scaledPosition.y, scaledPosition.z);
            JPH::Quat jQuat = toValidatedJoltRotation(body.shapes[i].rotation, entity, static_cast<int>(i));
            compound_shape.AddShape(jPosition, jQuat, body.shapes[i].shape);
        }

        JPH::ShapeSettings::ShapeResult shape_result = compound_shape.Create();
        if (!shape_result.IsValid()){
            logRetry(body.loggedWait, entity, std::string("cannot create 3D body: ") + shape_result.GetError().c_str());
            return false;
        }

        if (!createGenericJoltBody(entity, body, shape_result.Get())) return false;
    }else{
        Shape3D& shapeData = body.shapes[0];
        if (shapeData.position != Vector3::ZERO || shapeData.rotation != Quaternion::IDENTITY){
            Vector3 scaledPosition = shapeData.position * entityWorldScale(scene, entity);
            JPH::Vec3 jPosition(scaledPosition.x, scaledPosition.y, scaledPosition.z);
            JPH::Quat jQuat = toValidatedJoltRotation(shapeData.rotation, entity, 0);
            JPH::RotatedTranslatedShapeSettings rtShape(jPosition, jQuat, shapeData.shape);
            JPH::ShapeSettings::ShapeResult shape_result = rtShape.Create();
            if (!shape_result.IsValid()){
                logRetry(body.loggedWait, entity, std::string("cannot create 3D body: ") + shape_result.GetError().c_str());
                return false;
            }

            if (!createGenericJoltBody(entity, body, shape_result.Get())) return false;
        }else{
            if (!createGenericJoltBody(entity, body, shapeData.shape)) return false;
        }
    }

    return true;
}

static_assert((uint8_t)JPH::EAllowedDOFs::Plane2D == (Body3DAllowedDOF_TranslationX | Body3DAllowedDOF_TranslationY | Body3DAllowedDOF_RotationZ)
    && (uint8_t)JPH::EAllowedDOFs::All == Body3DAllowedDOF_All, "Body3DAllowedDOFFlags must keep Jolt's bits");

bool PhysicsSystem::createGenericJoltBody(Entity entity, Body3DComponent& body, JPH::ShapeRefC shape){
    if (body.overrideCenterOfMass && !shape->MustBeStatic()){
        const Vector3 center = body.centerOfMass * entityWorldScale(scene, entity);
        shape = new JPH::OffsetCenterOfMassShape(shape, JPH::Vec3(center.x, center.y, center.z) - shape->GetCenterOfMass());
    }

    JPH::ObjectLayer layer = getObjectLayer3D(body.categoryBits, body.maskBits);
    JPH::EMotionType joltType = JPH::EMotionType::Static;
    JPH::EActivation activation = JPH::EActivation::DontActivate;
    if (body.type == BodyType::DYNAMIC){
        joltType = JPH::EMotionType::Dynamic;
        activation = JPH::EActivation::Activate;
    }else if (body.type == BodyType::KINEMATIC){
        joltType = JPH::EMotionType::Kinematic;
        activation = JPH::EActivation::Activate;
    }

    if (joltType != JPH::EMotionType::Static && shape && shape->MustBeStatic()){
        Log::warn("Body3D entity %u uses a static-only shape (Mesh/HeightField/Plane/...) and cannot be %s. Forcing body type to Static.",
                  entity,
                  body.type == BodyType::DYNAMIC ? "Dynamic" : "Kinematic");
        body.type = BodyType::STATIC;
        joltType = JPH::EMotionType::Static;
        activation = JPH::EActivation::DontActivate;
    }

    // where its entity is, readable before the first step
    JPH::RVec3 position = JPH::RVec3::sZero();
    JPH::Quat rotation = JPH::Quat::sIdentity();
    if (Transform* transform = scene->findComponent<Transform>(entity)){
        position = JPH::RVec3(transform->worldPosition.x, transform->worldPosition.y, transform->worldPosition.z);
        rotation = toValidatedJoltRotation(transform->worldRotation, entity, -1);
    }

    JPH::BodyCreationSettings settings(shape, position, rotation, joltType, layer);
    settings.mMotionQuality = getBody3DMotionQualityToJolt(body.motionQuality);
    settings.mIsSensor = body.sensor;
    settings.mGravityFactor = body.gravityFactor;
    settings.mFriction = std::max(body.friction, 0.0f);
    settings.mRestitution = body.restitution;
    // 0 first, so NaN becomes 0
    settings.mLinearDamping = std::max(0.0f, body.linearDamping);
    settings.mAngularDamping = std::max(0.0f, body.angularDamping);
    settings.mMaxLinearVelocity = std::max(0.0f, body.maxLinearVelocity);
    settings.mMaxAngularVelocity = std::max(0.0f, body.maxAngularVelocity);
    settings.mAllowedDOFs = static_cast<JPH::EAllowedDOFs>(body.allowedDOFs);
    if (body.keptSettings){
        settings.mCollisionGroup = body.keptSettings->mCollisionGroup;
        settings.mAllowSleeping = body.keptSettings->mAllowSleeping;
        settings.mCollideKinematicVsNonDynamic = body.keptSettings->mCollideKinematicVsNonDynamic;
    }

    JPH::BodyInterface &body_interface = getBodyInterface3D();

    if(body.overrideMassProperties){
        const Vector3& size = body.solidBoxSize;
        if (size.x > 0.0f && size.y > 0.0f && size.z > 0.0f && body.solidBoxDensity > 0.0f){
            settings.mOverrideMassProperties = JPH::EOverrideMassProperties::MassAndInertiaProvided;
            settings.mMassPropertiesOverride.SetMassAndInertiaOfSolidBox(JPH::Vec3(size.x, size.y, size.z), body.solidBoxDensity);
        }else if (joltType != JPH::EMotionType::Static){
            Log::error("Cannot override the mass of 3D Body entity %u: solid box size and density must be greater than zero", entity);
        }
    }

    // without a volume it has no mass, and Jolt would give it a velocity of NaN
    if (joltType == JPH::EMotionType::Dynamic && !std::isfinite(1.0f / settings.GetMassProperties().mMass)){
        logRetry(body.loggedWait, entity, "cannot create 3D body, a dynamic one needs a shape with a volume");
        return false;
    }

    JPH::Body* jbody = body_interface.CreateBody(settings);
    if (!jbody){
        logRetry(body.loggedWait, entity, "cannot create 3D body, MAX_BODIES_3D reached");
        return false;
    }
    jbody->SetUserData(entity);
    //if (type != BodyType::STATIC){
    //    jbody->SetAllowSleeping(false);
    //}

    body.body = jbody->GetID();
    body.loadedCategoryBits = body.categoryBits;
    body.loadedMaskBits = body.maskBits;
    body.needReloadBody = false;
    body.needUpdateShapes = false;
    body.keptSettings = nullptr;
    body.loggedWait = false;
    body.newBody = true;
    body.loadedScale = entityWorldScale(scene, entity);
    body.previousPosition = Vector3(position.GetX(), position.GetY(), position.GetZ());
    body.previousRotation = Quaternion(rotation.GetW(), rotation.GetX(), rotation.GetY(), rotation.GetZ());
    body.followingPosition = false;
    body.followingRotation = false;
    body.keptVelocity = Vector3::ZERO;

    body_interface.AddBody(body.body, activation);

    return true;
}
#endif

#ifdef DORIAX_PHYSICS_2D
void PhysicsSystem::createBody2D(Entity entity){
    Signature signature = scene->getSignature(entity);

    // both would move the same Transform
    if (signature.test(scene->getComponentId<Character2DComponent>())){
        Log::error("Cannot add a Body2D to entity %u, it has a Character2D", entity);
        return;
    }
    if (!signature.test(scene->getComponentId<Body2DComponent>())){
        scene->addComponent<Body2DComponent>(entity);
        //loadBody2D(entity);
    }
}

void PhysicsSystem::removeBody2D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<Body2DComponent>())){
        destroyBody2D(scene->getComponent<Body2DComponent>(entity));
        scene->removeComponent<Body2DComponent>(entity);
    }
}

void PhysicsSystem::createCharacter2D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<Body2DComponent>())){
        Log::error("Cannot add a Character2D to entity %u, it has a Body2D", entity);
        return;
    }
    if (!signature.test(scene->getComponentId<Character2DComponent>())){
        scene->addComponent<Character2DComponent>(entity);
    }
}

void PhysicsSystem::removeCharacter2D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<Character2DComponent>())){
        scene->removeComponent<Character2DComponent>(entity);
    }
}

namespace{
    // Box2D's B2_LINEAR_SLOP, a contact may sink this far
    const float CHARACTER_SLOP_2D = 0.005f;
    const int MAX_CHARACTER_PLANES_2D = 16;
    const int MAX_CHARACTER_ITERATIONS_2D = 8;

    struct CharacterPlanes2D{
        // room for a wall before each plane
        b2CollisionPlane planes[2 * MAX_CHARACTER_PLANES_2D];
        b2ShapeId shapes[2 * MAX_CHARACTER_PLANES_2D];
        bool wall[2 * MAX_CHARACTER_PLANES_2D];
        // dynamic bodies push with a limit, so static ground always wins
        bool soft[2 * MAX_CHARACTER_PLANES_2D];
        // their speed towards the character, m/s
        float approach[2 * MAX_CHARACTER_PLANES_2D];
        int count = 0;
    };

    // sensors never hold it, a full list keeps the deepest
    bool addCharacterPlane2D(b2ShapeId shapeId, const b2PlaneResult* result, void* context){
        if (b2Shape_IsSensor(shapeId)){
            return true;
        }
        CharacterPlanes2D* planes = static_cast<CharacterPlanes2D*>(context);
        int slot = planes->count;
        if (slot == MAX_CHARACTER_PLANES_2D){
            slot = 0;
            for (int i = 1; i < planes->count; i++){
                if (planes->planes[i].plane.offset < planes->planes[slot].plane.offset){
                    slot = i;
                }
            }
            if (result->plane.offset <= planes->planes[slot].plane.offset){
                return true;
            }
        }else{
            planes->count++;
        }
        planes->planes[slot] = {result->plane, FLT_MAX, 0.0f, true};
        planes->shapes[slot] = shapeId;
        planes->wall[slot] = false;
        b2BodyId body = b2Shape_GetBody(shapeId);
        planes->soft[slot] = b2Body_GetType(body) == b2_dynamicBody;
        planes->approach[slot] = 0.0f;
        if (planes->soft[slot]){
            // Box2D 3.2 leaves the point in the body frame, check again on an update
            b2Vec2 velocity = b2Body_GetLocalPointVelocity(body, result->point);
            planes->approach[slot] = std::max(b2Dot(velocity, result->plane.normal), 0.0f);
        }
        return true;
    }

    // with walls, a steep slope gets one before it, so it is never climbed
    void collideCharacter2D(b2WorldId world, b2Vec2 position, const b2Capsule& capsule, b2QueryFilter filter, b2Vec2 up, float maxSlopeCos, bool walls, CharacterPlanes2D& planes){
        planes.count = 0;
        b2World_CollideMover(world, position, &capsule, filter, addCharacterPlane2D, &planes);
        if (!walls){
            return;
        }

        int count = planes.count;
        for (int i = 0; i < count; i++){
            float d = b2Dot(planes.planes[i].plane.normal, up);
            if (d > 1.0e-3f && d < maxSlopeCos){
                planes.count++;
            }
        }
        // back to front, each plane lands at or after where it was
        int out = planes.count;
        for (int i = count - 1; i >= 0; i--){
            const b2CollisionPlane plane = planes.planes[i];
            const b2ShapeId shape = planes.shapes[i];
            const bool soft = planes.soft[i];
            const float approach = planes.approach[i];
            out--;
            planes.planes[out] = plane;
            planes.shapes[out] = shape;
            planes.wall[out] = false;
            planes.soft[out] = soft;
            planes.approach[out] = approach;
            float d = b2Dot(plane.plane.normal, up);
            if (d > 1.0e-3f && d < maxSlopeCos){
                out--;
                b2Vec2 across = b2Normalize(b2MulSub(plane.plane.normal, d, up));
                // only blocks, never pushes out
                planes.planes[out] = {{across, CHARACTER_SLOP_2D}, FLT_MAX, 0.0f, true};
                planes.shapes[out] = shape;
                planes.wall[out] = true;
                planes.soft[out] = soft;
                planes.approach[out] = 0.0f;
            }
        }
    }

    struct CharacterHit2D{
        float fraction = 1.0f;
        b2Vec2 normal = b2Vec2_zero;
        bool hit = false;
    };

    // the closest solid hit, one it starts inside is left to the planes
    float castCharacter2D(b2ShapeId shapeId, b2Pos point, b2Vec2 normal, float fraction, void* context){
        if (b2Shape_IsSensor(shapeId) || fraction == 0.0f){
            return -1.0f;
        }
        CharacterHit2D* hit = static_cast<CharacterHit2D*>(context);
        if (fraction < hit->fraction){
            hit->fraction = fraction;
            hit->normal = normal;
            hit->hit = true;
        }
        return fraction;
    }

    float sweepCharacter2D(b2WorldId world, b2Vec2 position, const b2Capsule& capsule, b2Vec2 delta, b2QueryFilter filter, CharacterHit2D& hit){
        hit = CharacterHit2D();
        if (b2LengthSquared(delta) == 0.0f){
            return 1.0f;
        }
        b2ShapeProxy proxy = b2MakeProxy(&capsule.center1, 2, capsule.radius);
        b2World_CastShape(world, position, &proxy, delta, filter, castCharacter2D, &hit);
        return hit.fraction;
    }

    bool blockCharacter2D(b2ShapeId shapeId, void* context){
        if (b2Shape_IsSensor(shapeId)){
            return true;
        }
        *static_cast<bool*>(context) = true;
        return false;
    }

    // relative to the feet, along up
    b2Capsule makeCharacterCapsule2D(b2Vec2 up, float height, float radius){
        float top = std::max(height - radius, radius + CHARACTER_SLOP_2D);
        return {b2MulSV(radius, up), b2MulSV(top, up), radius};
    }

    // a wall is never walkable, cos(90) rounds below zero
    float characterSlopeCos2D(const Character2DComponent& character){
        return std::max(std::cos(Angle::degToRad(std::clamp(character.maxSlopeAngle, 0.0f, 90.0f))), 1.0e-3f);
    }

    void clearCharacterGround2D(Character2DComponent& character){
        character.groundState = Character2DGroundState::IN_AIR;
        character.groundNormal = b2Vec2_zero;
        character.groundVelocity = b2Vec2_zero;
        character.groundBody = b2_nullBodyId;
        character.groundEntity = NULL_ENTITY;
    }
}

b2Vec2 PhysicsSystem::getCharacter2DUp() const{
    float length = gravity2D.length();
    if (length > 0.0f){
        return {-gravity2D.x / length, -gravity2D.y / length};
    }
    return {0.0f, 1.0f};
}

bool PhysicsSystem::getCharacter2DCapsule(Entity entity, Character2DComponent& character, b2Capsule& capsule){
    Vector2 scale = entityWorldScale2D(scene, entity);
    bool uniform = scale.x > 0.0f && std::fabs(scale.x - scale.y) <= 1.0e-4f * scale.x;
    bool sized = character.height > 0.0f && character.radius > 0.0f && std::isfinite(character.height) && std::isfinite(character.radius);
    if (!uniform || !sized){
        if (!character.loggedInvalid){
            if (!uniform){
                Log::error("Character2D entity %u needs a uniform positive scale, flip or rotate a child entity instead", entity);
            }else{
                Log::error("Character2D entity %u needs a height and radius above zero", entity);
            }
            character.loggedInvalid = true;
        }
        return false;
    }

    float toMeters = scale.x / pointsToMeterScale2D;
    capsule = makeCharacterCapsule2D(getCharacter2DUp(), character.height * toMeters, character.radius * toMeters);
    return true;
}

bool PhysicsSystem::loadCharacter2D(Entity entity){
    Character2DComponent* character = scene->findComponent<Character2DComponent>(entity);
    if (!character){
        return false;
    }

    ensureWorld2D();
    if (!b2World_IsValid(world2D)){
        return false;
    }

    resolveWorldPose(scene, entity);
    Transform* transform = scene->findComponent<Transform>(entity);
    const Vector3 placed = transform ? transform->worldPosition : Vector3::ZERO;

    character->position = {placed.x / pointsToMeterScale2D, placed.y / pointsToMeterScale2D};
    character->previousPosition = character->position;
    character->velocity = b2Vec2_zero;
    character->syncedPosition = placed;
    character->loaded = true;
    character->stepped = false;
    clearCharacterGround2D(*character);

    // standing where it starts
    findCharacter2DGround(entity, *character, true, true);

    return true;
}

void PhysicsSystem::findCharacter2DGround(Entity entity, Character2DComponent& character, bool wasOnGround, bool sampleVelocity){
    b2Capsule capsule;
    // the step locks the world, the next one finds it
    if (steppingWorld2D || !b2World_IsValid(world2D) || !getCharacter2DCapsule(entity, character, capsule)){
        return;
    }

    const b2Vec2 up = getCharacter2DUp();
    const float maxSlopeCos = characterSlopeCos2D(character);
    const b2QueryFilter filter = {character.categoryBits, character.maskBits};

    // a slop wider, so it finds the ground it touches
    capsule.radius += CHARACTER_SLOP_2D;
    character.loadedCategoryBits = character.categoryBits;
    character.loadedMaskBits = character.maskBits;
    CharacterPlanes2D found;
    collideCharacter2D(world2D, character.position, capsule, filter, up, maxSlopeCos, false, found);
    for (int i = 0; i < found.count; i++){
        found.planes[i].plane.offset -= CHARACTER_SLOP_2D;
    }

    int walkable = -1;
    int steep = -1;
    for (int i = 0; i < found.count; i++){
        float d = b2Dot(found.planes[i].plane.normal, up);
        if (d >= maxSlopeCos){
            if (walkable < 0 || d > b2Dot(found.planes[walkable].plane.normal, up)){
                walkable = i;
            }
        }else if (d > 1.0e-3f){
            if (steep < 0 || found.planes[i].plane.offset > found.planes[steep].plane.offset){
                steep = i;
            }
        }
    }

    Character2DGroundState state = Character2DGroundState::IN_AIR;
    int chosen = -1;
    b2Vec2 normal = b2Vec2_zero;
    if (walkable >= 0){
        normal = found.planes[walkable].plane.normal;
        b2Vec2 surface = b2Body_GetWorldPointVelocity(b2Shape_GetBody(found.shapes[walkable]), character.position);
        // moving away from it is not standing on it
        if (wasOnGround || b2Dot(b2Sub(character.velocity, surface), normal) <= 0.01f){
            state = Character2DGroundState::ON_GROUND;
            chosen = walkable;
        }
    }
    if (state == Character2DGroundState::IN_AIR && steep >= 0){
        state = Character2DGroundState::ON_STEEP_GROUND;
        chosen = steep;
        normal = found.planes[steep].plane.normal;
        b2Vec2 surface = b2Body_GetWorldPointVelocity(b2Shape_GetBody(found.shapes[steep]), character.position);
        // slopes it cannot slide down hold it up, like a V
        if (b2Dot(b2Sub(character.velocity, surface), up) <= 1.0e-4f){
            b2Vec2 sum = b2Vec2_zero;
            for (int i = 0; i < found.count; i++){
                if (b2Dot(found.planes[i].plane.normal, up) > 1.0e-3f){
                    sum = b2Add(sum, found.planes[i].plane.normal);
                }
            }
            b2PlaneSolverResult slide = b2SolvePlanes(b2Neg(up), found.planes, found.count);
            if (b2LengthSquared(slide.delta) < 16.0f * CHARACTER_SLOP_2D * CHARACTER_SLOP_2D){
                state = Character2DGroundState::ON_GROUND;
                normal = b2Normalize(sum);
            }
        }
    }

    if (state == Character2DGroundState::IN_AIR){
        clearCharacterGround2D(character);
        return;
    }
    const b2BodyId ground = b2Shape_GetBody(found.shapes[chosen]);
    // another ground moves at its own speed, a step keeps the one it was carried at
    if (sampleVelocity || !B2_ID_EQUALS(ground, character.groundBody)){
        character.groundVelocity = b2Body_GetWorldPointVelocity(ground, character.position);
    }
    character.groundState = state;
    character.groundNormal = normal;
    character.groundBody = ground;
    character.groundAnchor = b2Body_GetLocalPoint(character.groundBody, character.position);
    character.groundEntity = static_cast<Entity>(reinterpret_cast<uintptr_t>(b2Body_GetUserData(character.groundBody)));
}

void PhysicsSystem::setCharacter2DPosition(Entity entity, Character2DComponent& character, Vector2 position){
    resolvePlacedParents(entity, true, false);

    // the next step takes it from the transform
    if (steppingWorld2D || !character.loaded){
        if (Transform* transform = scene->findComponent<Transform>(entity)){
            resolveCharacterPose(scene, entity);
            Vector3 world(position.x, position.y, transform->worldPosition.z);
            setTransformWorldPose(scene, *transform, &world, NULL);
        }
        return;
    }

    // jumps, not interpolated
    character.position = {position.x / pointsToMeterScale2D, position.y / pointsToMeterScale2D};
    character.previousPosition = character.position;
    findCharacter2DGround(entity, character, true, true);
    updateTransformFromCharacter2D(entity, character, 1.0f);
}

bool PhysicsSystem::setCharacter2DShape(Entity entity, Character2DComponent& character, float height, float radius, bool checkFit){
    if (!(height > 0.0f) || !(radius > 0.0f) || !std::isfinite(height) || !std::isfinite(radius)){
        Log::error("Character2D needs a height and radius above zero");
        return false;
    }
    if (steppingWorld2D){
        Log::error("Cannot change a 2D character shape while the physics world is stepping");
        return false;
    }

    if (checkFit && character.loaded && b2World_IsValid(world2D)){
        resolveWorldPose(scene, entity);
        Vector2 scale = entityWorldScale2D(scene, entity);
        float toMeters = std::fabs(scale.x) / pointsToMeterScale2D;
        b2Capsule capsule = makeCharacterCapsule2D(getCharacter2DUp(), height * toMeters, radius * toMeters);
        // shrunk by the slop it may rest in
        b2ShapeProxy proxy = b2MakeProxy(&capsule.center1, 2, std::max(capsule.radius - 2.0f * CHARACTER_SLOP_2D, 0.0f));
        bool blocked = false;
        b2World_OverlapShape(world2D, character.position, &proxy, {character.categoryBits, character.maskBits}, blockCharacter2D, &blocked);
        if (blocked){
            return false;
        }
    }

    character.height = height;
    character.radius = radius;
    if (character.loaded){
        findCharacter2DGround(entity, character, character.groundState == Character2DGroundState::ON_GROUND);
    }

    return true;
}

void PhysicsSystem::setCharacter2DVelocity(Character2DComponent& character, Vector2 velocity){
    character.velocity = {velocity.x / pointsToMeterScale2D, velocity.y / pointsToMeterScale2D};

    // up and away from the ground it stands on
    if (character.groundState == Character2DGroundState::ON_GROUND && b2Dot(b2Sub(character.velocity, character.groundVelocity), character.groundNormal) > 1.0e-4f){
        clearCharacterGround2D(character);
    }
}

void PhysicsSystem::updateCharacter2D(Entity entity, Character2DComponent& character, float stepTime){
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!transform){
        return;
    }
    if (scene->findComponent<Body2DComponent>(entity)){
        if (!character.loggedInvalid){
            Log::error("Character2D entity %u also has a Body2D, only the body moves it", entity);
            character.loggedInvalid = true;
        }
        // its ground may be gone when it moves again
        character.stepped = false;
        return;
    }

    resolveCharacterPose(scene, entity);
    b2Capsule capsule;
    if (!getCharacter2DCapsule(entity, character, capsule)){
        character.stepped = false;
        return;
    }
    character.loggedInvalid = false;

    if (!character.loaded && !loadCharacter2D(entity)){
        return;
    }

    // moved by a script or an animation, it jumps there
    const Vector3 placed = transform->worldPosition;
    if (placed.x != character.syncedPosition.x || placed.y != character.syncedPosition.y || !b2IsValidVec2(character.position)){
        character.position = {placed.x / pointsToMeterScale2D, placed.y / pointsToMeterScale2D};
        character.syncedPosition = placed;
        findCharacter2DGround(entity, character, true, true);
    }else if (!character.stepped || character.kinematic){
        // a held one is not carried, its ground can leave from under it
        findCharacter2DGround(entity, character, true, true);
    }else if (character.groundState != Character2DGroundState::IN_AIR
            && (!b2Body_IsValid(character.groundBody) || !b2Body_IsEnabled(character.groundBody)
                || character.categoryBits != character.loadedCategoryBits || character.maskBits != character.loadedMaskBits)){
        // its ground was destroyed, disabled or filtered out since the last step
        findCharacter2DGround(entity, character, true, true);
    }
    character.stepped = true;
    character.previousPosition = character.position;

    if (character.kinematic){
        // a jump asked for while held does not wait for the release
        character.needJump = false;
        return;
    }

    const b2Vec2 up = getCharacter2DUp();
    const b2Vec2 right = {up.y, -up.x};
    const b2Vec2 gravity = {gravity2D.x * character.gravityFactor, gravity2D.y * character.gravityFactor};
    const float maxSlopeCos = characterSlopeCos2D(character);
    const b2QueryFilter filter = {character.categoryBits, character.maskBits};
    const float moveSpeed = (character.moveVelocity.x * right.x + character.moveVelocity.y * right.y) / pointsToMeterScale2D;
    const bool wasOnGround = character.groundState == Character2DGroundState::ON_GROUND;
    const b2Vec2 start = character.position;

    // carried by its support point, rotation included
    b2Vec2 transport = b2Vec2_zero;
    character.groundVelocity = b2Vec2_zero;
    if (wasOnGround && b2Body_IsValid(character.groundBody)){
        transport = b2Sub(b2Body_GetWorldPoint(character.groundBody, character.groundAnchor), character.position);
        character.groundVelocity = b2MulSV(1.0f / stepTime, transport);
    }

    // velocity against the ground
    b2Vec2 relative;
    const bool jumped = character.needJump && wasOnGround;
    if (jumped){
        relative = b2Add(b2MulSV(moveSpeed, right), b2MulSV(character.jumpSpeed / pointsToMeterScale2D, up));
        relative = b2MulAdd(relative, stepTime, gravity);
    }else if (wasOnGround){
        b2Vec2 tangent = {character.groundNormal.y, -character.groundNormal.x};
        if (b2Dot(tangent, right) < 0.0f){
            tangent = b2Neg(tangent);
        }
        relative = b2MulSV(moveSpeed, tangent);
    }else{
        b2Vec2 velocity = b2MulAdd(character.velocity, stepTime, gravity);
        float across = b2Dot(velocity, right);
        // a steep slope keeps its slide, input only steers away from it
        if (character.groundState != Character2DGroundState::ON_STEEP_GROUND || b2Dot(right, character.groundNormal) * moveSpeed > 0.0f){
            across += (moveSpeed - across) * airControlInStep(character.airControl, scene->getTimeScale());
        }
        relative = b2Add(b2MulSV(across, right), b2MulSV(b2Dot(velocity, up), up));
    }
    character.needJump = false;

    CharacterPlanes2D planes;
    collideCharacter2D(world2D, character.position, capsule, filter, up, maxSlopeCos, true, planes);
    // never pushed up a steep slope
    for (int i = 0; i < planes.count; i++){
        b2Vec2 normal = planes.planes[i].plane.normal;
        if (planes.wall[i] && b2Dot(relative, normal) < 0.0f){
            relative = b2MulSub(relative, b2Dot(relative, normal), normal);
        }
    }
    character.velocity = b2Add(character.groundVelocity, relative);

    const b2Vec2 target = b2Add(character.position, b2Add(transport, b2MulSV(stepTime, relative)));
    CharacterHit2D hit;
    for (int i = 0; i < MAX_CHARACTER_ITERATIONS_2D; i++){
        if (i > 0){
            collideCharacter2D(world2D, character.position, capsule, filter, up, maxSlopeCos, true, planes);
        }
        const b2Vec2 desired = b2Sub(target, character.position);
        for (int k = 0; k < planes.count; k++){
            if (planes.soft[k]){
                // stops its own motion, shoved at the body's speed, never through what is static
                float into = std::max(-b2Dot(desired, planes.planes[k].plane.normal), 0.0f);
                planes.planes[k].pushLimit = into + planes.approach[k] * stepTime + 2.0f * CHARACTER_SLOP_2D;
            }
        }
        b2PlaneSolverResult solved = b2SolvePlanes(desired, planes.planes, planes.count);
        float fraction = sweepCharacter2D(world2D, character.position, capsule, solved.delta, filter, hit);
        b2Vec2 moved = b2MulSV(fraction, solved.delta);
        character.position = b2Add(character.position, moved);
        if (b2LengthSquared(moved) < 0.01f * CHARACTER_SLOP_2D * CHARACTER_SLOP_2D){
            break;
        }
        // out of passes on a surface the planes do not have yet
        if (i == MAX_CHARACTER_ITERATIONS_2D - 1 && hit.hit){
            character.velocity = b2MulSub(character.velocity, std::min(b2Dot(character.velocity, hit.normal), 0.0f), hit.normal);
        }
    }
    character.velocity = b2ClipVector(character.velocity, planes.planes, planes.count);

    findCharacter2DGround(entity, character, wasOnGround && !jumped);

    // follows the ground down, never while rising
    const float rise = b2Dot(b2Sub(b2Sub(character.position, start), transport), up);
    const float stepDown = std::max(character.stepDown, 0.0f) / pointsToMeterScale2D;
    if (wasOnGround && !jumped && character.groundState != Character2DGroundState::ON_GROUND && rise <= 1.0e-6f && stepDown > 0.0f){
        const b2Vec2 down = b2MulSV(-stepDown, up);
        float fraction = sweepCharacter2D(world2D, character.position, capsule, down, filter, hit);
        if (hit.hit && b2Dot(hit.normal, up) >= maxSlopeCos){
            character.position = b2MulAdd(character.position, fraction, down);
            findCharacter2DGround(entity, character, true);
        }
    }

    if (character.groundState == Character2DGroundState::ON_GROUND){
        // along the ground only
        b2Vec2 along = b2Sub(character.velocity, character.groundVelocity);
        character.velocity = b2Add(character.groundVelocity, b2MulSub(along, b2Dot(along, character.groundNormal), character.groundNormal));
    }

    updateTransformFromCharacter2D(entity, character, 1.0f);
}

void PhysicsSystem::updateTransformFromCharacter2D(Entity entity, Character2DComponent& character, float alpha){
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!transform || !character.loaded){
        return;
    }

    b2Vec2 position = character.position;
    if (interpolation && alpha < 1.0f){
        position = b2Lerp(character.previousPosition, character.position, alpha);
    }

    // Box2D does not own Z, it is kept from the local position
    Transform* parent = (transform->parent != NULL_ENTITY) ? scene->findComponent<Transform>(transform->parent) : NULL;
    float z = parent ? (parent->modelMatrix * transform->position).z : transform->position.z;
    Vector3 world(position.x * pointsToMeterScale2D, position.y * pointsToMeterScale2D, z);

    setTransformWorldPose(scene, *transform, &world, NULL);
    character.syncedPosition = world;
}
#endif

#ifdef DORIAX_PHYSICS_3D
void PhysicsSystem::createBody3D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (!signature.test(scene->getComponentId<Body3DComponent>())){
        scene->addComponent<Body3DComponent>(entity);
        //loadBody3D(entity);
    }
}

void PhysicsSystem::removeBody3D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<Body3DComponent>())){
        destroyBody3D(scene->getComponent<Body3DComponent>(entity));
        scene->removeComponent<Body3DComponent>(entity);
    }
}

void PhysicsSystem::createCharacter3D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (!signature.test(scene->getComponentId<Character3DComponent>())){
        scene->addComponent<Character3DComponent>(entity);
    }
}

void PhysicsSystem::removeCharacter3D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<Character3DComponent>())){
        destroyCharacter3D(scene->getComponent<Character3DComponent>(entity));
        scene->removeComponent<Character3DComponent>(entity);
    }
}

void PhysicsSystem::createVehicle3D(Entity entity){
    if (!scene->findComponent<Vehicle3DComponent>(entity)){
        scene->addComponent<Vehicle3DComponent>(entity);
    }
}

void PhysicsSystem::removeVehicle3D(Entity entity){
    if (Vehicle3DComponent* vehicle = scene->findComponent<Vehicle3DComponent>(entity)){
        destroyVehicle3D(*vehicle);
        scene->removeComponent<Vehicle3DComponent>(entity);
    }
}

void PhysicsSystem::createSoftBody3D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (!signature.test(scene->getComponentId<SoftBody3DComponent>())){
        scene->addComponent<SoftBody3DComponent>(entity);
    }
}

void PhysicsSystem::removeSoftBody3D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<SoftBody3DComponent>())){
        destroySoftBody3D(entity, scene->getComponent<SoftBody3DComponent>(entity));
        scene->removeComponent<SoftBody3DComponent>(entity);
    }
}

void PhysicsSystem::createRagdoll3D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (!signature.test(scene->getComponentId<Ragdoll3DComponent>())){
        scene->addComponent<Ragdoll3DComponent>(entity);
    }
}

void PhysicsSystem::removeRagdoll3D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<Ragdoll3DComponent>())){
        destroyRagdoll3D(scene->getComponent<Ragdoll3DComponent>(entity));
        scene->removeComponent<Ragdoll3DComponent>(entity);
    }
}
#endif

#ifdef DORIAX_PHYSICS_2D
b2WorldId PhysicsSystem::getWorld2D() const{
     return world2D;
}
#endif

#ifdef DORIAX_PHYSICS_3D
JPH::PhysicsSystem* PhysicsSystem::getWorld3D(){
    ensureWorld3D();
    return &world3D;
}
#endif

#ifdef DORIAX_PHYSICS_2D
b2BodyId PhysicsSystem::getBody(Entity entity){
    Body2DComponent* body = scene->findComponent<Body2DComponent>(entity);

    if (body){
        return body->body;
    }

    return b2_nullBodyId;
}

bool PhysicsSystem::loadBody2D(Entity entity){
    // The step locks the world; the update loop retries any body without a handle.
    if (steppingWorld2D){
        Log::error("Cannot load a 2D body while the physics world is stepping, retrying next update");
        return false;
    }

    ensureWorld2D();
    if (!b2World_IsValid(world2D)){
        return false;
    }

    // shapes are sized by the world scale
    resolveWorldPose(scene, entity);

    Body2DComponent& body = scene->getComponent<Body2DComponent>(entity);

    if (!b2Body_IsValid(body.body) || body.needReloadBody){
        if (b2Body_IsValid(body.body)){
            b2DestroyBody(body.body);
            body.body = b2_nullBodyId;
        }

        b2BodyDef bodyDef = b2DefaultBodyDef();

        if (body.type == BodyType::STATIC){
            bodyDef.type = b2_staticBody;
        }else if (body.type == BodyType::KINEMATIC){
            bodyDef.type = b2_kinematicBody;
        }else{
            bodyDef.type = b2_dynamicBody;
        }
        bodyDef.linearDamping = std::max(body.linearDamping, 0.0f);
        bodyDef.angularDamping = std::max(body.angularDamping, 0.0f);
        bodyDef.gravityScale = body.gravityScale;
        bodyDef.motionLocks.angularZ = body.fixedRotation;
        bodyDef.isBullet = body.bullet;
        bodyDef.userData = reinterpret_cast<void*>((uint64_t)entity);
        // where its entity is, readable before the first step
        if (Transform* transform = scene->findComponent<Transform>(entity)){
            bodyDef.position = {transform->worldPosition.x / pointsToMeterScale2D, transform->worldPosition.y / pointsToMeterScale2D};
            bodyDef.rotation = b2MakeRot(Angle::defaultToRad(transform->worldRotation.getRoll()));
        }

        body.body = b2CreateBody(world2D, &bodyDef);
        if (!b2Body_IsValid(body.body)){
            return false;
        }

        body.previousTransform = b2Body_GetTransform(body.body);
        body.followingPosition = false;
        body.followingRotation = false;
        body.newBody = true;
        body.needReloadBody = false;
        body.needUpdateShapes = true;

        return syncBody2DShapes(entity, body);
    }

    Vector2 entityScale = entityWorldScale2D(scene, entity);
    if (entityScale != body.loadedScale){
        body.needUpdateShapes = true;
    }

    if (body.needUpdateShapes){
        return syncBody2DShapes(entity, body);
    }

    return true;
}

void PhysicsSystem::loadAndPlaceBody2D(Entity entity){
    Body2DComponent& body = scene->getComponent<Body2DComponent>(entity);

    if (loadBody2D(entity) && b2Body_IsValid(body.body)){
        updateBody2DPosition(scene->getSignature(entity), entity, body);
    }
}

void PhysicsSystem::destroyBody2D(Body2DComponent& body){
    // When a world leaves scope or is deleted by calling delete on a pointer
    // all the memory reserved for bodies, fixtures, and joints is freed
    if (b2Body_IsValid(body.body)){
        // The step locks the world, so park the body for the flush. Its shapes go with it.
        if (steppingWorld2D){
            pendingBodyDestroy2D.push_back(body.body);
        }else{
            for (int i = 0; i < body.numShapes; i++){
                destroyShape2D(body, i);
            }

            b2DestroyBody(body.body);
        }
        body.numShapes = 0;

        body.body = b2_nullBodyId;
    }
}
#endif

#ifdef DORIAX_PHYSICS_3D
bool PhysicsSystem::loadBody3D(Entity entity){
    // The step and callbacks hold Jolt locks; the update loop retries it.
    if (steppingWorld3D || insideCallback3D){
        Log::error("Cannot load a 3D body during a physics step or callback, retrying next update");
        return false;
    }

    resolveWorldPose(scene, entity);

    Body3DComponent& body = scene->getComponent<Body3DComponent>(entity);
    Vector3 entityScale = entityWorldScale(scene, entity);
    if (!body.body.IsInvalid() && entityScale != body.loadedScale){
        body.needUpdateShapes = true;
    }

    if (body.needReloadBody){
        body.keptSettings = nullptr;
    }
    if (body.needReloadBody || body.body.IsInvalid()){
        return syncBody3DShapes(entity, body);
    }

    if (body.needUpdateShapes){
        // the new body goes on moving, but not as one that only followed its Transform
        const JPH::Body* oldBody = getBodyLockInterface3D().TryGetBody(body.body);
        const JPH::BodyCreationSettings old = oldBody->GetBodyCreationSettings();
        // or the one made once its shapes have a volume again
        body.keptSettings = std::make_shared<JPH::BodyCreationSettings>(old);
        // applied for the next step
        const JPH::Vec3 force = oldBody->IsDynamic() ? oldBody->GetAccumulatedForce() : JPH::Vec3::sZero();
        const JPH::Vec3 torque = oldBody->IsDynamic() ? oldBody->GetAccumulatedTorque() : JPH::Vec3::sZero();
        JPH::Vec3 linearVelocity = old.mLinearVelocity;
        JPH::Vec3 angularVelocity = old.mAngularVelocity;
        if (body.followingPosition || body.followingRotation){
            linearVelocity = JPH::Vec3(body.keptVelocity.x, body.keptVelocity.y, body.keptVelocity.z);
        }
        if (body.followingRotation){
            angularVelocity = JPH::Vec3::sZero();
        }
        // where physics has it, its Transform is drawn behind
        const bool placed = !body.newBody;
        const Vector3 previousPosition = body.previousPosition;
        const Quaternion previousRotation = body.previousRotation;

        if (!syncBody3DShapes(entity, body)){
            return false;
        }
        getBodyInterface3D().SetLinearAndAngularVelocity(body.body, linearVelocity, angularVelocity);
        JPH::Body* jbody = getBodyLockInterface3D().TryGetBody(body.body);
        if (jbody->IsDynamic()){
            jbody->AddForce(force);
            jbody->AddTorque(torque);
        }
        if (placed){
            getBodyInterface3D().SetPositionAndRotation(body.body, old.mPosition, old.mRotation, JPH::EActivation::DontActivate);
            body.previousPosition = previousPosition;
            body.previousRotation = previousRotation;
            body.newBody = false;
        }
    }

    return true;
}

void PhysicsSystem::loadAndPlaceBody3D(Entity entity){
    Body3DComponent& body = scene->getComponent<Body3DComponent>(entity);

    if (loadBody3D(entity) && !body.body.IsInvalid()){
        updateBody3DPosition(scene->getSignature(entity), entity, body);
    }
}

static Vector3 getShapeCenterOfMass3D(const JPH::Body* body){
    JPH::Vec3 center = body->GetShape()->GetCenterOfMass();

    return Vector3(center.GetX(), center.GetY(), center.GetZ());
}

void PhysicsSystem::destroyBody3D(Body3DComponent& body){
    if (body.body.IsInvalid()){
        return;
    }
    wakeRestingOn3D(body.body);

    // A constraint keeps raw pointers to its bodies. The update loop rebuilds these joints.
    auto joints = scene->getComponentArray<Joint3DComponent>();
    for (size_t i = 0; i < joints->size(); i++){
        Joint3DComponent& joint = joints->getComponentFromIndex(i);
        if (joint.joint && (joint.joint->GetBody1()->GetID() == body.body || joint.joint->GetBody2()->GetID() == body.body)){
            // a paused scene rebuilds from the definition, its bodies may have been moved by hand
            if (!paused && joint.type != Joint3DType::PATH && joint.type != Joint3DType::GEAR && joint.type != Joint3DType::RACKANDPINON){
                joint.keptSettings = (JPH::TwoBodyConstraintSettings*)joint.joint->GetConstraintSettings().GetPtr();
                joint.keptCenterOfMassA = getShapeCenterOfMass3D(joint.joint->GetBody1());
                joint.keptCenterOfMassB = getShapeCenterOfMass3D(joint.joint->GetBody2());
            }
            destroyJoint3D(joint);
        }
    }

    auto vehicles = scene->getComponentArray<Vehicle3DComponent>();
    for (size_t i = 0; i < vehicles->size(); i++){
        Vehicle3DComponent& vehicle = vehicles->getComponentFromIndex(i);
        if (vehicle.vehicle && vehicle.vehicle->GetVehicleBody()->GetID() == body.body){
            destroyVehicle3D(vehicle);
        }
    }

    // Refusing would strand the body with user data pointing at an entity the caller is
    // about to drop, so park it for the flush. Shapes are refcounts, released either way.
    if (steppingWorld3D || insideCallback3D){
        pendingBodyDestroy3D.push_back(body.body);
    }else{
        JPH::BodyInterface &body_interface = getBodyInterface3D();
        body_interface.RemoveBody(body.body);
        body_interface.DestroyBody(body.body);
    }

    for (int i = 0; i < body.numShapes; i++){
        destroyShape3D(body, i);
    }

    body.body = JPH::BodyID();
}

// capsule on the entity origin, scaled like body shapes
JPH::ShapeRefC PhysicsSystem::createCharacterShape3D(Entity entity, float height, float radius, float size){
    const Vector3 entityScale = absScale(entityWorldScale(scene, entity));
    height *= entityScale.y;
    radius *= maxScaleXZ(entityScale);

    // a sphere when too short for a capsule
    const float halfHeight = 0.5f * height - radius;
    JPH::ShapeSettings::ShapeResult result;
    if (halfHeight > 0.0f){
        result = JPH::CapsuleShapeSettings(size * halfHeight, size * radius).Create();
    }else{
        result = JPH::SphereShapeSettings(size * radius).Create();
    }
    if (!result.IsValid()){
        return NULL;
    }

    const float centerY = std::max(0.5f * height, radius);
    result = JPH::RotatedTranslatedShapeSettings(JPH::Vec3(0.0f, centerY, 0.0f), JPH::Quat::sIdentity(), result.Get()).Create();
    if (!result.IsValid()){
        return NULL;
    }

    return result.Get();
}

void PhysicsSystem::refreshCharacter3DContacts(JPH::CharacterVirtual* character){
    const Entity entity = static_cast<Entity>(character->GetUserData());
    const Character3DComponent* component = scene->findComponent<Character3DComponent>(entity);
    // removed by a script since
    if (!component || component->character != character){
        return;
    }
    const JPH::ObjectLayer layer = getObjectLayer3D(component->categoryBits, component->maskBits);
    // the last step may have left it without one
    character->SetListener(characterListener3D);
    character->RefreshContacts(world3D.GetDefaultBroadPhaseLayerFilter(layer), world3D.GetDefaultLayerFilter(layer),
        CharacterBodyFilter3D(scene, entity), JPH::ShapeFilter(), *temp_allocator);
}

bool PhysicsSystem::needsCharacterLoad3D(Entity entity, const Character3DComponent& character){
    if (character.needReloadCharacter || character.character){
        return character.needReloadCharacter;
    }
    resolveWorldPose(scene, entity);
    return entityWorldScale(scene, entity) != character.loadedScale;
}

bool PhysicsSystem::loadCharacter3D(Entity entity){
    // the inner body needs the locks the step holds
    if (steppingWorld3D || insideCallback3D){
        Log::error("Cannot load a 3D character while the physics world is stepping, retrying next update");
        return false;
    }

    resolveWorldPose(scene, entity);

    Character3DComponent& character = scene->getComponent<Character3DComponent>(entity);
    destroyCharacter3D(character);

    if (scene->findComponent<Body3DComponent>(entity)){
        Log::warn("3D Character entity %u also has a 3D Body, both move it", entity);
    }

    // one that fails is tried again when a setting or its scale changes
    const Vector3 entityScale = entityWorldScale(scene, entity);
    character.needReloadCharacter = false;
    character.loadedScale = entityScale;

    JPH::Ref<JPH::CharacterVirtualSettings> settings = new JPH::CharacterVirtualSettings();
    settings->mShape = createCharacterShape3D(entity, character.height, character.radius, 1.0f);
    if (!settings->mShape){
        Log::error("Cannot create the capsule of 3D Character entity: %u", entity);
        return false;
    }
    settings->mMaxSlopeAngle = Angle::degToRad(character.maxSlopeAngle);
    settings->mMass = character.mass;
    settings->mMaxStrength = character.maxStrength;
    settings->mCharacterPadding = character.padding;
    settings->mSupportingVolume = getCharacter3DSupportingVolume(character, character.radius, entityScale, character.padding);
    if (character.innerBody){
        settings->mInnerBodyShape = createCharacterShape3D(entity, character.height, character.radius, 0.9f);
        settings->mInnerBodyLayer = getObjectLayer3D(character.categoryBits, character.maskBits);
    }

    Transform* transform = scene->findComponent<Transform>(entity);
    const Vector3 position = transform ? transform->worldPosition : Vector3::ZERO;

    ensureWorld3D();
    character.character = new JPH::CharacterVirtual(settings, JPH::RVec3(position.x, position.y, position.z), JPH::Quat::sIdentity(), entity, &world3D);
    if (settings->mInnerBodyShape && character.character->GetInnerBodyID().IsInvalid()){
        Log::error("Cannot create the inner body of 3D Character for entity %u: MAX_BODIES_3D reached", entity);
    }
    character.character->SetListener(characterListener3D);
    character.character->SetCharacterVsCharacterCollision(characterCollision3D);
    characterCollision3D->Add(character.character);
    character.previousPosition = position;
    character.syncedPosition = position;
    character.loadedCategoryBits = character.categoryBits;
    character.loadedMaskBits = character.maskBits;

    // last, as its shouldCollide3D scripts can add or remove characters
    refreshCharacter3DContacts(character.character);

    return true;
}

void PhysicsSystem::destroyCharacter3D(Character3DComponent& character){
    if (!character.character){
        return;
    }

    JPH::CharacterVirtual* jcharacter = character.character;
    character.character = NULL;

    characterListener3D->forget(jcharacter);
    characterCollision3D->Remove(jcharacter);
    // its inner body needs the locks the step holds
    if (steppingWorld3D || insideCallback3D){
        pendingCharacterDestroy3D.push_back(jcharacter);
    }else{
        delete jcharacter;
    }
}

void PhysicsSystem::setCharacter3DPosition(Entity entity, Character3DComponent& character, Vector3 position){
    resolvePlacedParents(entity, true, false);

    // the next step takes it from the transform
    if (steppingWorld3D || insideCallback3D || !character.character){
        if (Transform* transform = scene->findComponent<Transform>(entity)){
            setTransformWorldPose(scene, *transform, &position, NULL);
        }
        return;
    }

    // jumps, not interpolated
    character.previousPosition = position;
    character.character->SetPosition(JPH::RVec3(position.x, position.y, position.z));
    refreshCharacter3DContacts(character.character);

    // its shouldCollide3D scripts can add or remove characters
    if (Character3DComponent* current = scene->findComponent<Character3DComponent>(entity)){
        updateTransformFromCharacter3D(entity, *current, 1.0f);
    }
}

bool PhysicsSystem::setCharacter3DShape(Entity entity, Character3DComponent& character, float height, float radius, bool checkFit){
    if (steppingWorld3D || insideCallback3D){
        Log::error("Cannot change a 3D character shape while the physics world is stepping");
        return false;
    }
    if (!character.character){
        character.height = height;
        character.radius = radius;
        character.needReloadCharacter = true;
        return true;
    }

    JPH::ShapeRefC shape = createCharacterShape3D(entity, height, radius, 1.0f);
    if (!shape){
        Log::error("Cannot create the capsule of 3D Character entity: %u", entity);
        return false;
    }

    JPH::CharacterVirtual* jcharacter = character.character;
    const float maxPenetration = checkFit ? 1.5f * world3D.GetPhysicsSettings().mPenetrationSlop : std::numeric_limits<float>::max();
    const JPH::ObjectLayer layer = getObjectLayer3D(character.categoryBits, character.maskBits);
    // SetShape finds the ground with the new capsule
    const JPH::Plane previousSupport = jcharacter->GetSupportingVolume();
    // the last step may have left it without one
    jcharacter->SetListener(characterListener3D);
    jcharacter->SetSupportingVolume(getCharacter3DSupportingVolume(character, radius, entityWorldScale(scene, entity), jcharacter->GetCharacterPadding()));
    if (!jcharacter->SetShape(shape, maxPenetration,
            world3D.GetDefaultBroadPhaseLayerFilter(layer), world3D.GetDefaultLayerFilter(layer),
            CharacterBodyFilter3D(scene, entity), JPH::ShapeFilter(), *temp_allocator)){
        jcharacter->SetSupportingVolume(previousSupport);
        return false;
    }
    if (!jcharacter->GetInnerBodyID().IsInvalid()){
        jcharacter->SetInnerBodyShape(createCharacterShape3D(entity, height, radius, 0.9f));
    }

    // its shouldCollide3D scripts can add or remove characters
    if (Character3DComponent* current = scene->findComponent<Character3DComponent>(entity)){
        current->height = height;
        current->radius = radius;
        current->loadedScale = entityWorldScale(scene, entity);
    }

    return true;
}

// the capsule sits padding above the feet, and contacts on its sides never hold it up
JPH::Plane PhysicsSystem::getCharacter3DSupportingVolume(const Character3DComponent& character, float radius, const Vector3& scale, float padding){
    radius *= maxScaleXZ(absScale(scale));
    const float angle = std::clamp(Angle::degToRad(std::max(character.supportAngle, character.maxSlopeAngle)), 0.0f, Angle::degToRad(90.0f));
    const float tolerance = 1.0e-3f; // Jolt's collision tolerance
    const float height = std::min((radius + padding) * (1.0f - std::cos(angle)) + tolerance, radius + padding - tolerance);

    return JPH::Plane(JPH::Vec3::sAxisY(), -height);
}

void PhysicsSystem::updateCharacter3DSupport(Character3DComponent& character){
    if (!character.character){
        return;
    }

    character.character->SetMaxSlopeAngle(Angle::degToRad(character.maxSlopeAngle));
    character.character->SetSupportingVolume(getCharacter3DSupportingVolume(character, character.radius, character.loadedScale, character.character->GetCharacterPadding()));
}

// a layer changed near it can take its ground away
bool PhysicsSystem::nearLayerChange3D(const Character3DComponent& character) const{
    if (pendingWake3D.empty() || !character.character){
        return false;
    }
    const JPH::CharacterVirtual* jcharacter = character.character;
    JPH::AABox bounds = jcharacter->GetShape()->GetWorldSpaceBounds(jcharacter->GetCenterOfMassTransform(), JPH::Vec3::sOne());
    bounds.ExpandBy(JPH::Vec3::sReplicate(std::max(character.padding, 0.0f) + std::max(character.stepDown, 0.0f)));
    for (const JPH::AABox& wake : pendingWake3D){
        if (wake.Overlaps(bounds)){
            return true;
        }
    }

    return false;
}

void PhysicsSystem::updateCharacter3D(Entity entity, float stepTime){
    Character3DComponent* character = &scene->getComponent<Character3DComponent>(entity);
    JPH::CharacterVirtual* jcharacter = character->character;

    // bits written to the component, before anything finds contacts
    const bool filtered = character->categoryBits != character->loadedCategoryBits || character->maskBits != character->loadedMaskBits;
    if (filtered){
        applyCharacter3DFilter(*character, false);
    }

    resolveCharacterPose(scene, entity);
    Transform* transform = scene->findComponent<Transform>(entity);
    const Vector3 placed = transform ? transform->worldPosition : Vector3::ZERO;
    const bool moved = transform && placed != character->syncedPosition;

    // a scale animation keeps its motion
    const Vector3 scale = entityWorldScale(scene, entity);
    if (scale != character->loadedScale){
        // a scale no capsule fits is reported once
        character->loadedScale = scale;
        setCharacter3DShape(entity, *character, character->height, character->radius, false);
    }

    // moved by a script or an animation, it jumps there
    if (moved){
        jcharacter->SetPosition(JPH::RVec3(placed.x, placed.y, placed.z));
    }
    // and finds its contacts again, as with new bits
    if (moved || filtered || nearLayerChange3D(*character)){
        refreshCharacter3DContacts(jcharacter);
    }

    // a refresh runs shouldCollide3D scripts
    character = scene->findComponent<Character3DComponent>(entity);
    if (!character || character->character != jcharacter){
        return;
    }

    const JPH::RVec3 oldPosition = jcharacter->GetPosition();
    character->previousPosition = Vector3(oldPosition.GetX(), oldPosition.GetY(), oldPosition.GetZ());

    if (character->kinematic){
        character->syncedPosition = character->previousPosition;
        // a jump asked for while held does not wait for the release
        character->needJump = false;
        return;
    }

    const JPH::Vec3 up = jcharacter->GetUp();
    const float lastGroundSpeed = jcharacter->GetGroundVelocity().Dot(up);
    jcharacter->UpdateGroundVelocity();

    const JPH::Vec3 gravity = world3D.GetGravity() * character->gravityFactor;
    const JPH::Vec3 velocity = jcharacter->GetLinearVelocity();
    const JPH::Vec3 verticalVelocity = velocity.Dot(up) * up;
    const JPH::Vec3 groundVelocity = jcharacter->GetGroundVelocity();
    JPH::Vec3 moveVelocity(character->moveVelocity.x, character->moveVelocity.y, character->moveVelocity.z);
    moveVelocity -= moveVelocity.Dot(up) * up;

    // standing, it moves with the ground until leaving it
    const bool onGround = jcharacter->GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround;
    JPH::Vec3 newVelocity = verticalVelocity;
    // standing still on ground that holds it, gravity straight down would only push it along a tilted contact, off an edge
    const bool downwardGravity = gravity.Dot(up) <= 0.0f && (gravity - gravity.Dot(up) * up).IsNearZero();
    bool resting = false;
    bool descending = false;
    // a platform moved once a frame changes its speed at each step
    const float groundSpeed = std::max({groundVelocity.Dot(up), lastGroundSpeed, 0.0f});
    if (onGround && verticalVelocity.Dot(up) - groundSpeed < 0.1f){
        newVelocity = groundVelocity;
        resting = isCharacterStanding3D(*character) && groundVelocity.IsNearZero() && downwardGravity;
        // ground going down moves after the character, which would stop at it: the step down follows it
        descending = character->stepDown > 0.0f && groundVelocity.Dot(up) < 0.0f;
        if (descending){
            newVelocity -= groundVelocity.Dot(up) * up;
        }
    }
    if (character->needJump){
        newVelocity = (onGround ? groundVelocity : JPH::Vec3::sZero()) + character->jumpSpeed * up;
        character->needJump = false;
        resting = false;
        descending = false;
    }
    if (!resting && !descending){
        newVelocity += gravity * stepTime;
    }

    if (onGround){
        // under 1 cm/s it stays where it rests
        if (!resting){
            newVelocity += moveVelocity;
        }
    }else{
        // steers from the momentum it has
        const JPH::Vec3 horizontalVelocity = velocity - verticalVelocity;
        newVelocity += horizontalVelocity + (moveVelocity - horizontalVelocity) * airControlInStep(character->airControl, scene->getTimeScale());
    }
    jcharacter->SetLinearVelocity(newVelocity);

    JPH::CharacterVirtual::ExtendedUpdateSettings settings;
    settings.mStickToFloorStepDown = -character->stepDown * up;
    settings.mWalkStairsStepUp = character->stepUp * up;

    // Jolt tracks contacts only for a listener, so it is set while something needs one
    const bool heard = !shouldCollide3D.empty() || !onContactAdded3D.empty() || !onContactPersisted3D.empty() || !onContactRemoved3D.empty();
    jcharacter->SetListener(heard || isCharacterStanding3D(*character) ? characterListener3D : nullptr);

    const JPH::ObjectLayer layer = getObjectLayer3D(character->categoryBits, character->maskBits);
    jcharacter->ExtendedUpdate(stepTime, gravity, settings, world3D.GetDefaultBroadPhaseLayerFilter(layer), world3D.GetDefaultLayerFilter(layer),
        CharacterBodyFilter3D(scene, entity), JPH::ShapeFilter(), *temp_allocator);

    // a ceiling stops the rise
    const float rise = jcharacter->GetLinearVelocity().Dot(up);
    const float risen = JPH::Vec3(jcharacter->GetPosition() - oldPosition).Dot(up) / stepTime;
    if (rise > 0.0f && risen < rise){
        jcharacter->SetLinearVelocity(jcharacter->GetLinearVelocity() - (rise - std::max(risen, 0.0f)) * up);
    }

    // a body it woke can run a script that adds, removes or moves characters;
    // one moved there jumps at the next step
    character = scene->findComponent<Character3DComponent>(entity);
    transform = scene->findComponent<Transform>(entity);
    if (character && character->character == jcharacter && (!transform || transform->worldPosition == placed)){
        updateTransformFromCharacter3D(entity, *character, 1.0f);
    }
}

// one let go stands as it was placed, unless a script moved it
void PhysicsSystem::setVehicle3DWheels(Entity entity, Vehicle3DComponent& vehicle, const std::vector<Vehicle3DWheel>& wheels){
    for (const Vehicle3DWheel& wheel : vehicle.wheels){
        auto same = [&](const Vehicle3DWheel& kept){ return kept.entity == wheel.entity; };
        if (!hasVehicleWheel(scene, entity, wheel.entity) || std::any_of(wheels.begin(), wheels.end(), same)){
            continue;
        }
        Transform& transform = scene->getComponent<Transform>(wheel.entity);
        if (transform.position == wheel.position && transform.rotation == wheel.rotation){
            transform.position = wheel.restPosition;
            transform.rotation = wheel.restRotation;
            transform.needUpdate = true;
        }
    }
    vehicle.wheels = wheels;
}

void PhysicsSystem::destroyVehicle3D(Vehicle3DComponent& vehicle){
    if (!vehicle.vehicle){
        return;
    }

    // Jolt holds its lists while it steps
    if (steppingWorld3D || insideCallback3D){
        pendingVehicleDestroy3D.push_back(vehicle.vehicle);
    }else{
        world3D.RemoveStepListener(vehicle.vehicle);
        world3D.RemoveConstraint(vehicle.vehicle);
    }
    // it may sleep on wheels it no longer has
    pendingWake3D.push_back(vehicle.vehicle->GetVehicleBody()->GetWorldSpaceBounds());
    vehicle.vehicle = nullptr;
}

bool PhysicsSystem::loadVehicle3D(Entity entity){
    Vehicle3DComponent& vehicle = scene->getComponent<Vehicle3DComponent>(entity);
    if (vehicle.vehicle && !vehicle.vehicle->GetVehicleBody()->IsStatic() && !vehicleWheelsChanged(scene, entity, vehicle)){
        return true;
    }
    if (steppingWorld3D || insideCallback3D){
        Log::error("Cannot load a 3D vehicle during a physics step or callback, retrying next update");
        return false;
    }
    destroyVehicle3D(vehicle);

    Body3DComponent* body = scene->findComponent<Body3DComponent>(entity);
    JPH::Body* jbody = body ? getBodyLockInterface3D().TryGetBody(body->body) : nullptr;
    // one made dynamic is still static while its shapes load
    const bool movable = jbody && !jbody->IsStatic();

    // the ones it had were moved since, their rest is kept
    std::vector<Vehicle3DWheel> wheels;
    for (size_t a = 0; a < vehicle.axles.size(); a++){
        for (Entity wheelEntity : {vehicle.axles[a].leftWheel, vehicle.axles[a].rightWheel}){
            if (!hasVehicleWheel(scene, entity, wheelEntity)){
                continue;
            }
            auto same = [&](const Vehicle3DWheel& wheel){ return wheel.entity == wheelEntity; };
            if (std::any_of(wheels.begin(), wheels.end(), same)){
                logRetry(vehicle.loggedWait, entity, "wheel " + std::to_string(wheelEntity) + " is twice in the 3D Vehicle");
                return false;
            }
            Vehicle3DWheel wheel;
            auto kept = std::find_if(vehicle.wheels.begin(), vehicle.wheels.end(), same);
            if (kept != vehicle.wheels.end()){
                wheel = *kept;
            }else if (!movable){
                continue;
            }else{
                const Transform& transform = scene->getComponent<Transform>(wheelEntity);
                wheel.entity = wheelEntity;
                wheel.restPosition = transform.position;
                wheel.restRotation = transform.rotation;
            }
            wheel.axle = a;
            wheels.push_back(wheel);
        }
    }
    setVehicle3DWheels(entity, vehicle, wheels);
    if (!movable){
        if (!body || body->type == BodyType::STATIC){
            logRetry(vehicle.loggedWait, entity, "a 3D Vehicle needs a dynamic 3D Body");
        }
        return false;
    }
    if (wheels.empty()){
        logRetry(vehicle.loggedWait, entity, "the 3D Vehicle has no wheels under it");
        return false;
    }

    // seen from the body
    resolveWorldPose(scene, entity);
    const Transform& transform = scene->getComponent<Transform>(entity);
    const Quaternion toBody = transform.worldRotation.inverse();
    std::vector<JPH::Vec3> rests;
    JPH::Vec3 middle = JPH::Vec3::sZero();
    for (Vehicle3DWheel& wheel : vehicle.wheels){
        const Entity parent = scene->getComponent<Transform>(wheel.entity).parent;
        resolveWorldPose(scene, parent);
        const Transform& parentTransform = scene->getComponent<Transform>(parent);
        wheel.parentRotation = toBody * parentTransform.worldRotation;
        wheel.parentUp = wheel.parentRotation.inverse() * Vector3::UNIT_Y / parentTransform.worldScale;
        if (!std::isfinite(wheel.parentUp.length())){
            wheel.parentUp = Vector3::ZERO;
        }
        rests.push_back(toJoltVector(toBody * (parentTransform.modelMatrix * wheel.restPosition - transform.worldPosition)));
        middle += rests.back() / (float)vehicle.wheels.size();
    }

    // the weight on each, by where the center of mass is
    const JPH::Vec3 center = jbody->GetShape()->GetCenterOfMass() - middle;
    JPH::Vec3 spread = JPH::Vec3::sReplicate(1.0e-6f);
    for (const JPH::Vec3& rest : rests){
        spread += (rest - middle) * (rest - middle);
    }
    JPH::VehicleConstraintSettings settings;
    for (const JPH::Vec3& rest : rests){
        const JPH::Vec3 lever = (rest - middle) * center / spread;
        JoltWheelSettings* wheel = new JoltWheelSettings();
        wheel->rest = rest;
        wheel->share = std::max(1.0f / rests.size() + lever.GetX() + lever.GetZ(), 0.1f / rests.size());
        wheel->mEnableSuspensionForcePoint = true;
        wheel->mAngularDamping = 0.0f;
        settings.mWheels.push_back(wheel);
    }
    JPH::WheeledVehicleControllerSettings* controller = new JPH::WheeledVehicleControllerSettings();
    // in neutral, Jolt asserts that there is one
    controller->mDifferentials.resize(1);
    controller->mDifferentials[0].mLeftWheel = 0;
    settings.mController = controller;

    JPH::VehicleConstraint* constraint = new JPH::VehicleConstraint(*jbody, settings);
    vehicle.vehicle = constraint;
    constraint->SetVehicleCollisionTester(new JoltWheelTester(jbody->GetObjectLayer()));

    // the friction of a body counts up to its default, more holds a tire no better
    constraint->SetCombineFriction([constraint, most = Body3DComponent().friction](JPH::uint index, float& longitudinal, float& lateral, const JPH::Body& ground, const JPH::SubShapeID&){
        const JoltWheelSettings* wheel = static_cast<const JoltWheelSettings*>(constraint->GetWheel(index)->GetSettings());
        longitudinal = lateral = wheel->grip * std::min(ground.GetFriction() / most, 1.0f);
    });
    // both ways share one grip, and a tire past its peak drags against the way it slides
    static_cast<JPH::WheeledVehicleController*>(constraint->GetController())->SetTireMaxImpulseCallback([constraint](JPH::uint index, float& longitudinal, float& lateral,
            float load, float grip, float, float longitudinalSlip, float lateralSlip, float){
        const float along = std::min(longitudinalSlip, 100.0f) / TIRE_PEAK_SLIP;
        const float across = std::min(std::tan(std::min(lateralSlip, 1.57f)), 100.0f) / TIRE_PEAK_SLIP;
        const float slip = std::max(std::hypot(along, across), 1.0f);
        const float sliding = std::min(slip - 1.0f, 1.0f);
        const float most = grip * load * std::max(1.0f - 0.05f * (slip - 1.0f), TIRE_SLIDING_GRIP);
        const float used = constraint->GetWheel(index)->GetLongitudinalLambda();
        longitudinal = most * (1.0f - sliding + sliding * along / slip);
        lateral = std::min(most * across / slip, std::sqrt(std::max(most * most - used * used, 0.0f)));
    });
    constraint->SetPostStepCallback([](JPH::VehicleConstraint& constraint, const JPH::PhysicsStepListenerContext& context){
        for (JPH::Wheel* wheel : constraint.GetWheels()){
            static_cast<JPH::WheelWV*>(wheel)->ApplyTorque(static_cast<const JoltWheelSettings*>(wheel->GetSettings())->driveTorque, context.mDeltaTime);
        }
    });

    // already rolling when it is made again on the move
    const float speed = jbody->GetLinearVelocity().Dot(jbody->GetRotation().RotateAxisZ());
    for (size_t w = 0; w < vehicle.wheels.size(); w++){
        constraint->GetWheel((JPH::uint)w)->SetAngularVelocity(speed / vehicle3DWheelRadius(vehicle, vehicle.wheels[w], *body));
    }

    world3D.AddConstraint(constraint);
    world3D.AddStepListener(constraint);
    vehicle.loggedWait = false;

    return true;
}

// turns the driver's wishes into what Jolt is told for the next step
void PhysicsSystem::updateVehicle3D(Vehicle3DComponent& vehicle, const Body3DComponent& body, float stepTime){
    JPH::VehicleConstraint* constraint = vehicle.vehicle;
    JPH::Body& jbody = *constraint->GetVehicleBody();
    const float throttle = std::clamp(vehicle.throttle, -1.0f, 1.0f);
    const float steering = std::clamp(vehicle.steering, -1.0f, 1.0f);
    const float handbrake = std::clamp(vehicle.handbrake, 0.0f, 1.0f);
    const float assist = std::clamp(vehicle.assist, 0.0f, 1.0f);
    const bool simulated = jbody.IsDynamic() && jbody.GetMotionProperties()->GetInverseMass() > 0.0f;

    if (!jbody.IsActive() && (throttle != 0.0f || std::fabs(steering - vehicle.steer) > 0.01f)){
        getBodyInterface3D().ActivateBody(jbody.GetID());
    }
    if (!jbody.IsActive()){
        vehicle.speed = 0.0f;
        vehicle.gear = 0;
        vehicle.rpm = ENGINE_IDLE_RPM;
        for (JPH::Wheel* wheel : constraint->GetWheels()){
            wheel->SetAngularVelocity(0.0f);
        }
        return;
    }
    if (constraint->GetVehicleCollisionTester()->GetObjectLayer() != jbody.GetObjectLayer()){
        constraint->SetVehicleCollisionTester(new JoltWheelTester(jbody.GetObjectLayer()));
    }

    const JPH::Vec3 up = jbody.GetRotation().RotateAxisY();
    const JPH::Vec3 forward = jbody.GetRotation().RotateAxisZ();
    const JPH::Vec3 center = jbody.GetShape()->GetCenterOfMass();
    const float mass = simulated ? 1.0f / jbody.GetMotionProperties()->GetInverseMass() : 1.0f;
    const float gravity = std::max(world3D.GetGravity().Length() * std::fabs(body.gravityFactor), 1.0e-3f);
    const float grip = std::max(vehicle.grip, 0.01f);

    struct Wheel{
        JPH::WheelWV* wheel;
        JoltWheelSettings* settings;
        const Vehicle3DAxle* axle;
        float load; // N
        float lock; // radians, all the way to the right
    };
    std::vector<Wheel> wheels;
    wheels.reserve(vehicle.wheels.size());
    JPH::Vec3 groundVelocity = JPH::Vec3::sZero();
    float onGround = 0.0f;
    float totalLoad = 0.0f;
    float drivenLoad = 0.0f;
    float drivenSpeed = 0.0f;
    float drivenCount = 0.0f;
    float inertia = 0.0f; // as mass at the road
    // of the wheel that steers the most
    float lock = 0.0f;
    float reach = 0.0f;
    float sumZ = 0.0f, sumZZ = 0.0f, sumTurn = 0.0f, sumZTurn = 0.0f;
    for (size_t w = 0; w < vehicle.wheels.size(); w++){
        Wheel wheel;
        wheel.wheel = static_cast<JPH::WheelWV*>(constraint->GetWheel((JPH::uint)w));
        wheel.settings = const_cast<JoltWheelSettings*>(static_cast<const JoltWheelSettings*>(wheel.wheel->GetSettings()));
        wheel.axle = &vehicle.axles[vehicle.wheels[w].axle];
        const bool contact = wheel.wheel->HasContact();
        wheel.load = contact ? wheel.wheel->GetSuspensionLambda() / collisionStep3D : 0.0f;

        // it rests where it was placed, the spring already pressed by its weight
        JoltWheelSettings& settings = *wheel.settings;
        const float share = mass * settings.share;
        const float radius = vehicle3DWheelRadius(vehicle, vehicle.wheels[w], body);
        const float travel = std::max(wheel.axle->suspensionTravel, 0.01f);
        const float omega = 2.0f * JPH::JPH_PI * std::max(wheel.axle->suspensionFrequency, 0.1f);
        const float sag = gravity / (omega * omega);
        settings.mRadius = radius;
        settings.mWidth = std::max(wheel.axle->wheelWidth * std::fabs(body.loadedScale.x), 0.01f);
        settings.mPosition = settings.rest + JPH::Vec3(0.0f, travel + radius, 0.0f);
        settings.mSuspensionMinLength = 0.3f * radius;
        settings.mSuspensionMaxLength = radius + travel + std::min(travel, sag);
        settings.mSuspensionPreloadLength = std::max(sag - travel, 0.0f);
        // past its travel it gets stiffer, and gives none of that back
        const float bump = 1.0f + BUMP_STOP * std::max(radius - wheel.wheel->GetSuspensionLength(), 0.0f) / travel;
        const float stiffness = share * omega * omega * (vehicle.wheels[w].lift > vehicle.wheels[w].previousLift ? bump : 1.0f);
        settings.mSuspensionSpring = JPH::SpringSettings(JPH::ESpringMode::StiffnessAndDamping, stiffness, 2.0f * bump * share * omega * std::max(wheel.axle->suspensionDamping, 0.0f));
        // pushed closer to the center of mass it leans less, and the assist keeps it from tipping over
        const float side = std::fabs(settings.rest.GetX() - center.GetX());
        const float arm = (center.GetY() - settings.rest.GetY() + radius) * std::clamp(vehicle.bodyRoll, 0.0f, 1.0f);
        const float steady = side > 0.01f ? std::min(arm, 0.8f * side / grip) : arm;
        settings.mSuspensionForcePoint = JPH::Vec3(settings.rest.GetX(), center.GetY() - arm - (steady - arm) * assist, settings.rest.GetZ());
        settings.mInertia = share * radius * radius * (wheel.axle->driven ? 0.2f : 0.04f);
        settings.grip = std::max(vehicle.grip * wheel.axle->grip, 0.0f);
        settings.driveTorque = 0.0f;

        inertia += settings.mInertia / (radius * radius);
        totalLoad += wheel.load;
        if (contact){
            groundVelocity += wheel.wheel->GetContactPointVelocity();
            onGround += 1.0f;
        }
        if (wheel.axle->driven){
            drivenLoad += wheel.load;
            drivenSpeed += wheel.wheel->GetAngularVelocity() * radius;
            drivenCount += 1.0f;
        }

        wheel.lock = Angle::degToRad(std::clamp(wheel.axle->steerAngle, -80.0f, 80.0f));
        const float z = settings.rest.GetZ() - center.GetZ();
        if (std::fabs(wheel.lock) > std::fabs(lock)){
            lock = wheel.lock;
            reach = z;
        }
        sumZ += z;
        sumZZ += z * z;
        sumTurn += std::tan(wheel.lock);
        sumZTurn += z * std::tan(wheel.lock);
        wheels.push_back(wheel);
    }
    const float count = (float)wheels.size();
    drivenSpeed = drivenCount > 0.0f ? drivenSpeed / drivenCount : 0.0f;

    // a line through the wheels: how tight it turns at full lock, in 1/m, and what it turns around
    const float spread = count * sumZZ - sumZ * sumZ;
    const float bend = spread > 0.01f ? (count * sumZTurn - sumZ * sumTurn) / spread : 0.0f;
    const bool turns = std::fabs(bend) > 1.0e-4f;
    const float pivot = turns ? (sumZ - sumTurn / bend) / count : 0.0f;

    const JPH::Vec3 velocity = jbody.GetLinearVelocity() - (onGround > 0.0f ? groundVelocity / onGround : JPH::Vec3::sZero());
    const float speed = velocity.Dot(forward);
    const float fast = std::fabs(speed);
    const float turning = -jbody.GetAngularVelocity().Dot(up); // to the right
    vehicle.speed = speed;

    // against the way it goes the throttle brakes, near a stop it holds the vehicle
    const bool reversing = throttle * speed < 0.0f && fast > 1.0f;
    const float drive = reversing ? 0.0f : throttle * (1.0f - handbrake);
    const bool holding = throttle == 0.0f && fast < 0.5f;
    const float brake = std::max(std::clamp(vehicle.brake, 0.0f, 1.0f), reversing ? std::fabs(throttle) : 0.0f);
    const float braking = std::max(vehicle.braking, 0.0f);

    // as much as the steered tires can use, less while they brake, and wherever they are sliding to
    const float turn = 1.0f - 0.3f * std::min(brake * braking / (grip * gravity), 1.0f);
    const float peak = turn * TIRE_PEAK_SLIP;
    const float across = speed > 3.0f ? -velocity.Dot(jbody.GetRotation().RotateAxisX()) : 0.0f;
    const float sliding = speed > 3.0f ? (lock < 0.0f ? -1.0f : 1.0f) * std::atan2(across + turning * reach, speed) : 0.0f;
    const float hold = std::atan2(std::fabs(std::tan(lock)) * turn * grip * gravity, std::fabs(bend) * speed * speed) + 0.5f * peak;
    const float full = std::fabs(lock);
    const float most = full + (std::min(full, std::max(hold, sliding + peak)) - full) * assist;
    const float least = full + (std::min(full, std::max(hold, -sliding + peak)) - full) * assist;
    float target = full > 0.0f ? steering * (steering > 0.0f ? most : least) / full : steering;
    if (!simulated && steering == 0.0f && fast > 1.0f && turns){
        target = std::clamp(std::atan(turning / speed * std::tan(lock) / bend) / lock, -1.0f, 1.0f);
    }
    const float steerStep = stepTime / std::max(vehicle.steerTime, 1.0e-3f);
    vehicle.steer += std::clamp(target - vehicle.steer, -steerStep, steerStep);
    const float curvature = turns ? bend * std::tan(lock * vehicle.steer) / std::tan(lock) : 0.0f;

    // each gear is a step faster and pulls that much less
    const int gears = std::max(vehicle.gears, 1);
    const float topSpeed = std::max(vehicle.topSpeed, 0.1f);
    const float firstSpeed = topSpeed / std::pow(GEAR_STEP, (float)(gears - 1));
    auto gearSpeed = [&](int gear){
        return gear < 0 ? std::min(firstSpeed, 0.3f * topSpeed) : firstSpeed * std::pow(GEAR_STEP, (float)(std::max(gear, 1) - 1));
    };
    const int oldGear = vehicle.gear;
    vehicle.shiftTime = std::max(vehicle.shiftTime - stepTime, 0.0f);
    if (drive < 0.0f){
        vehicle.gear = -1;
    }else if (drive == 0.0f && fast < 0.5f){
        vehicle.gear = 0;
    }else if (vehicle.gear < 1){
        vehicle.gear = drive > 0.0f || speed > 0.0f ? 1 : -1;
    }else if (vehicle.shiftTime == 0.0f && onGround > 0.0f){
        const float revs = fast / gearSpeed(vehicle.gear);
        if (revs > 0.6f + 0.32f * drive && vehicle.gear < gears){
            vehicle.gear++;
        }else if (vehicle.gear > gears || (revs < 0.35f + 0.25f * drive && vehicle.gear > 1)){
            vehicle.gear--;
        }
    }
    if (vehicle.gear != oldGear && vehicle.gear > 0 && oldGear > 0){
        vehicle.shiftTime = GEAR_SHIFT_TIME;
    }

    const float limit = gearSpeed(vehicle.gear);
    const float revs = std::min(std::fabs(drivenCount > 0.0f ? drivenSpeed : speed) / limit, 1.0f);
    const float rpm = ENGINE_IDLE_RPM + (ENGINE_MAX_RPM - ENGINE_IDLE_RPM) * revs;
    vehicle.rpm = vehicle.rpm > 0.0f ? vehicle.rpm + (rpm - vehicle.rpm) * std::min(12.0f * stepTime, 1.0f) : rpm;

    // the damping of the body is overcome, or it would never reach its top speed
    float pull = 0.0f;
    if (vehicle.shiftTime == 0.0f && drive != 0.0f && simulated){
        const float fading = std::clamp((1.0f - std::fabs(drivenSpeed) / limit) * 20.0f, 0.0f, 1.0f);
        pull = drive * (mass + inertia) * std::max(vehicle.acceleration, 0.0f) * std::min(firstSpeed / limit, 1.0f) * fading;
        pull += std::fabs(drive) * mass * jbody.GetMotionProperties()->GetLinearDamping() * speed;
    }
    // past the top speed, downhill or after a boost, the air holds it back
    const float overspeed = std::max(speed * speed / (topSpeed * topSpeed) - 1.0f, 0.0f) * std::max(vehicle.acceleration, 0.0f) * firstSpeed / topSpeed;
    const float slowing = (mass + inertia) * (holding ? std::max(braking, gravity) : brake * braking + overspeed + (drive == 0.0f ? COASTING : 0.0f));

    for (Wheel& wheel : wheels){
        JoltWheelSettings& settings = *wheel.settings;

        // the wheels inside the turn steer more
        const float inside = std::max(1.0f + settings.rest.GetX() * curvature, 0.2f);
        settings.mMaxSteerAngle = std::atan(std::tan(wheel.lock * vehicle.steer) / inside);

        if (!simulated){
            settings.mMaxBrakeTorque = 0.0f;
            wheel.wheel->SetAngularVelocity(speed / settings.mRadius);
            continue;
        }

        // the assist asks no more of a tire than it holds, the turn first
        const float turned = std::min(std::tan(std::min(wheel.wheel->mLateralSlip, 1.0f)) / TIRE_PEAK_SLIP, 1.0f);
        const float left = std::sqrt(1.0f - turned * turned);
        const float holds = wheel.wheel->HasContact() ? 0.97f * wheel.wheel->mCombinedLongitudinalFriction * wheel.load : FLT_MAX;
        if (wheel.axle->driven){
            const float force = pull * (drivenLoad > 0.0f ? wheel.load / drivenLoad : 1.0f / drivenCount);
            const float limited = std::clamp(force, -holds * std::max(left, 0.2f), holds * std::max(left, 0.2f));
            settings.driveTorque = (force + (limited - force) * assist) * settings.mRadius;
        }
        const float force = slowing * (totalLoad > 0.0f ? wheel.load / totalLoad : settings.share);
        const float limited = holding ? force : std::min(force, holds * std::max(left, 0.7f));
        const float held = wheel.axle->handbrake ? 2.0f * handbrake * settings.grip * mass * gravity / count : 0.0f;
        const float brakes = force + (limited - force) * assist + held;
        settings.mMaxBrakeTorque = brakes * settings.mRadius;
        // any brake keeps a stopped wheel locked in Jolt, one the tire overcomes rolls again
        const float slowed = brakes * settings.mRadius * settings.mRadius / settings.mInertia * stepTime;
        if (wheel.wheel->GetAngularVelocity() == 0.0f && brakes < holds && fast > slowed){
            wheel.wheel->SetAngularVelocity(speed / settings.mRadius);
        }
    }
    static_cast<JPH::WheeledVehicleController*>(constraint->GetController())->SetDriverInput(0.0f, 1.0f, 1.0f, 0.0f);

    // turns as its wheels say, not as it slides
    if (simulated && onGround > 0.5f * count){
        // and no further than the back tires follow
        const float behind = speed > 3.0f && turns ? std::atan2(across + turning * pivot, speed) : 0.0f;
        const float lost = behind - std::clamp(behind, -0.7f * TIRE_PEAK_SLIP, 0.7f * TIRE_PEAK_SLIP);
        const float wanted = speed * curvature + VEHICLE_SLIDE_ASSIST * lost;
        const float highest = grip * gravity / std::max(fast, 1.0f);
        const float correction = (std::clamp(wanted, -highest, highest) - turning) * VEHICLE_YAW_ASSIST * assist * (1.0f - handbrake);
        const JPH::Vec3 local = jbody.GetRotation().Conjugated() * up;
        const float yawInertia = 1.0f / std::max(local.Dot(jbody.GetMotionProperties()->GetLocalSpaceInverseInertia().Multiply3x3(local)), 1.0e-9f);
        jbody.AddTorque(up * (-correction * yawInertia));
    }
}

void PhysicsSystem::readVehicle3D(Vehicle3DComponent& vehicle, float stepTime){
    for (size_t w = 0; w < vehicle.wheels.size(); w++){
        Vehicle3DWheel& wheel = vehicle.wheels[w];
        const JPH::WheelWV* jwheel = static_cast<const JPH::WheelWV*>(vehicle.vehicle->GetWheel((JPH::uint)w));
        const JPH::WheelSettings* settings = jwheel->GetSettings();

        const float turned = jwheel->GetAngularVelocity() * stepTime;
        wheel.previousLift = wheel.lift;
        wheel.previousSteer = wheel.steer;
        wheel.previousSpin = std::fmod(wheel.spin, 2.0f * JPH::JPH_PI);
        wheel.lift = settings->mPosition.GetY() - static_cast<const JoltWheelSettings*>(settings)->rest.GetY() - std::max(jwheel->GetSuspensionLength(), settings->mSuspensionMinLength);
        wheel.steer = jwheel->GetSteerAngle();
        wheel.spin = wheel.previousSpin + turned;
        // a ground put under it, Jolt only wakes it for a moving one
        if (!vehicle.vehicle->GetVehicleBody()->IsActive() && std::fabs(wheel.lift - wheel.previousLift) > 0.001f){
            getBodyInterface3D().ActivateBody(vehicle.vehicle->GetVehicleBody()->GetID());
        }

        wheel.ground = NULL_ENTITY;
        wheel.slip = 0.0f;
        if (jwheel->HasContact()){
            wheel.ground = static_cast<Entity>(getBodyInterface3D().GetUserData(jwheel->GetContactBodyID()));
            wheel.contactPosition = Vector3(jwheel->GetContactPosition().GetX(), jwheel->GetContactPosition().GetY(), jwheel->GetContactPosition().GetZ());
            wheel.contactNormal = Vector3(jwheel->GetContactNormal().GetX(), jwheel->GetContactNormal().GetY(), jwheel->GetContactNormal().GetZ());

            const JPH::Vec3 velocity = vehicle.vehicle->GetVehicleBody()->GetPointVelocity(jwheel->GetContactPosition()) - jwheel->GetContactPointVelocity();
            const float along = velocity.Dot(jwheel->GetContactLongitudinal());
            const float across = velocity.Dot(jwheel->GetContactLateral());
            wheel.slip = std::hypot(jwheel->GetAngularVelocity() * settings->mRadius - along, across) / (std::max(std::fabs(along), 3.0f) * TIRE_PEAK_SLIP);
        }
    }
}

void PhysicsSystem::updateVehicle3DWheels(Vehicle3DComponent& vehicle, float alpha){
    if (!vehicle.vehicle){
        return;
    }

    for (Vehicle3DWheel& wheel : vehicle.wheels){
        Transform* transform = scene->findComponent<Transform>(wheel.entity);
        if (!transform){
            continue;
        }
        const float lift = wheel.previousLift + (wheel.lift - wheel.previousLift) * alpha;
        const float steer = wheel.previousSteer + (wheel.steer - wheel.previousSteer) * alpha;
        const float spin = wheel.previousSpin + (wheel.spin - wheel.previousSpin) * alpha;

        const Quaternion toParent = wheel.parentRotation.inverse();
        const Quaternion turned = Quaternion(Angle::radToDefault(steer), Vector3::UNIT_Y) * Quaternion(Angle::radToDefault(spin), Vector3::UNIT_X);
        wheel.position = wheel.restPosition + wheel.parentUp * lift;
        wheel.rotation = toParent * turned * wheel.parentRotation * wheel.restRotation;
        if (transform->position != wheel.position || transform->rotation != wheel.rotation){
            transform->position = wheel.position;
            transform->rotation = wheel.rotation;
            transform->needUpdate = true;
        }
    }
}

// a part in its vehicle's space, with the wheels where they were placed
static Matrix4 vehicleRestMatrix(Scene* scene, Entity entity, Entity part){
    const Vehicle3DComponent* vehicle = scene->findComponent<Vehicle3DComponent>(entity);
    Matrix4 matrix;
    while (part != entity){
        const Transform& transform = scene->getComponent<Transform>(part);
        Vector3 position = transform.position;
        Quaternion rotation = transform.rotation;
        for (size_t w = 0; vehicle && w < vehicle->wheels.size(); w++){
            if (vehicle->wheels[w].entity == part){
                position = vehicle->wheels[w].restPosition;
                rotation = vehicle->wheels[w].restRotation;
            }
        }
        matrix = Matrix4::translateMatrix(position) * rotation.getRotationMatrix() * Matrix4::scaleMatrix(transform.scale) * matrix;
        part = transform.parent;
    }
    return matrix;
}

// a model's nodes are parts of their own
static void getPartTriangles(Scene* scene, Entity entity, Entity part, std::vector<Vector3>& corners){
    const MeshComponent* mesh = scene->findComponent<MeshComponent>(part);
    if (!mesh || mesh->numSubmeshes == 0){
        return;
    }
    const Matrix4 matrix = vehicleRestMatrix(scene, entity, part);
    // not one placed nowhere
    if (std::isfinite((matrix * Vector3(1, 1, 1)).length())){
        PhysicsSystem::getMeshTriangles(scene, part, matrix, corners);
    }
}

std::vector<Vehicle3DAxle> PhysicsSystem::findVehicle3DAxles(Scene* scene, Entity entity){
    std::vector<Vehicle3DAxle> axles;

    struct Found{
        Entity entity;
        Vector3 position; // in the vehicle
        float radius;
        float width;
    };
    std::vector<Found> found;
    if (!scene->findComponent<Transform>(entity)){
        return axles;
    }
    auto transforms = scene->getComponentArray<Transform>();
    for (size_t i = 0; i < transforms->size(); i++){
        const Entity candidate = transforms->getEntity(i);
        std::string name = scene->getEntityName(candidate);
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c){ return (char)std::tolower(c); });
        const bool named = name.find("wheel") != std::string::npos || name.find("tire") != std::string::npos || name.find("tyre") != std::string::npos;
        // parents come first, a tire in a wheel is part of it
        if (!named || name.find("steer") != std::string::npos || !scene->isParentOf(entity, candidate) ||
                std::any_of(found.begin(), found.end(), [&](const Found& wheel){ return scene->isParentOf(wheel.entity, candidate); })){
            continue;
        }

        std::vector<Vector3> corners;
        getPartTriangles(scene, entity, candidate, corners);
        const bool group = corners.empty();
        for (size_t p = i + 1; p < transforms->size(); p++){
            const Entity part = transforms->getEntity(p);
            if (scene->isParentOf(candidate, part)){
                getPartTriangles(scene, entity, part, corners);
            }
        }
        if (corners.empty()){
            continue;
        }
        AABB bounds;
        for (const Vector3& corner : corners){
            bounds.merge(corner);
        }
        const Vector3 size = bounds.getSize();
        // a group of wheels, not of the parts of one
        if (group && (size.x > size.y || size.z > 1.5f * size.y)){
            continue;
        }
        const float radius = 0.5f * std::max(size.y, size.z);
        if (radius > 0.0f){
            found.push_back({candidate, vehicleRestMatrix(scene, entity, candidate) * Vector3::ZERO, radius, size.x});
        }
    }

    // front to back, then from the outside
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b){ return a.position.z > b.position.z; });
    for (size_t first = 0; first < found.size();){
        size_t last = first;
        std::vector<Found> sides[2];
        while (last < found.size() && found[first].position.z - found[last].position.z < found[first].radius){
            sides[found[last].position.x > 0.0f ? 0 : 1].push_back(found[last]);
            last++;
        }
        for (std::vector<Found>& side : sides){
            std::sort(side.begin(), side.end(), [](const Found& a, const Found& b){ return std::fabs(a.position.x) > std::fabs(b.position.x); });
        }
        for (size_t pair = 0; pair < std::max(sides[0].size(), sides[1].size()); pair++){
            const Found& wheel = pair < sides[0].size() ? sides[0][pair] : sides[1][pair];
            Vehicle3DAxle axle;
            axle.leftWheel = pair < sides[0].size() ? sides[0][pair].entity : NULL_ENTITY;
            axle.rightWheel = pair < sides[1].size() ? sides[1][pair].entity : NULL_ENTITY;
            axle.wheelRadius = wheel.radius;
            axle.wheelWidth = wheel.width;
            axle.steerAngle = first == 0 ? 35.0f : 0.0f;
            axle.driven = axle.handbrake = first > 0;
            axles.push_back(axle);
        }
        first = last;
    }

    return axles;
}

Shape3D PhysicsSystem::fitVehicle3DBody(Scene* scene, Entity entity, const std::vector<Vehicle3DAxle>& axles){
    Shape3D shape;
    shape.type = Shape3DType::BOX;
    shape.density = 150.0f;
    if (!scene->findComponent<Transform>(entity)){
        return shape;
    }

    AABB bounds;
    std::vector<Entity> wheels;
    for (const Vehicle3DAxle& axle : axles){
        for (Entity wheel : {axle.leftWheel, axle.rightWheel}){
            if (hasVehicleWheel(scene, entity, wheel)){
                const Vector3 center = vehicleRestMatrix(scene, entity, wheel) * Vector3::ZERO;
                bounds.merge(center - Vector3(axle.wheelWidth * 0.5f, 0, 0));
                bounds.merge(center + Vector3(axle.wheelWidth * 0.5f, 0, 0));
                wheels.push_back(wheel);
            }
        }
    }
    // lower than that it hits the curbs its wheels climb
    const float bottom = wheels.empty() ? -FLT_MAX : bounds.getMinimum().y;

    auto transforms = scene->getComponentArray<Transform>();
    for (size_t i = 0; i < transforms->size(); i++){
        const Entity part = transforms->getEntity(i);
        if ((part != entity && !scene->isParentOf(entity, part)) ||
                std::any_of(wheels.begin(), wheels.end(), [&](Entity wheel){ return wheel == part || scene->isParentOf(wheel, part); })){
            continue;
        }
        std::vector<Vector3> corners;
        getPartTriangles(scene, entity, part, corners);
        for (const Vector3& corner : corners){
            bounds.merge(corner);
        }
    }

    if (!bounds.isNull()){
        const Vector3 low(bounds.getMinimum().x, std::max(bounds.getMinimum().y, bottom), bounds.getMinimum().z);
        const Vector3 size = bounds.getMaximum() - low;
        shape.width = std::max(size.x, 0.1f);
        shape.height = std::max(size.y, 0.1f);
        shape.depth = std::max(size.z, 0.1f);
        shape.position = low + Vector3(size.x, shape.height, size.z) * 0.5f;
    }

    return shape;
}

bool PhysicsSystem::needsSoftBodyLoad3D(Entity entity, const SoftBody3DComponent& softBody){
    if (softBody.needReloadSoftBody){
        return true;
    }
    resolveWorldPose(scene, entity);
    return entityWorldScale(scene, entity) != softBody.loadedScale || getMeshSignature(scene, entity) != softBody.loadedSignature;
}

bool PhysicsSystem::loadSoftBody3D(Entity entity){
    // the body needs the locks the step holds
    if (steppingWorld3D || insideCallback3D){
        Log::error("Cannot load a 3D soft body during a physics step or callback, retrying next update");
        return false;
    }

    resolveWorldPose(scene, entity);

    SoftBody3DComponent& softBody = scene->getComponent<SoftBody3DComponent>(entity);
    destroySoftBody3D(entity, softBody);

    MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!mesh || !transform || !MeshSystem::hasGeometry(*mesh)){
        logRetry(softBody.loggedWait, entity, "3D soft body is waiting for its mesh");
        return false;
    }
    // a zero scale has no inverse to bind the vertices with
    if (std::fabs(transform->modelMatrix.determinant()) < 1e-12f){
        logRetry(softBody.loggedWait, entity, "3D soft body is waiting for a scale that is not zero");
        softBody.needReloadSoftBody = true;
        return false;
    }
    softBody.loggedWait = false;

    // one that fails is tried again when its mesh or scale changes
    softBody.needReloadSoftBody = false;
    softBody.windPhase = 0.0f;
    softBody.loadedScale = transform->worldScale;
    softBody.loadedSignature = getMeshSignature(scene, entity);

    SoftBodyMesh data;
    if (!buildSoftBodyMesh(*mesh, data)){
        Log::error("Cannot create 3D soft body without triangles for entity: %u", entity);
        return false;
    }

    const size_t numVertices = data.vertices.size();
    std::vector<bool> pinned(numVertices, false);
    size_t numPinned = 0;
    for (uint32_t vertex : softBody.pinnedVertices){
        if (vertex < numVertices && !pinned[vertex]){
            pinned[vertex] = true;
            numPinned++;
        }
    }

    const ModelSkinBinding* skin = findSkinBinding(scene, entity);
    // a backstop only pushes out, it does not hold
    const bool held = numPinned > 0 || softBody.maxDistance > 0.0f;
    const bool following = skin || held || softBody.backstopDistance > 0.0f;

    const bool loose = !held && (skin || (softBody.pressure <= 0.0f && softBody.bendStiffness <= 0.0f && softBodyClosed(data.faces)));
    if (loose && !softBody.loggedLoose){
        if (skin){
            Log::warn("3D soft body of entity %u has no pins or max distance, nothing holds it to its skin", entity);
        }else{
            Log::warn("3D soft body of entity %u is a closed mesh without pressure, it folds up like an empty bag", entity);
        }
    }
    softBody.loggedLoose = loose;

    // world space without the translation
    const Vector3 origin = transform->worldPosition;
    const Matrix4 toBody = Matrix4::translateMatrix(-origin) * transform->modelMatrix;

    JPH::Ref<JPH::SoftBodySharedSettings> shared = new JPH::SoftBodySharedSettings();
    const float invMass = (float)(numVertices - numPinned) / std::max(softBody.mass, 0.001f);
    shared->mVertices.resize(numVertices);
    for (size_t i = 0; i < numVertices; i++){
        const Vector3 vertex = toBody * data.vertices[i];
        shared->mVertices[i].mPosition = JPH::Float3(vertex.x, vertex.y, vertex.z);
        shared->mVertices[i].mInvMass = pinned[i] ? 0.0f : invMass;
    }
    // a mirrored entity turns its faces inside out for pressure
    const bool mirrored = transform->modelMatrix.determinant() < 0.0f;
    for (size_t f = 0; f + 2 < data.faces.size(); f += 3){
        shared->AddFace(JPH::SoftBodySharedSettings::Face(data.faces[f], data.faces[f + (mirrored ? 2 : 1)], data.faces[f + (mirrored ? 1 : 2)]));
    }

    // the same stretch at any mass and detail
    const float subStep = Engine::getUpdateTime() / std::max(softBody.iterations, 1u);
    auto compliance = [&](float stiffness){
        if (stiffness >= 1.0f){
            return 0.0f;
        }
        if (stiffness <= 0.0f){
            return FLT_MAX;
        }
        return subStep * subStep * (1.0f / stiffness - 1.0f) * 2.0f * invMass;
    };

    JPH::SoftBodySharedSettings::VertexAttributes attributes;
    attributes.mCompliance = compliance(softBody.stiffness);
    attributes.mShearCompliance = attributes.mCompliance;
    attributes.mBendCompliance = compliance(softBody.bendStiffness);
    if (softBody.tethers && numPinned > 0){
        attributes.mLRAType = JPH::SoftBodySharedSettings::ELRAType::GeodesicDistance;
    }
    shared->CreateConstraints(&attributes, 1, softBody.bendStiffness > 0.0f ? JPH::SoftBodySharedSettings::EBendType::Distance : JPH::SoftBodySharedSettings::EBendType::None);

    // pins and skinned vertices follow their joints
    softBody.joints.clear();
    if (following){
        std::vector<Matrix4> inverseBinds;
        if (skin){
            softBody.joints = skin->joints;
            inverseBinds = skin->inverseBindMatrices;
        }else{
            softBody.joints.push_back(entity);
            inverseBinds.push_back(Matrix4());
        }
        softBody.joints.resize(std::min(softBody.joints.size(), inverseBinds.size()));
        // a skin without joints follows the entity
        if (softBody.joints.empty()){
            softBody.joints.push_back(entity);
            inverseBinds.assign(1, Matrix4());
        }

        const Matrix4 fromBody = transform->modelMatrix.inverse() * Matrix4::translateMatrix(origin);
        for (size_t j = 0; j < softBody.joints.size(); j++){
            shared->mInvBindMatrices.push_back(JPH::SoftBodySharedSettings::InvBind((JPH::uint32)j, toJoltMatrix(inverseBinds[j] * fromBody)));
        }

        for (uint32_t i = 0; i < numVertices; i++){
            JPH::SoftBodySharedSettings::Skinned skinned;
            skinned.mVertex = i;
            skinned.mMaxDistance = pinned[i] ? 0.0f : (softBody.maxDistance > 0.0f ? softBody.maxDistance : FLT_MAX);
            if (softBody.backstopDistance > 0.0f){
                skinned.mBackStopDistance = softBody.backstopDistance;
            }

            int weights = 0;
            const uint32_t first = data.firstVertex[i];
            for (size_t r = 0; skin && r < data.ranges.size(); r++){
                const SoftBody3DRange& range = data.ranges[r];
                if (first < range.first || first >= range.first + range.count || !data.boneIds[r].used || !data.boneWeights[r].used){
                    continue;
                }
                Buffer* ids = softBodyBuffer(*mesh, data.boneIds[r].buffer);
                Buffer* values = softBodyBuffer(*mesh, data.boneWeights[r].buffer);
                for (unsigned int e = 0; e < JPH::SoftBodySharedSettings::Skinned::cMaxSkinWeights; e++){
                    const float weight = softBodyElement(values, data.boneWeights[r].attribute, first - range.first, e);
                    const int joint = (int)softBodyElement(ids, data.boneIds[r].attribute, first - range.first, e);
                    if (weight > 0.0f && joint >= 0 && joint < (int)softBody.joints.size()){
                        skinned.mWeights[weights++] = JPH::SoftBodySharedSettings::SkinWeight(joint, weight);
                    }
                }
            }
            if (weights == 0){
                skinned.mWeights[0] = JPH::SoftBodySharedSettings::SkinWeight(0, 1.0f);
            }
            skinned.NormalizeWeights();
            shared->mSkinnedConstraints.push_back(skinned);
        }
        shared->CalculateSkinnedConstraintNormals();
    }
    shared->Optimize();

    JPH::SoftBodyCreationSettings settings(shared, JPH::RVec3(origin.x, origin.y, origin.z), JPH::Quat::sIdentity(), getObjectLayer3D(softBody.categoryBits, softBody.maskBits));
    settings.mUserData = entity;
    settings.mNumIterations = std::max(softBody.iterations, 1u);
    settings.mLinearDamping = std::max(softBody.damping, 0.0f);
    settings.mFriction = std::max(softBody.friction, 0.0f);
    settings.mRestitution = softBody.restitution;
    settings.mPressure = softBody.pressure;
    settings.mGravityFactor = softBody.gravityFactor;
    settings.mVertexRadius = std::max(softBody.vertexRadius, 0.0f);
    // cloth is hit from both sides
    settings.mFacesDoubleSided = softBody.pressure <= 0.0f;

    JPH::BodyInterface& body_interface = getBodyInterface3D();
    JPH::Body* jbody = body_interface.CreateSoftBody(settings);
    if (!jbody){
        Log::error("Cannot create 3D soft body for entity %u: MAX_BODIES_3D reached", entity);
        return false;
    }
    softBody.body = jbody->GetID();
    body_interface.AddBody(softBody.body, JPH::EActivation::Activate);

    // models share their file's buffers, so write to copies
    bool reload = false;
    auto prepare = [&](const SoftBody3DAttribute& attribute){
        if (!attribute.used){
            return;
        }
        if (attribute.buffer == -1){
            if (softBody.restBuffer.empty()){
                softBody.restBuffer.assign(mesh->buffer.getData(), mesh->buffer.getData() + mesh->buffer.getSize());
            }
            if (mesh->buffer.getUsage() == BufferUsage::IMMUTABLE){
                mesh->buffer.setUsage(BufferUsage::STREAM);
                reload = true;
            }
            return;
        }
        for (const SoftBody3DBufferCopy& copy : softBody.bufferCopies){
            if (copy.buffer == attribute.buffer){
                return;
            }
        }
        ExternalBuffer& buffer = mesh->eBuffers[attribute.buffer];
        SoftBody3DBufferCopy copy;
        copy.buffer = attribute.buffer;
        copy.original = buffer.getData();
        copy.usage = buffer.getUsage();
        copy.data = std::make_shared<std::vector<unsigned char>>(buffer.getData(), buffer.getData() + buffer.getSize());
        buffer.setData(copy.data->data(), copy.data->size());
        buffer.setUsage(BufferUsage::STREAM);
        softBody.bufferCopies.push_back(copy);
        reload = true;
    };
    for (const SoftBody3DRange& range : data.ranges){
        prepare(range.position);
        prepare(range.normal);
        prepare(range.tangent);
    }
    if (reload){
        mesh->needReload = true;
    }
    // a skinned mesh drawn by the soft body
    transform->needUpdate = true;

    softBody.ranges = data.ranges;
    softBody.vertexMap = data.vertexMap;
    softBody.faces = data.faces;
    softBody.restNormals = data.normals;
    softBody.restTangents = data.tangents;
    softBodyNormals(data.vertices, data.faces, softBody.restFaceNormals);
    softBody.positions.resize(numVertices);
    for (size_t i = 0; i < numVertices; i++){
        softBody.positions[i] = transform->modelMatrix * data.vertices[i];
    }
    softBody.previousPositions = softBody.positions;
    softBody.jointMatrices.clear();
    softBody.loadedTransform = transform->modelMatrix;
    softBody.hardSkin = following;
    softBody.loadedCategoryBits = softBody.categoryBits;
    softBody.loadedMaskBits = softBody.maskBits;
    // its buffers moved
    softBody.loadedSignature = getMeshSignature(scene, entity);

    return true;
}

void PhysicsSystem::destroySoftBody3D(Entity entity, SoftBody3DComponent& softBody){
    if (!softBody.body.IsInvalid()){
        if (steppingWorld3D || insideCallback3D){
            pendingBodyDestroy3D.push_back(softBody.body);
        }else{
            JPH::BodyInterface& body_interface = getBodyInterface3D();
            body_interface.RemoveBody(softBody.body);
            body_interface.DestroyBody(softBody.body);
        }
        softBody.body = JPH::BodyID();
    }

    if (MeshComponent* mesh = scene->findComponent<MeshComponent>(entity)){
        // a mesh built again while running keeps its new vertices
        const bool restore = paused || getMeshSignature(scene, entity) == softBody.loadedSignature;
        bool reload = false;
        for (const SoftBody3DBufferCopy& copy : softBody.bufferCopies){
            if (copy.buffer < (int)mesh->numExternalBuffers && mesh->eBuffers[copy.buffer].getData() == copy.data->data()){
                mesh->eBuffers[copy.buffer].setData(copy.original, copy.data->size());
                mesh->eBuffers[copy.buffer].setUsage(copy.usage);
                reload = true;
            }
        }
        if (restore && !softBody.restBuffer.empty() && mesh->buffer.getSize() == softBody.restBuffer.size()){
            std::memcpy(mesh->buffer.getData(), softBody.restBuffer.data(), softBody.restBuffer.size());
            mesh->needUpdateBuffer = true;
        }
        if (!softBody.ranges.empty()){
            mesh->aabb = mesh->verticesAABB;
            mesh->needUpdateAABB = true;
        }
        if (reload){
            mesh->needReload = true;
        }
        if (Transform* transform = scene->findComponent<Transform>(entity)){
            transform->needUpdate = true;
        }
    }

    softBody.ranges.clear();
    softBody.vertexMap.clear();
    softBody.faces.clear();
    softBody.restNormals.clear();
    softBody.restTangents.clear();
    softBody.restFaceNormals.clear();
    softBody.bufferCopies.clear();
    softBody.restBuffer.clear();
    softBody.joints.clear();
    softBody.jointMatrices.clear();
    softBody.previousPositions.clear();
    softBody.positions.clear();
    softBody.written = false;
}

bool PhysicsSystem::getSoftBody3DVertices(Scene* scene, Entity entity, std::vector<Vector3>& positions, std::vector<Vector3>* normals){
    positions.clear();
    MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
    SoftBody3DComponent* softBody = scene->findComponent<SoftBody3DComponent>(entity);
    if (softBody && !softBody->positions.empty()){
        positions = softBody->positions;
        if (normals){
            softBodyNormals(positions, softBody->faces, *normals);
        }
        return true;
    }

    SoftBodyMesh data;
    if (!mesh || !buildSoftBodyMesh(*mesh, data) || !softBodyWorldVertices(scene, entity, data, positions)){
        return false;
    }
    if (normals){
        softBodyNormals(positions, data.faces, *normals);
    }

    return true;
}

float PhysicsSystem::getSoftBody3DBallPressure(Scene* scene, Entity entity, float mass){
    MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
    Transform* transform = scene->findComponent<Transform>(entity);
    SoftBodyMesh data;
    // cloth on a skin follows it instead
    if (!mesh || !transform || findSkinBinding(scene, entity) || !buildSoftBodyMesh(*mesh, data) || !softBodyClosed(data.faces)){
        return 0.0f;
    }
    resolveWorldPose(scene, entity);

    float volume = 0.0f;
    for (size_t f = 0; f + 2 < data.faces.size(); f += 3){
        const Vector3& a = data.vertices[data.faces[f]];
        volume += a.dotProduct(data.vertices[data.faces[f + 1]].crossProduct(data.vertices[data.faces[f + 2]]));
    }
    volume *= std::fabs(transform->modelMatrix.determinant()) / 6.0f;
    // an inside out mesh holds no air
    if (volume <= 0.0f){
        return 0.0f;
    }

    // as a ball of that volume, it stretches the same at any size
    const float radius = std::cbrt(volume * 0.75f / JPH::JPH_PI);

    return 100.0f * mass * radius * radius;
}

void PhysicsSystem::setObjectLayer3D(JPH::BodyID id, JPH::ObjectLayer layer){
    JPH::AABox bounds;
    {
        JPH::BodyLockRead lock(getBodyLockInterface3D(), id);
        if (!lock.Succeeded() || lock.GetBody().GetObjectLayer() == layer){
            return;
        }
        bounds = lock.GetBody().GetWorldSpaceBounds();
    }
    getBodyInterface3D().SetObjectLayer(id, layer);
    // bodies resting on it are a speculative distance away
    bounds.ExpandBy(JPH::Vec3::sReplicate(world3D.GetPhysicsSettings().mSpeculativeContactDistance));
    // toggled while paused, once
    if (std::find(pendingWake3D.begin(), pendingWake3D.end(), bounds) == pendingWake3D.end()){
        pendingWake3D.push_back(bounds);
    }
}

// Jolt leaves asleep what loses its ground, an active body keeps it awake
void PhysicsSystem::wakeRestingOn3D(JPH::BodyID id){
    const JPH::Body* body = getBodyLockInterface3D().TryGetBody(id);
    if (!body || body->IsActive() || body->IsSensor()){
        return;
    }
    JPH::AABox bounds = body->GetWorldSpaceBounds();
    bounds.ExpandBy(JPH::Vec3::sReplicate(world3D.GetPhysicsSettings().mSpeculativeContactDistance));
    pendingWake3D.push_back(bounds);
}

void PhysicsSystem::applyBody3DFilter(Body3DComponent& body){
    // the broad phase is locked by the step, the next one applies it
    if (body.body.IsInvalid() || steppingWorld3D || insideCallback3D){
        return;
    }
    setObjectLayer3D(body.body, getObjectLayer3D(body.categoryBits, body.maskBits));
    body.loadedCategoryBits = body.categoryBits;
    body.loadedMaskBits = body.maskBits;
}

void PhysicsSystem::applyCharacter3DFilter(Character3DComponent& character, bool refresh){
    // the broad phase is locked by the step, the next one applies it
    if (!character.character || steppingWorld3D || insideCallback3D){
        return;
    }
    if (character.categoryBits == character.loadedCategoryBits && character.maskBits == character.loadedMaskBits){
        return;
    }
    JPH::CharacterVirtual* jcharacter = character.character;
    if (!jcharacter->GetInnerBodyID().IsInvalid()){
        setObjectLayer3D(jcharacter->GetInnerBodyID(), getObjectLayer3D(character.categoryBits, character.maskBits));
    }
    character.loadedCategoryBits = character.categoryBits;
    character.loadedMaskBits = character.maskBits;

    // its ground may be left out
    if (refresh){
        refreshCharacter3DContacts(jcharacter);
    }
}

void PhysicsSystem::applySoftBody3DFilter(SoftBody3DComponent& softBody){
    // the broad phase is locked by the step, the next one applies it
    if (softBody.body.IsInvalid() || steppingWorld3D || insideCallback3D){
        return;
    }
    setObjectLayer3D(softBody.body, getObjectLayer3D(softBody.categoryBits, softBody.maskBits));
    softBody.loadedCategoryBits = softBody.categoryBits;
    softBody.loadedMaskBits = softBody.maskBits;
}

void PhysicsSystem::applyRagdoll3DFilter(Ragdoll3DComponent& ragdoll){
    if (!ragdoll.ragdoll || steppingWorld3D || insideCallback3D){
        return;
    }
    for (const JPH::BodyID& id : ragdoll.ragdoll->GetBodyIDs()){
        setObjectLayer3D(id, getObjectLayer3D(ragdoll.categoryBits, ragdoll.maskBits));
    }
    ragdoll.loadedCategoryBits = ragdoll.categoryBits;
    ragdoll.loadedMaskBits = ragdoll.maskBits;
}

void PhysicsSystem::updateSoftBody3D(Entity entity, SoftBody3DComponent& softBody, float stepTime){
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!transform){
        return;
    }
    for (Entity joint : softBody.joints){
        resolveWorldPose(scene, joint);
    }

    softBody.previousPositions = softBody.positions;

    // its pressure and surface follow the component at once
    bool wake = false;
    bool jumped = false;
    JPH::Vec3 jump = JPH::Vec3::sZero();
    {
        JPH::BodyLockWrite lock(getBodyLockInterface3D(), softBody.body);
        if (!lock.Succeeded()){
            return;
        }
        JPH::Body& body = lock.GetBody();
        JPH::SoftBodyMotionProperties* motion = static_cast<JPH::SoftBodyMotionProperties*>(body.GetMotionProperties());
        motion->SetPressure(softBody.pressure);
        motion->SetLinearDamping(std::max(softBody.damping, 0.0f));
        motion->SetGravityFactor(softBody.gravityFactor);
        motion->SetVertexRadius(std::max(softBody.vertexRadius, 0.0f));
        motion->SetFacesDoubleSided(softBody.pressure <= 0.0f);
        body.SetFriction(std::max(softBody.friction, 0.0f));
        body.SetRestitution(softBody.restitution);

        const JPH::RMat44 center = body.GetCenterOfMassTransform();
        if (!softBody.joints.empty()){
            std::vector<JPH::Mat44> joints(softBody.joints.size());
            wake = softBody.jointMatrices.size() != softBody.joints.size();
            softBody.jointMatrices.resize(softBody.joints.size());
            const JPH::RMat44 toCenter = center.InversedRotationTranslation();
            for (size_t j = 0; j < softBody.joints.size(); j++){
                Transform* joint = scene->findComponent<Transform>(softBody.joints[j]);
                const Matrix4 matrix = joint ? joint->modelMatrix : softBody.jointMatrices[j];
                wake = wake || matrix != softBody.jointMatrices[j];
                softBody.jointMatrices[j] = matrix;
                joints[j] = toCenter * toJoltMatrix(matrix);
            }
            motion->SkinVertices(center, joints.data(), (JPH::uint)joints.size(), softBody.hardSkin, *temp_allocator);
        }else if (transform->modelMatrix != softBody.loadedTransform){
            // a free one moved by its transform jumps with it
            // the body goes along, for its bounds in the broad phase
            const Matrix4 moved = transform->modelMatrix * softBody.loadedTransform.inverse();
            const JPH::Mat44 move = toJoltMatrix(moved);
            const JPH::RVec3 newCenter = move * center.GetTranslation();
            JPH::RMat44 movedCenter = center;
            movedCenter.SetTranslation(newCenter);
            const JPH::RMat44 toCenter = movedCenter.InversedRotationTranslation();
            for (JPH::SoftBodyVertex& vertex : motion->GetVertices()){
                vertex.mPosition = toCenter * (move * (center * vertex.mPosition));
            }
            jump = newCenter - center.GetTranslation();
            jumped = true;
            for (Vector3& previous : softBody.previousPositions){
                previous = moved * previous;
            }
            wake = true;
        }
    }
    if (jumped){
        JPH::BodyInterface& body_interface = getBodyInterface3D();
        body_interface.SetPosition(softBody.body, body_interface.GetPosition(softBody.body) + jump, JPH::EActivation::Activate);
    }
    if (wake){
        getBodyInterface3D().ActivateBody(softBody.body);
    }
    applyWind3D(entity, softBody, stepTime);

    softBody.loadedTransform = transform->modelMatrix;
}

// presses on each face by how fast the air goes through it
void PhysicsSystem::applyWind3D(Entity entity, SoftBody3DComponent& softBody, float stepTime){
    if (softBody.windFactor == 0.0f && softBody.windVelocity == Vector3::ZERO){
        return;
    }

    JPH::BodyInterface& body_interface = getBodyInterface3D();
    const JPH::RMat44 center = body_interface.GetCenterOfMassTransform(softBody.body);
    const float x = (float)center.GetTranslation().GetX();
    const float z = (float)center.GetTranslation().GetZ();

    // the gusts of effects/wind.glsl, so cloth and plants feel the same ones
    const Vector4 velocity = scene->getShaderParameter("Wind", "velocity");
    const float level = std::max(std::sqrt(velocity.x * velocity.x + velocity.z * velocity.z), 0.001f);
    const float along = (x * velocity.x + z * velocity.z) / level - scene->getShaderParameter("Wind", "travel").x;
    const float across = (z * velocity.x - x * velocity.z) / level;
    const float gust = 0.5f + 0.28f * std::sin(along * 0.21f + 1.3f * std::sin(across * 0.13f)) + 0.22f * std::sin(along * 0.57f + across * 0.31f + 2.0f);

    const JPH::Vec3 wind = JPH::Vec3(velocity.x, velocity.y, velocity.z) * (softBody.windFactor * (0.6f + 0.8f * gust)) + toJoltVector(softBody.windVelocity);
    const float speed = wind.Length();
    // it rests only in still air
    if (speed > 0.05f){
        body_interface.ActivateBody(softBody.body);
    }else if (!body_interface.IsActive(softBody.body)){
        return;
    }

    const float airDensity = 1.2f;
    const float skinFriction = 0.06f;
    const float eddies = 2.2f; // radians per meter
    softBody.windPhase = std::fmod(softBody.windPhase + eddies * speed * stepTime, 2.0f * JPH::JPH_PI);
    // neighbours flutter apart
    const float start = (float)(entity % 64) * 2.4f - softBody.windPhase;
    const JPH::Vec3 downwind = wind.NormalizedOr(JPH::Vec3::sZero());
    const JPH::Vec3 crosswind = downwind.Cross(JPH::Vec3::sAxisY());
    const float swirling = speed * std::max(softBody.windTurbulence, 0.0f);

    JPH::BodyLockWrite lock(getBodyLockInterface3D(), softBody.body);
    if (!lock.Succeeded()){
        return;
    }
    JPH::SoftBodyMotionProperties* motion = static_cast<JPH::SoftBodyMotionProperties*>(lock.GetBody().GetMotionProperties());
    for (const JPH::SoftBodyMotionProperties::Face& face : motion->GetFaces()){
        JPH::SoftBodyVertex* corners[3] = {&motion->GetVertex(face.mVertex[0]), &motion->GetVertex(face.mVertex[1]), &motion->GetVertex(face.mVertex[2])};
        const JPH::Vec3 a = corners[0]->mPosition;
        const JPH::Vec3 b = corners[1]->mPosition;
        const JPH::Vec3 c = corners[2]->mPosition;
        JPH::Vec3 normal = (b - a).Cross(c - a);
        const float doubleArea = normal.Length();
        if (doubleArea <= 0.0f){
            continue;
        }
        normal /= doubleArea;

        const JPH::Vec3 place = center.Multiply3x3((a + b + c) / 3.0f);
        const float phase = start + eddies * place.Dot(downwind);
        const float swirl = std::sin(phase + 1.3f * place.GetY());
        const float swing = std::sin(2.0f * phase - 1.9f * place.GetY() + 0.8f);
        const JPH::Vec3 eddy = (downwind * (0.5f * swirl) + crosswind * swing + JPH::Vec3(0.0f, 0.4f * swirl, 0.0f)) * swirling;

        const JPH::Vec3 air = center.Multiply3x3Transposed(wind + eddy) - (corners[0]->mVelocity + corners[1]->mVelocity + corners[2]->mVelocity) / 3.0f;
        const float through = air.Dot(normal);
        const float scale = 0.5f * airDensity * doubleArea / 6.0f * stepTime; // a third of the area
        const float press = scale * std::abs(through);
        const float rub = scale * skinFriction * air.Length();
        const JPH::Vec3 push = normal * (through * press) + (air - normal * through) * rub;
        for (JPH::SoftBodyVertex* corner : corners){
            // as at the end of the step, so light cloth does not outrun the air
            corner->mVelocity += push * (corner->mInvMass / (1.0f + (press + rub) * corner->mInvMass));
        }
    }
}

void PhysicsSystem::readSoftBody3D(SoftBody3DComponent& softBody){
    JPH::BodyLockRead lock(getBodyLockInterface3D(), softBody.body);
    if (!lock.Succeeded()){
        return;
    }

    const JPH::Body& body = lock.GetBody();
    const JPH::SoftBodyMotionProperties* motion = static_cast<const JPH::SoftBodyMotionProperties*>(body.GetMotionProperties());
    const JPH::RMat44 center = body.GetCenterOfMassTransform();
    const JPH::Array<JPH::SoftBodyVertex>& vertices = motion->GetVertices();
    softBody.positions.resize(vertices.size());
    for (size_t i = 0; i < vertices.size(); i++){
        const JPH::RVec3 position = center * vertices[i].mPosition;
        softBody.positions[i] = Vector3(position.GetX(), position.GetY(), position.GetZ());
    }
}

// draws vertices alpha of the way from their previous pose
void PhysicsSystem::updateSoftBody3DMesh(Entity entity, SoftBody3DComponent& softBody, float alpha){
    MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
    Transform* transform = scene->findComponent<Transform>(entity);
    // before its first step it has only the bind pose
    if (!mesh || !transform || softBody.hardSkin || softBody.positions.empty() || softBody.positions.size() != softBody.previousPositions.size()){
        return;
    }

    // a reloaded model, or a buffer still on the GPU as immutable
    for (const SoftBody3DBufferCopy& copy : softBody.bufferCopies){
        if (copy.buffer >= (int)mesh->numExternalBuffers || mesh->eBuffers[copy.buffer].getData() != copy.data->data()){
            softBody.needReloadSoftBody = true;
            return;
        }
    }
    // a mesh built again, as a resized plane, waits for the reload
    if (getMeshSignature(scene, entity) != softBody.loadedSignature){
        softBody.needReloadSoftBody = true;
        return;
    }
    for (const SoftBody3DRange& range : softBody.ranges){
        for (const SoftBody3DAttribute* attribute : {&range.position, &range.normal, &range.tangent}){
            Buffer* buffer = attribute->used ? softBodyBuffer(*mesh, attribute->buffer) : NULL;
            if (buffer && buffer->getRender()->isCreated() && buffer->getRender()->getCreatedUsage() == BufferUsage::IMMUTABLE){
                return;
            }
        }
    }

    // a zero scale waits for the reload too
    resolveWorldPose(scene, entity);
    if (std::fabs(transform->modelMatrix.determinant()) < 1e-12f){
        return;
    }
    const Matrix4 toLocal = transform->modelMatrix.inverse();
    std::vector<Vector3> positions(softBody.positions.size());
    AABB aabb;
    aabb.setNull();
    for (size_t i = 0; i < positions.size(); i++){
        positions[i] = toLocal * softBody.previousPositions[i].lerp(softBody.positions[i], alpha);
        aabb.merge(positions[i]);
    }
    // one blown up by too much pressure stays out of the mesh
    if (!aabb.isFinite()){
        return;
    }

    // normals and tangents turn with the surface
    std::vector<Vector3> normals;
    softBodyNormals(positions, softBody.faces, normals);
    std::vector<Quaternion> turns(normals.size());
    for (size_t i = 0; i < normals.size() && i < softBody.restFaceNormals.size(); i++){
        turns[i] = rotationBetween(softBody.restFaceNormals[i], normals[i]);
    }

    for (const SoftBody3DRange& range : softBody.ranges){
        Buffer* positionBuffer = softBodyBuffer(*mesh, range.position.buffer);
        Buffer* normalBuffer = range.normal.used ? softBodyBuffer(*mesh, range.normal.buffer) : NULL;
        Buffer* tangentBuffer = range.tangent.used ? softBodyBuffer(*mesh, range.tangent.buffer) : NULL;
        Attribute positionAttribute = range.position.attribute;
        Attribute normalAttribute = range.normal.attribute;
        Attribute tangentAttribute = range.tangent.attribute;
        for (uint32_t v = 0; v < range.count; v++){
            const uint32_t vertex = range.first + v;
            const uint32_t welded = softBody.vertexMap[vertex];
            positionBuffer->setVector3(v, &positionAttribute, positions[welded]);
            if (normalBuffer){
                normalBuffer->setVector3(v, &normalAttribute, turns[welded] * softBody.restNormals[vertex]);
            }
            if (tangentBuffer){
                const Vector4& tangent = softBody.restTangents[vertex];
                const Vector3 direction = turns[welded] * Vector3(tangent.x, tangent.y, tangent.z);
                tangentBuffer->setVector4(v, &tangentAttribute, Vector4(direction.x, direction.y, direction.z, tangent.w));
            }
        }
    }

    mesh->aabb = aabb;
    mesh->needUpdateAABB = true;
    mesh->needUpdateBuffer = true;
    // from now on the skin leaves the mesh to the soft body
    if (!softBody.written){
        softBody.written = true;
        transform->needUpdate = true;
    }
}

bool PhysicsSystem::loadRagdoll3D(Entity entity){
    // its bodies need the locks the step holds
    if (steppingWorld3D || insideCallback3D){
        Log::error("Cannot load a 3D ragdoll during a physics step or callback, retrying next update");
        return false;
    }

    resolveWorldPose(scene, entity);

    Ragdoll3DComponent& ragdoll = scene->getComponent<Ragdoll3DComponent>(entity);
    destroyRagdoll3D(ragdoll);

    ModelComponent* model = scene->findComponent<ModelComponent>(entity);
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!model || !transform || model->bonesNameMapping.empty()){
        logRetry(ragdoll.loggedWait, entity, "3D ragdoll is waiting for the bones of its model");
        ragdoll.needReloadRagdoll = true;
        return false;
    }
    ragdoll.loggedWait = false;

    // one that fails is tried again when a setting or its scale changes
    ragdoll.needReloadRagdoll = false;
    ragdoll.needUpdateMode = false;
    ragdoll.loadedScale = transform->worldScale;
    // a zero scale leaves the parts no size, tried again at another
    if (std::fabs(transform->modelMatrix.determinant()) < 1e-12f){
        return false;
    }

    std::vector<int> order;
    for (size_t p = 0; p < ragdoll.parts.size(); p++){
        Ragdoll3DPart& part = ragdoll.parts[p];
        auto bone = model->bonesNameMapping.find(part.bone);
        if (bone == model->bonesNameMapping.end() || !scene->findComponent<Transform>(bone->second)){
            Log::warn("3D ragdoll of entity %u has no bone named '%s'", entity, part.bone.c_str());
            continue;
        }
        bool repeated = false;
        for (int other : order){
            repeated = repeated || ragdoll.parts[other].entity == bone->second;
        }
        if (repeated){
            Log::warn("3D ragdoll of entity %u has more than one part on bone '%s'", entity, part.bone.c_str());
            continue;
        }
        part.entity = bone->second;
        part.synced = false;
        resolveWorldPose(scene, part.entity);
        order.push_back((int)p);
    }
    if (order.empty()){
        Log::error("Cannot create 3D ragdoll without parts for entity: %u", entity);
        return false;
    }

    // parents first, as Jolt needs them
    std::vector<int> depths(ragdoll.parts.size(), 0);
    for (int p : order){
        depths[p] = boneDepth(scene, entity, ragdoll.parts[p].entity);
    }
    std::stable_sort(order.begin(), order.end(), [&](int a, int b){ return depths[a] < depths[b]; });

    for (size_t i = 0; i < order.size(); i++){
        Ragdoll3DPart& part = ragdoll.parts[order[i]];
        Transform* boneTransform = scene->findComponent<Transform>(part.entity);
        Entity current = boneTransform ? boneTransform->parent : NULL_ENTITY;
        for (int hops = 0; current != NULL_ENTITY && current != entity && part.parent < 0 && hops < 64; hops++){
            for (size_t j = 0; j < i; j++){
                if (ragdoll.parts[order[j]].entity == current){
                    part.parent = order[j];
                }
            }
            Transform* currentTransform = scene->findComponent<Transform>(current);
            current = currentTransform ? currentTransform->parent : NULL_ENTITY;
        }
    }

    // shapes in the model's units
    const float scale = maxScaleXYZ(absScale(transform->worldScale));
    std::vector<JPH::ShapeRefC> shapes(ragdoll.parts.size());
    float volume = 0.0f;
    for (int p : order){
        const Ragdoll3DPart& part = ragdoll.parts[p];
        JPH::ShapeSettings::ShapeResult result;
        if (part.shape == Ragdoll3DShape::BOX){
            // a flat box still needs a volume for its mass
            const JPH::Vec3 halfSize = JPH::Vec3::sMax((toJoltVector(part.size) * (0.5f * scale)).Abs(), JPH::Vec3::sReplicate(0.001f));
            result = JPH::BoxShapeSettings(halfSize, std::min(JPH::cDefaultConvexRadius, 0.5f * halfSize.ReduceMin())).Create();
        }else if (part.shape == Ragdoll3DShape::SPHERE || part.halfHeight <= 0.0f){
            result = JPH::SphereShapeSettings(std::max(part.radius * scale, 0.001f)).Create();
        }else{
            result = JPH::CapsuleShapeSettings(part.halfHeight * scale, std::max(part.radius * scale, 0.001f)).Create();
        }
        if (result.IsValid()){
            result = JPH::RotatedTranslatedShapeSettings(toJoltVector(part.position * scale), toJoltQuat(part.rotation), result.Get()).Create();
        }
        if (!result.IsValid()){
            Log::error("Cannot create the shape of 3D ragdoll part '%s': %s", part.bone.c_str(), result.GetError().c_str());
            return false;
        }
        shapes[p] = result.Get();
        volume += shapes[p]->GetVolume();
    }

    // one piece: parts with none above them hang from the heaviest
    auto root = order.begin();
    for (auto p = order.begin(); p != order.end(); ++p){
        if (ragdoll.parts[*p].parent < 0 && shapes[*p]->GetVolume() > shapes[*root]->GetVolume()){
            root = p;
        }
    }
    std::rotate(order.begin(), root, root + 1);
    for (size_t i = 0; i < order.size(); i++){
        Ragdoll3DPart& part = ragdoll.parts[order[i]];
        part.body = (int)i;
        if (i > 0 && part.parent < 0){
            part.parent = order[0];
        }
    }

    // the bodies, in the rest pose
    JPH::Ref<JPH::RagdollSettings> settings = new JPH::RagdollSettings();
    settings->mSkeleton = new JPH::Skeleton();
    settings->mParts.resize(order.size());
    std::vector<JPH::Mat44> restPose(order.size());
    for (size_t i = 0; i < order.size(); i++){
        const Ragdoll3DPart& part = ragdoll.parts[order[i]];
        settings->mSkeleton->AddJoint(part.bone, part.parent >= 0 ? ragdoll.parts[part.parent].body : -1);

        Vector3 position;
        Vector3 boneScale;
        Quaternion rotation;
        ragdollRestMatrix(scene, entity, part.entity).decompose(position, boneScale, rotation);
        restPose[i] = JPH::Mat44::sRotationTranslation(toJoltQuat(rotation), toJoltVector(position));

        JPH::RagdollSettings::Part& body = settings->mParts[i];
        body.SetShape(shapes[order[i]]);
        body.mPosition = JPH::RVec3(position.x, position.y, position.z);
        body.mRotation = toJoltQuat(rotation);
        body.mMotionType = (ragdoll.mode == Ragdoll3DMode::KINEMATIC || part.kinematic) ? JPH::EMotionType::Kinematic : JPH::EMotionType::Dynamic;
        body.mAllowDynamicOrKinematic = true;
        body.mObjectLayer = getObjectLayer3D(ragdoll.categoryBits, ragdoll.maskBits);
        body.mFriction = std::max(ragdoll.friction, 0.0f);
        body.mRestitution = ragdoll.restitution;
        body.mLinearDamping = std::max(ragdoll.linearDamping, 0.0f);
        body.mAngularDamping = std::max(ragdoll.angularDamping, 0.0f);
        body.mGravityFactor = ragdoll.gravityFactor;
    }

    const float torque = ragdoll.motorMaxTorque > 0.0f ? ragdoll.motorMaxTorque : FLT_MAX;
    const JPH::MotorSettings motor(std::max(ragdoll.motorFrequency, 0.0f), std::max(ragdoll.motorDamping, 0.0f), FLT_MAX, torque);
    for (size_t i = 0; i < order.size(); i++){
        const Ragdoll3DPart& part = ragdoll.parts[order[i]];
        JPH::RagdollSettings::Part& body = settings->mParts[i];
        // the mass shared by volume, no part near weightless
        const float share = volume > 0.0f ? body.GetShape()->GetVolume() / volume : 1.0f / order.size();
        body.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
        body.mMassPropertiesOverride.mMass = std::max(ragdoll.mass, 0.001f) * std::max(share, 0.01f / order.size());
        if (part.parent < 0){
            continue;
        }

        const JPH::Vec3 twist = restPose[i].Multiply3x3(toJoltVector(part.twistAxis).NormalizedOr(JPH::Vec3::sAxisY()));
        JPH::Vec3 plane = restPose[i].Multiply3x3(toJoltVector(part.planeAxis));
        plane = (plane - twist * plane.Dot(twist)).NormalizedOr(twist.GetNormalizedPerpendicular());

        JPH::Ref<JPH::SwingTwistConstraintSettings> joint = new JPH::SwingTwistConstraintSettings();
        joint->mPosition1 = joint->mPosition2 = JPH::RVec3(restPose[i].GetTranslation());
        joint->mTwistAxis1 = joint->mTwistAxis2 = twist;
        joint->mPlaneAxis1 = joint->mPlaneAxis2 = plane;
        joint->mNormalHalfConeAngle = Angle::degToRad(std::clamp(part.normalHalfConeAngle, 0.0f, 179.9f));
        joint->mPlaneHalfConeAngle = Angle::degToRad(std::clamp(part.planeHalfConeAngle, 0.0f, 179.9f));
        joint->mTwistMinAngle = Angle::degToRad(std::clamp(std::min(part.twistMinAngle, part.twistMaxAngle), -179.9f, 179.9f));
        joint->mTwistMaxAngle = Angle::degToRad(std::clamp(std::max(part.twistMinAngle, part.twistMaxAngle), -179.9f, 179.9f));
        joint->mSwingMotorSettings = motor;
        joint->mTwistMotorSettings = motor;
        body.mToParent = joint;
    }

    settings->Stabilize();
    settings->DisableParentChildCollisions(restPose.data());
    settings->CalculateBodyIndexToConstraintIndex();
    settings->CalculateConstraintIndexToBodyIdxPair();

    ensureWorld3D();
    JPH::Ragdoll* instance = settings->CreateRagdoll(nextRagdollGroup3D++, entity, &world3D);
    if (!instance){
        Log::error("Cannot create 3D ragdoll for entity %u: MAX_BODIES_3D reached", entity);
        return false;
    }
    JPH::BodyInterface& body_interface = getBodyInterface3D();
    for (size_t i = 0; i < order.size(); i++){
        body_interface.SetUserData(instance->GetBodyID((int)i), ragdoll.parts[order[i]].entity);
    }
    instance->AddToPhysicsSystem(JPH::EActivation::Activate);
    ragdoll.ragdoll = instance;
    ragdoll.loadedMode = ragdoll.mode;
    ragdolls3D.push_back(instance);

    // the bones from the model down to the parts
    std::set<Entity> chained;
    for (int p : order){
        for (Entity current = ragdoll.parts[p].entity; current != NULL_ENTITY && current != entity && chained.insert(current).second; ){
            ragdoll.chain.push_back(current);
            Transform* currentTransform = scene->findComponent<Transform>(current);
            current = currentTransform ? currentTransform->parent : NULL_ENTITY;
        }
    }
    std::vector<int> chainDepths;
    for (Entity bone : ragdoll.chain){
        chainDepths.push_back(boneDepth(scene, entity, bone));
    }
    std::vector<size_t> sorted(ragdoll.chain.size());
    for (size_t c = 0; c < sorted.size(); c++){
        sorted[c] = c;
    }
    std::stable_sort(sorted.begin(), sorted.end(), [&](size_t a, size_t b){ return chainDepths[a] < chainDepths[b]; });
    std::vector<Entity> chain;
    for (size_t c : sorted){
        chain.push_back(ragdoll.chain[c]);
        int partIndex = -1;
        for (int p : order){
            if (ragdoll.parts[p].entity == ragdoll.chain[c]){
                partIndex = p;
            }
        }
        ragdoll.chainParts.push_back(partIndex);
    }
    ragdoll.chain = chain;

    // from the rest pose to the pose it has now
    RenderSystem* render = scene->getSystem<RenderSystem>().get();
    for (Entity bone : ragdoll.chain){
        if (Transform* boneTransform = scene->findComponent<Transform>(bone)){
            render->updateTransform(*boneTransform, bone);
        }
    }
    std::vector<JPH::Mat44> pose(order.size());
    for (size_t i = 0; i < order.size(); i++){
        Ragdoll3DPart& part = ragdoll.parts[order[i]];
        Transform& boneTransform = scene->getComponent<Transform>(part.entity);
        part.previousPosition = part.currentPosition = part.targetPosition = boneTransform.worldPosition;
        part.previousRotation = part.currentRotation = part.targetRotation = boneTransform.worldRotation;
        part.syncedPosition = boneTransform.position;
        part.syncedRotation = boneTransform.rotation;
        pose[i] = JPH::Mat44::sRotationTranslation(toJoltQuat(part.currentRotation), toJoltVector(part.currentPosition));
    }
    instance->SetPose(JPH::RVec3::sZero(), pose.data());
    ragdoll.loadedCategoryBits = ragdoll.categoryBits;
    ragdoll.loadedMaskBits = ragdoll.maskBits;

    return true;
}

std::vector<Ragdoll3DPart> PhysicsSystem::generateRagdoll3DParts(Scene* scene, Entity entity, float minBoneSize){
    std::vector<Ragdoll3DPart> parts;

    ModelComponent* model = scene->findComponent<ModelComponent>(entity);
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!model || !transform || model->skinBindings.empty()){
        Log::error("Cannot generate 3D ragdoll parts for entity %u without a skinned model", entity);
        return parts;
    }
    resolveWorldPose(scene, entity);
    for (const ModelSkinBinding& binding : model->skinBindings){
        resolveWorldPose(scene, binding.mesh);
        for (Entity joint : binding.joints){
            resolveWorldPose(scene, joint);
        }
    }
    const float scale = maxScaleXYZ(absScale(transform->worldScale));
    if (scale <= 0.0f){
        return parts;
    }

    // each vertex goes to the bone that moves it the most, at rest
    std::map<Entity, std::vector<Vector3>> boneVertices;
    for (const ModelSkinBinding& binding : model->skinBindings){
        MeshComponent* mesh = scene->findComponent<MeshComponent>(binding.mesh);
        Transform* meshTransform = scene->findComponent<Transform>(binding.mesh);
        SoftBodyMesh data;
        if (!mesh || !meshTransform || !buildSoftBodyMesh(*mesh, data)){
            continue;
        }
        for (size_t i = 0; i < data.vertices.size(); i++){
            const uint32_t first = data.firstVertex[i];
            for (size_t r = 0; r < data.ranges.size(); r++){
                const SoftBody3DRange& range = data.ranges[r];
                if (first < range.first || first >= range.first + range.count || !data.boneIds[r].used || !data.boneWeights[r].used){
                    continue;
                }
                Buffer* ids = softBodyBuffer(*mesh, data.boneIds[r].buffer);
                Buffer* weights = softBodyBuffer(*mesh, data.boneWeights[r].buffer);
                float heaviest = 0.0f;
                size_t joint = binding.joints.size();
                for (unsigned int e = 0; e < 4; e++){
                    const float weight = softBodyElement(weights, data.boneWeights[r].attribute, first - range.first, e);
                    if (weight > heaviest){
                        heaviest = weight;
                        joint = (size_t)softBodyElement(ids, data.boneIds[r].attribute, first - range.first, e);
                    }
                }
                if (joint < binding.joints.size() && binding.joints[joint] != NULL_ENTITY){
                    boneVertices[binding.joints[joint]].push_back(meshTransform->modelMatrix * data.vertices[i]);
                }
            }
        }
    }

    std::map<Entity, std::string> boneNames;
    for (auto const& bone : model->bonesNameMapping){
        boneNames[bone.second] = bone.first;
    }

    // the longest spread of its vertices, in the model's units
    auto boneSize = [&](const std::vector<Vector3>& points){
        Vector3 center = Vector3::ZERO;
        for (const Vector3& point : points){
            center += point;
        }
        center = center / (float)points.size();
        Vector3 axes[3];
        principalAxes(points, center, axes);
        float size = 0.0f;
        for (int a = 0; a < 3; a++){
            float minimum = FLT_MAX;
            float maximum = -FLT_MAX;
            for (const Vector3& point : points){
                minimum = std::min(minimum, (point - center).dotProduct(axes[a]));
                maximum = std::max(maximum, (point - center).dotProduct(axes[a]));
            }
            size = std::max(size, maximum - minimum);
        }
        return size / scale;
    };

    // small or empty bones, as fingers, join the nearest parent
    std::vector<Entity> bones;
    std::vector<bool> tooSmall;
    std::vector<int> depths;
    for (auto const& bone : boneNames){
        const std::vector<Vector3>& own = boneVertices[bone.first];
        bones.push_back(bone.first);
        tooSmall.push_back(own.size() < 4 || boneSize(own) < minBoneSize / scale);
        depths.push_back(boneDepth(scene, entity, bone.first));
    }
    std::vector<size_t> deepest(bones.size());
    for (size_t b = 0; b < deepest.size(); b++){
        deepest[b] = b;
    }
    std::stable_sort(deepest.begin(), deepest.end(), [&](size_t a, size_t b){ return depths[a] > depths[b]; });
    for (size_t b : deepest){
        std::vector<Vector3>& points = boneVertices[bones[b]];
        if (!tooSmall[b]){
            continue;
        }
        Transform* boneTransform = scene->findComponent<Transform>(bones[b]);
        Entity parent = boneTransform ? boneTransform->parent : NULL_ENTITY;
        for (int hops = 0; parent != NULL_ENTITY && parent != entity && !boneNames.count(parent) && hops < 64; hops++){
            Transform* parentTransform = scene->findComponent<Transform>(parent);
            parent = parentTransform ? parentTransform->parent : NULL_ENTITY;
        }
        if (parent != NULL_ENTITY && boneNames.count(parent)){
            std::vector<Vector3>& parentPoints = boneVertices[parent];
            parentPoints.insert(parentPoints.end(), points.begin(), points.end());
        }
        points.clear();
    }

    // a capsule along the spread of each bone's vertices
    std::vector<std::pair<int, Ragdoll3DPart>> sorted;
    for (size_t b = 0; b < bones.size(); b++){
        const std::vector<Vector3>& points = boneVertices[bones[b]];
        if (points.size() < 4){
            continue;
        }

        Vector3 bonePosition;
        Vector3 boneScale;
        Quaternion boneRotation;
        ragdollBindMatrix(scene, entity, bones[b]).decompose(bonePosition, boneScale, boneRotation);
        const Quaternion toBone = boneRotation.inverse();

        Vector3 mean = Vector3::ZERO;
        for (const Vector3& point : points){
            mean += point;
        }
        mean = mean / (float)points.size();
        Vector3 axes[3];
        principalAxes(points, mean, axes);
        float extents[3];
        Vector3 center = mean;
        for (int a = 0; a < 3; a++){
            float minimum = FLT_MAX;
            float maximum = -FLT_MAX;
            for (const Vector3& point : points){
                minimum = std::min(minimum, (point - mean).dotProduct(axes[a]));
                maximum = std::max(maximum, (point - mean).dotProduct(axes[a]));
            }
            extents[a] = (maximum - minimum) / scale;
            center += axes[a] * (0.5f * (minimum + maximum));
        }

        Ragdoll3DPart part;
        part.bone = boneNames[bones[b]];
        part.radius = std::max(0.25f * (extents[1] + extents[2]), 0.001f);
        part.halfHeight = std::max(0.5f * extents[0] - part.radius, 0.0f);
        part.shape = part.halfHeight > 0.0f ? Ragdoll3DShape::CAPSULE : Ragdoll3DShape::SPHERE;
        part.size = Vector3(extents[1], extents[0], extents[2]);
        part.position = (toBone * (center - bonePosition)) / scale;
        part.rotation = toBone * rotationBetween(Vector3(0, 1, 0), axes[0]);

        // the joint turns about the line from the bone to its part
        Vector3 twist = center - bonePosition;
        twist = twist.squaredLength() > 1.0e-8f ? twist.normalized() : axes[0];
        Vector3 plane = axes[1] - twist * axes[1].dotProduct(twist);
        plane = plane.squaredLength() > 1.0e-8f ? plane.normalized() : axes[2];
        part.twistAxis = toBone * twist;
        part.planeAxis = toBone * plane;

        sorted.push_back({depths[b], part});
    }
    std::stable_sort(sorted.begin(), sorted.end(), [](const std::pair<int, Ragdoll3DPart>& a, const std::pair<int, Ragdoll3DPart>& b){ return a.first < b.first; });
    for (const auto& part : sorted){
        parts.push_back(part.second);
    }

    return parts;
}

void PhysicsSystem::destroyRagdoll3D(Ragdoll3DComponent& ragdoll){
    for (Ragdoll3DPart& part : ragdoll.parts){
        part.entity = NULL_ENTITY;
        part.parent = -1;
        part.body = -1;
    }
    ragdoll.chain.clear();
    ragdoll.chainParts.clear();
    ragdoll.pendingImpulses.clear();

    if (!ragdoll.ragdoll){
        return;
    }

    JPH::Ragdoll* instance = ragdoll.ragdoll;
    ragdoll.ragdoll = NULL;
    ragdolls3D.erase(std::remove(ragdolls3D.begin(), ragdolls3D.end(), instance), ragdolls3D.end());
    // its bodies need the locks the step holds
    if (steppingWorld3D || insideCallback3D){
        pendingRagdollDestroy3D.push_back(instance);
    }else{
        instance->RemoveFromPhysicsSystem();
        delete instance;
    }
}

void PhysicsSystem::setRagdoll3DMode(Ragdoll3DComponent& ragdoll, Ragdoll3DMode mode){
    ragdoll.mode = mode;
    // motion types need the locks the step holds
    if (steppingWorld3D || insideCallback3D){
        ragdoll.needUpdateMode = true;
        return;
    }
    applyRagdoll3DMode(ragdoll);
}

void PhysicsSystem::applyRagdoll3DMode(Ragdoll3DComponent& ragdoll){
    ragdoll.needUpdateMode = false;
    if (!ragdoll.ragdoll){
        return;
    }

    JPH::BodyInterface& body_interface = getBodyInterface3D();
    for (Ragdoll3DPart& part : ragdoll.parts){
        const JPH::BodyID id = ragdollPartBodyID3D(ragdoll, part);
        if (id.IsInvalid()){
            continue;
        }
        const bool kinematic = ragdoll.mode == Ragdoll3DMode::KINEMATIC || part.kinematic;
        // a part taken from the simulation holds where it is
        if (kinematic && body_interface.GetMotionType(id) == JPH::EMotionType::Dynamic){
            JPH::RVec3 position;
            JPH::Quat rotation;
            body_interface.GetPositionAndRotation(id, position, rotation);
            part.targetPosition = Vector3(position.GetX(), position.GetY(), position.GetZ());
            part.targetRotation = Quaternion(rotation.GetW(), rotation.GetX(), rotation.GetY(), rotation.GetZ());
        }
        body_interface.SetMotionType(id, kinematic ? JPH::EMotionType::Kinematic : JPH::EMotionType::Dynamic, JPH::EActivation::Activate);
    }
    // pushes given while the switch waited for the step
    for (const Ragdoll3DImpulse& push : ragdoll.pendingImpulses){
        // no bone is the whole ragdoll, its parts that fall
        if (push.bone == NULL_ENTITY){
            for (const Ragdoll3DPart& part : ragdoll.parts){
                const JPH::BodyID id = ragdollPartBodyID3D(ragdoll, part);
                if (!id.IsInvalid() && body_interface.GetMotionType(id) == JPH::EMotionType::Dynamic){
                    body_interface.AddLinearVelocity(id, toJoltVector(push.impulse) / std::max(ragdoll.mass, 0.001f));
                }
            }
            continue;
        }
        for (const Ragdoll3DPart& part : ragdoll.parts){
            if (part.entity == push.bone && part.body >= 0){
                const JPH::Vec3 impulse = toJoltVector(push.impulse);
                if (push.atPoint){
                    body_interface.AddImpulse(ragdollPartBodyID3D(ragdoll, part), impulse, JPH::RVec3(toJoltVector(push.point)));
                }else{
                    body_interface.AddImpulse(ragdollPartBodyID3D(ragdoll, part), impulse);
                }
                break;
            }
        }
    }
    ragdoll.pendingImpulses.clear();
    if (ragdoll.mode != Ragdoll3DMode::POWERED){
        for (size_t c = 0; c < ragdoll.ragdoll->GetConstraintCount(); c++){
            JPH::TwoBodyConstraint* constraint = ragdoll.ragdoll->GetConstraint((int)c);
            if (constraint->GetSubType() == JPH::EConstraintSubType::SwingTwist){
                ((JPH::SwingTwistConstraint*)constraint)->SetSwingMotorState(JPH::EMotorState::Off);
                ((JPH::SwingTwistConstraint*)constraint)->SetTwistMotorState(JPH::EMotorState::Off);
            }
        }
    }
    ragdoll.loadedMode = ragdoll.mode;
}

void PhysicsSystem::updateRagdoll3D(Entity entity, Ragdoll3DComponent& ragdoll, float stepTime){
    if (ragdoll.needUpdateMode){
        applyRagdoll3DMode(ragdoll);
    }

    // kinematic parts follow the animation, motors drive to it
    JPH::BodyInterface& body_interface = getBodyInterface3D();
    const bool powered = ragdoll.loadedMode == Ragdoll3DMode::POWERED;
    JPH::SkeletonPose pose;
    if (powered){
        pose.SetSkeleton(ragdoll.ragdoll->GetRagdollSettings()->GetSkeleton());
    }
    for (Ragdoll3DPart& part : ragdoll.parts){
        const JPH::BodyID id = ragdollPartBodyID3D(ragdoll, part);
        if (id.IsInvalid()){
            continue;
        }
        part.previousPosition = part.currentPosition;
        part.previousRotation = part.currentRotation;
        if (ragdoll.loadedMode == Ragdoll3DMode::KINEMATIC || part.kinematic){
            // spread over the steps left in the frame, as a kinematic Body3D
            JPH::RVec3 position;
            JPH::Quat rotation;
            body_interface.GetPositionAndRotation(id, position, rotation);
            const float fraction = 1.0f / Engine::getFixedStepsLeft();
            const JPH::RVec3 stepPosition = position + (JPH::RVec3(toJoltVector(part.targetPosition)) - position) * fraction;
            const JPH::Quat stepRotation = rotation.SLERP(toJoltQuat(part.targetRotation), fraction).Normalized();
            body_interface.MoveKinematic(id, stepPosition, stepRotation, stepTime);
        }
        if (powered){
            const bool hasParent = part.parent >= 0 && part.parent < (int)ragdoll.parts.size();
            const Quaternion parent = hasParent ? ragdoll.parts[part.parent].targetRotation : Quaternion::IDENTITY;
            pose.GetJoint(part.body).mRotation = toJoltQuat(parent.inverse() * part.targetRotation);
        }
    }
    if (powered){
        ragdoll.ragdoll->DriveToPoseUsingMotors(pose);
    }
}

void PhysicsSystem::readRagdoll3D(Ragdoll3DComponent& ragdoll){
    JPH::BodyInterface& body_interface = getBodyInterface3D();
    for (Ragdoll3DPart& part : ragdoll.parts){
        const JPH::BodyID id = ragdollPartBodyID3D(ragdoll, part);
        if (!id.IsInvalid()){
            JPH::RVec3 position;
            JPH::Quat rotation;
            body_interface.GetPositionAndRotation(id, position, rotation);
            part.currentPosition = Vector3(position.GetX(), position.GetY(), position.GetZ());
            part.currentRotation = Quaternion(rotation.GetW(), rotation.GetX(), rotation.GetY(), rotation.GetZ());
        }
    }
}

void PhysicsSystem::restoreRagdolls3D(){
    if (paused){
        return;
    }

    auto ragdolls3d = scene->getComponentArray<Ragdoll3DComponent>();
    for (size_t i = 0; i < ragdolls3d->size(); i++){
        Ragdoll3DComponent& ragdoll = ragdolls3d->getComponentFromIndex(i);
        // a switch asked for since the last step counts before the animation
        if (ragdoll.ragdoll && ragdoll.needUpdateMode){
            applyRagdoll3DMode(ragdoll);
        }
        // switched to kinematic, the bones hold where they fell
        const bool hold = ragdoll.loadedMode == Ragdoll3DMode::KINEMATIC;
        for (Ragdoll3DPart& part : ragdoll.parts){
            Transform* transform = part.synced && !hold && !part.kinematic ? scene->findComponent<Transform>(part.entity) : NULL;
            part.synced = false;
            if (!transform){
                continue;
            }
            if (transform->position == part.syncedPosition){
                transform->position = part.animatedPosition;
            }
            if (transform->rotation == part.syncedRotation){
                transform->rotation = part.animatedRotation;
            }
            transform->needUpdate = true;
        }
    }
}

void PhysicsSystem::updateRagdolls3D(){
    if (paused){
        return;
    }

    RenderSystem* render = scene->getSystem<RenderSystem>().get();
    const float alpha = interpolation ? interpolationAlpha3D : 1.0f;
    auto ragdolls3d = scene->getComponentArray<Ragdoll3DComponent>();
    for (size_t i = 0; i < ragdolls3d->size(); i++){
        Ragdoll3DComponent& ragdoll = ragdolls3d->getComponentFromIndex(i);
        if (!ragdoll.ragdoll){
            continue;
        }
        resolveWorldPose(scene, ragdolls3d->getEntity(i));

        // the pose the animation left, or the one from before
        for (Entity bone : ragdoll.chain){
            if (Transform* transform = scene->findComponent<Transform>(bone)){
                render->updateTransform(*transform, bone);
            }
        }
        const bool simulated = ragdoll.loadedMode != Ragdoll3DMode::KINEMATIC;
        for (Ragdoll3DPart& part : ragdoll.parts){
            Transform* transform = part.body >= 0 ? scene->findComponent<Transform>(part.entity) : NULL;
            if (transform && (!simulated || part.kinematic || transform->position != part.syncedPosition || transform->rotation != part.syncedRotation)){
                part.targetPosition = transform->worldPosition;
                part.targetRotation = transform->worldRotation;
            }
        }
        if (!simulated){
            continue;
        }

        // the bodies drawn over it, parents first
        for (size_t c = 0; c < ragdoll.chain.size(); c++){
            Transform* transform = scene->findComponent<Transform>(ragdoll.chain[c]);
            if (!transform){
                continue;
            }
            // parts changed since the build wait for the next step
            const int partIndex = ragdoll.chainParts[c];
            const bool built = partIndex >= 0 && partIndex < (int)ragdoll.parts.size() && ragdoll.parts[partIndex].entity == ragdoll.chain[c];
            if (built && !ragdoll.parts[partIndex].kinematic){
                Ragdoll3DPart& part = ragdoll.parts[partIndex];
                Vector3 position = part.previousPosition.lerp(part.currentPosition, alpha);
                Quaternion rotation = Quaternion::slerp(alpha, part.previousRotation, part.currentRotation);
                if (ragdoll.influence < 1.0f){
                    position = part.targetPosition.lerp(position, std::max(ragdoll.influence, 0.0f));
                    rotation = Quaternion::slerp(std::max(ragdoll.influence, 0.0f), part.targetRotation, rotation);
                }
                Transform* parent = transform->parent != NULL_ENTITY ? scene->findComponent<Transform>(transform->parent) : NULL;
                // a parent scaled to zero has no local space to write
                if (parent && std::fabs(parent->modelMatrix.determinant()) < 1e-12f){
                    continue;
                }
                if (parent){
                    position = parent->modelMatrix.inverse() * position;
                    rotation = parent->worldRotation.inverse() * rotation;
                }
                part.animatedPosition = transform->position;
                part.animatedRotation = transform->rotation;
                transform->position = position;
                transform->rotation = rotation;
                transform->needUpdate = true;
                part.syncedPosition = position;
                part.syncedRotation = rotation;
                part.synced = true;
            }
            render->updateTransform(*transform, ragdoll.chain[c]);
        }
    }
}
#endif

#ifdef DORIAX_PHYSICS_2D
int PhysicsSystem::loadShape2D(Body2DComponent& body, void* shape, Shape2DType type){
    if (steppingWorld2D){
        Log::error("Cannot create a 2D shape while the physics world is stepping");
        return -1;
    }

    if (!b2Shape_IsValid(body.shapes[body.numShapes].shape)){
        b2ShapeDef shapeDef = b2DefaultShapeDef();
        shapeDef.userData = reinterpret_cast<void*>(body.numShapes);
        shapeDef.enableCustomFiltering = true;
        shapeDef.enablePreSolveEvents = true;

        if (!b2Body_IsValid(body.body)){
            Log::error("Cannot create 2D body shape without loaded body");
            return -1;
        }

        body.shapes[body.numShapes].shape = b2_nullShapeId;
        body.shapes[body.numShapes].chain = b2_nullChainId;

        if (type == Shape2DType::POLYGON){
            body.shapes[body.numShapes].shape = b2CreatePolygonShape(body.body, &shapeDef, (b2Polygon*)shape);
        }else if (type == Shape2DType::CIRCLE){
            body.shapes[body.numShapes].shape = b2CreateCircleShape(body.body, &shapeDef, (b2Circle*)shape);
        }else if (type == Shape2DType::CAPSULE){
            body.shapes[body.numShapes].shape = b2CreateCapsuleShape(body.body, &shapeDef, (b2Capsule*)shape);
        }else if (type == Shape2DType::SEGMENT){
            body.shapes[body.numShapes].shape = b2CreateSegmentShape(body.body, &shapeDef, (b2Segment*)shape);
        }else if (type == Shape2DType::CHAIN){
            body.shapes[body.numShapes].chain = b2CreateChain(body.body, (b2ChainDef*)shape);
        }

        body.numShapes++;

        return (body.numShapes - 1);
    }

    return -1;
}

void PhysicsSystem::destroyShape2D(Body2DComponent& body, size_t index){
    if (steppingWorld2D){
        Log::error("Cannot destroy a 2D shape while the physics world is stepping");
        return;
    }

    if (b2Shape_IsValid(body.shapes[index].shape)){
        b2DestroyShape(body.shapes[index].shape, true);

        body.shapes[index].shape = b2_nullShapeId;
    }
    if (b2Chain_IsValid(body.shapes[index].chain)){
        b2DestroyChain(body.shapes[index].chain);

        body.shapes[index].chain = b2_nullChainId;
    }
    for (b2ShapeId tileShape : body.shapes[index].tileShapes){
        if (b2Shape_IsValid(tileShape)){
            b2DestroyShape(tileShape, true);
        }
    }
    body.shapes[index].tileShapes.clear();
}
#endif

#ifdef DORIAX_PHYSICS_3D
int PhysicsSystem::loadShape3D(Body3DComponent& body, const Vector3& position, const Quaternion& rotation, JPH::ShapeSettings* shapeSettings){
    JPH::ShapeSettings::ShapeResult shape_result = shapeSettings->Create();
    if (shape_result.IsValid()){
        JPH::Shape* shape = shape_result.Get();
        shape->SetUserData(body.numShapes);

        body.shapes[body.numShapes].shape = shape;
        body.shapes[body.numShapes].position = position;
        body.shapes[body.numShapes].rotation = rotation;

        body.numShapes++;

        return (body.numShapes - 1);
    }else{
        Log::error("Cannot create shape for 3D Body");
    }

    return -1;
}

void PhysicsSystem::destroyShape3D(Body3DComponent& body, size_t index){
    // ShapeRefC::operator= releases the owned reference; do not call Shape::Release manually.
    body.shapes[index].shape = nullptr;
}
#endif

#ifdef DORIAX_PHYSICS_2D
// A joint that stops here keeps needUpdateJoint, so the update loop retries it
bool PhysicsSystem::prepareJoint2D(Joint2DComponent& joint, Entity bodyA, Entity bodyB){
    if (!loadBody2D(bodyA) || !loadBody2D(bodyB)){
        Log::error("Cannot create 2D joint, bodyA or bodyB could not be loaded");
        return false;
    }

    joint.loggedWait = false;

    destroyJoint2D(joint);

    return true;
}

bool PhysicsSystem::loadDistanceJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchorA, Vector2 anchorB, bool autoAnchors, bool rope){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body2DComponent>()) && signatureB.test(scene->getComponentId<Body2DComponent>())){

        if (!autoAnchors && anchorA == Vector2::ZERO && anchorB == Vector2::ZERO){
            logRetry(joint.loggedWait, entity, "cannot create distance joint, Auto Anchors is disabled and both anchors are zero");
            return false;
        }

        if (!prepareJoint2D(joint, bodyA, bodyB)){
            return false;
        }

        Body2DComponent myBodyA = scene->getComponent<Body2DComponent>(bodyA);
        Body2DComponent myBodyB = scene->getComponent<Body2DComponent>(bodyB);

        updateBody2DPosition(signatureA, bodyA, myBodyA);
        updateBody2DPosition(signatureB, bodyB, myBodyB);

        b2Vec2 worldPivotA = {anchorA.x / pointsToMeterScale2D, anchorA.y / pointsToMeterScale2D};
        b2Vec2 worldPivotB = {anchorB.x / pointsToMeterScale2D, anchorB.y / pointsToMeterScale2D};

        if (autoAnchors){
            worldPivotA = b2Body_GetPosition(myBodyA.body);
            worldPivotB = b2Body_GetPosition(myBodyB.body);
        }

        b2DistanceJointDef jointDef = b2DefaultDistanceJointDef();
        jointDef.base.bodyIdA = myBodyA.body;
        jointDef.base.bodyIdB = myBodyB.body;
        jointDef.base.localFrameA.p = b2Body_GetLocalPoint(myBodyA.body, worldPivotA);
        jointDef.base.localFrameB.p = b2Body_GetLocalPoint(myBodyB.body, worldPivotB);
        // Box2D asserts on zero and takes this as its smallest length anyway
        jointDef.length = std::max(b2Distance(worldPivotA, worldPivotB), 0.005f);
        if (rope){
            // a zero-hertz spring frees the length, the limit caps it
            jointDef.enableSpring = true;
            jointDef.enableLimit = true;
            jointDef.minLength = 0;
            jointDef.maxLength = jointDef.length;
        }
        jointDef.base.userData = reinterpret_cast<void*>((uint64_t)entity);

        joint.joint = b2CreateDistanceJoint(world2D, &jointDef);
        joint.type = Joint2DType::DISTANCE;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadRevoluteJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchor){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body2DComponent>()) && signatureB.test(scene->getComponentId<Body2DComponent>())){

        if (!prepareJoint2D(joint, bodyA, bodyB)){
            return false;
        }

        Body2DComponent myBodyA = scene->getComponent<Body2DComponent>(bodyA);
        Body2DComponent myBodyB = scene->getComponent<Body2DComponent>(bodyB);

        updateBody2DPosition(signatureA, bodyA, myBodyA);
        updateBody2DPosition(signatureB, bodyB, myBodyB);

        b2Vec2 worldPivot = {anchor.x / pointsToMeterScale2D, anchor.y / pointsToMeterScale2D};
        b2Transform worldFrame = {worldPivot, b2Rot_identity};

        b2RevoluteJointDef jointDef = b2DefaultRevoluteJointDef();
        jointDef.base.bodyIdA = myBodyA.body;
        jointDef.base.bodyIdB = myBodyB.body;
        jointDef.base.localFrameA = b2InvMulTransforms(b2Body_GetTransform(myBodyA.body), worldFrame);
        jointDef.base.localFrameB = b2InvMulTransforms(b2Body_GetTransform(myBodyB.body), worldFrame);
        jointDef.base.userData = reinterpret_cast<void*>((uint64_t)entity);

        joint.joint = b2CreateRevoluteJoint(world2D, &jointDef);
        joint.type = Joint2DType::REVOLUTE;
        updateJointMotor2D(joint);

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadPrismaticJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchor, Vector2 axis){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body2DComponent>()) && signatureB.test(scene->getComponentId<Body2DComponent>())){

        if (!prepareJoint2D(joint, bodyA, bodyB)){
            return false;
        }

        Body2DComponent myBodyA = scene->getComponent<Body2DComponent>(bodyA);
        Body2DComponent myBodyB = scene->getComponent<Body2DComponent>(bodyB);

        updateBody2DPosition(signatureA, bodyA, myBodyA);
        updateBody2DPosition(signatureB, bodyB, myBodyB);

        b2Vec2 worldPivot = {anchor.x / pointsToMeterScale2D, anchor.y / pointsToMeterScale2D};
        float axisLengthSq = axis.x * axis.x + axis.y * axis.y;
        if (axisLengthSq < 1.0e-6f){
            Log::warn("Prismatic 2D joint axis is zero. Using default axis (1, 0).");
            axis = Vector2(1.0f, 0.0f);
        }
        // the axis is the frame x-axis
        b2Transform worldFrame = {worldPivot, b2MakeRot(b2Atan2(axis.y, axis.x))};

        b2PrismaticJointDef jointDef = b2DefaultPrismaticJointDef();
        jointDef.base.bodyIdA = myBodyA.body;
        jointDef.base.bodyIdB = myBodyB.body;
        jointDef.base.localFrameA = b2InvMulTransforms(b2Body_GetTransform(myBodyA.body), worldFrame);
        jointDef.base.localFrameB = b2InvMulTransforms(b2Body_GetTransform(myBodyB.body), worldFrame);
        jointDef.base.userData = reinterpret_cast<void*>((uint64_t)entity);

        joint.joint = b2CreatePrismaticJoint(world2D, &jointDef);
        joint.type = Joint2DType::PRISMATIC;
        updateJointMotor2D(joint);

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadMouseJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 target){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body2DComponent>()) && signatureB.test(scene->getComponentId<Body2DComponent>())){

        if (scene->getComponent<Body2DComponent>(bodyA).type != BodyType::DYNAMIC){
            logRetry(joint.loggedWait, entity, "cannot create mouse joint, bodyA must be dynamic");
            return false;
        }

        if (bodyA == bodyB){
            logRetry(joint.loggedWait, entity, "cannot create mouse joint, bodyA and bodyB are the same");
            return false;
        }

        if (!prepareJoint2D(joint, bodyA, bodyB)){
            return false;
        }

        Body2DComponent myBodyA = scene->getComponent<Body2DComponent>(bodyA);
        Body2DComponent myBodyB = scene->getComponent<Body2DComponent>(bodyB);

        updateBody2DPosition(signatureA, bodyA, myBodyA);
        updateBody2DPosition(signatureB, bodyB, myBodyB);

        if (!b2Body_IsValid(myBodyA.body) || !b2Body_IsValid(myBodyB.body)){
            Log::error("Cannot create mouse 2D joint, bodyA or bodyB has no valid physics body");
            return false;
        }

        b2Vec2 worldTarget = {target.x / pointsToMeterScale2D, target.y / pointsToMeterScale2D};

        // a static body keeps the target in the world and takes no force
        b2BodyDef targetDef = b2DefaultBodyDef();
        targetDef.position = worldTarget;
        targetDef.isEnabled = b2Body_IsEnabled(myBodyB.body);
        joint.targetBody = b2CreateBody(world2D, &targetDef);

        // a motor spring pulls bodyA to the target
        b2MotorJointDef jointDef = b2DefaultMotorJointDef();
        jointDef.base.bodyIdA = joint.targetBody;
        jointDef.base.bodyIdB = myBodyA.body;
        jointDef.base.localFrameB.p = b2Body_GetLocalPoint(myBodyA.body, worldTarget);
        jointDef.linearHertz = 4.0f;
        jointDef.linearDampingRatio = 1.0f;
        jointDef.maxSpringForce = std::max(10.0f, 1000.0f * b2Body_GetMass(myBodyA.body));
        jointDef.base.userData = reinterpret_cast<void*>((uint64_t)entity);

        // angular friction, as Box2D's own mouse drag does
        b2MassData massData = b2Body_GetMassData(myBodyA.body);
        if (massData.mass > 0.0f){
            float weight = massData.mass * b2Length(b2World_GetGravity(world2D));
            jointDef.maxVelocityTorque = 0.25f * std::sqrt(massData.rotationalInertia / massData.mass) * weight;
        }

        joint.joint = b2CreateMotorJoint(world2D, &jointDef);
        if (!b2Joint_IsValid(joint.joint)){
            Log::error("Cannot create mouse 2D joint");
            return false;
        }
        joint.type = Joint2DType::MOUSE;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadWheelJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchor, Vector2 axis){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body2DComponent>()) && signatureB.test(scene->getComponentId<Body2DComponent>())){

        if (!prepareJoint2D(joint, bodyA, bodyB)){
            return false;
        }

        Body2DComponent myBodyA = scene->getComponent<Body2DComponent>(bodyA);
        Body2DComponent myBodyB = scene->getComponent<Body2DComponent>(bodyB);

        updateBody2DPosition(signatureA, bodyA, myBodyA);
        updateBody2DPosition(signatureB, bodyB, myBodyB);

        b2Vec2 worldPivot = {anchor.x / pointsToMeterScale2D, anchor.y / pointsToMeterScale2D};
        float axisLengthSq = axis.x * axis.x + axis.y * axis.y;
        if (axisLengthSq < 1.0e-6f){
            Log::warn("Wheel 2D joint axis is zero. Using default axis (1, 0).");
            axis = Vector2(1.0f, 0.0f);
        }
        // the axis is the frame x-axis
        b2Transform worldFrame = {worldPivot, b2MakeRot(b2Atan2(axis.y, axis.x))};

        b2WheelJointDef jointDef = b2DefaultWheelJointDef();
        jointDef.base.bodyIdA = myBodyA.body;
        jointDef.base.bodyIdB = myBodyB.body;
        jointDef.base.localFrameA = b2InvMulTransforms(b2Body_GetTransform(myBodyA.body), worldFrame);
        jointDef.base.localFrameB = b2InvMulTransforms(b2Body_GetTransform(myBodyB.body), worldFrame);
        jointDef.base.userData = reinterpret_cast<void*>((uint64_t)entity);

        joint.joint = b2CreateWheelJoint(world2D, &jointDef);
        joint.type = Joint2DType::WHEEL;
        updateJointMotor2D(joint);

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadWeldJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchor){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body2DComponent>()) && signatureB.test(scene->getComponentId<Body2DComponent>())){

        if (!prepareJoint2D(joint, bodyA, bodyB)){
            return false;
        }

        Body2DComponent myBodyA = scene->getComponent<Body2DComponent>(bodyA);
        Body2DComponent myBodyB = scene->getComponent<Body2DComponent>(bodyB);

        updateBody2DPosition(signatureA, bodyA, myBodyA);
        updateBody2DPosition(signatureB, bodyB, myBodyB);

        b2Vec2 worldPivot = {anchor.x / pointsToMeterScale2D, anchor.y / pointsToMeterScale2D};
        b2Transform worldFrame = {worldPivot, b2Rot_identity};

        b2WeldJointDef jointDef = b2DefaultWeldJointDef();
        jointDef.base.bodyIdA = myBodyA.body;
        jointDef.base.bodyIdB = myBodyB.body;
        jointDef.base.localFrameA = b2InvMulTransforms(b2Body_GetTransform(myBodyA.body), worldFrame);
        jointDef.base.localFrameB = b2InvMulTransforms(b2Body_GetTransform(myBodyB.body), worldFrame);
        jointDef.base.userData = reinterpret_cast<void*>((uint64_t)entity);

        joint.joint = b2CreateWeldJoint(world2D, &jointDef);
        joint.type = Joint2DType::WELD;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadMotorJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body2DComponent>()) && signatureB.test(scene->getComponentId<Body2DComponent>())){

        if (!prepareJoint2D(joint, bodyA, bodyB)){
            return false;
        }

        Body2DComponent myBodyA = scene->getComponent<Body2DComponent>(bodyA);
        Body2DComponent myBodyB = scene->getComponent<Body2DComponent>(bodyB);

        updateBody2DPosition(signatureA, bodyA, myBodyA);
        updateBody2DPosition(signatureB, bodyB, myBodyB);

        // Box2D defaults are now zero, these keep the old pull
        b2MotorJointDef jointDef = b2DefaultMotorJointDef();
        jointDef.base.bodyIdA = myBodyA.body;
        jointDef.base.bodyIdB = myBodyB.body;
        jointDef.linearHertz = 4.0f;
        jointDef.linearDampingRatio = 0.7f;
        jointDef.angularHertz = 4.0f;
        jointDef.angularDampingRatio = 0.7f;
        jointDef.maxSpringForce = 1.0f;
        jointDef.maxSpringTorque = 1.0f;
        jointDef.base.userData = reinterpret_cast<void*>((uint64_t)entity);

        joint.joint = b2CreateMotorJoint(world2D, &jointDef);
        joint.type = Joint2DType::MOTOR;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

void PhysicsSystem::updateJointMotor2D(Joint2DComponent& joint){
    // applied later while Box2D steps
    if (steppingWorld2D){
        joint.needUpdateMotor = true;
        return;
    }

    joint.needUpdateMotor = false;

    if (!b2Joint_IsValid(joint.joint)){
        return;
    }

    const float lower = std::min(joint.limitsMin, joint.limitsMax);
    const float upper = std::max(joint.limitsMin, joint.limitsMax);
    const float maxForce = (joint.motorMaxForce > 0.0f) ? joint.motorMaxForce : FLT_MAX;
    const b2JointType type = b2Joint_GetType(joint.joint);

    if (type == b2_revoluteJoint){
        b2RevoluteJoint_SetLimits(joint.joint, Angle::defaultToRad(lower), Angle::defaultToRad(upper));
        b2RevoluteJoint_EnableLimit(joint.joint, joint.limitsEnabled);
        b2RevoluteJoint_SetTargetMotorSpeed(joint.joint, Angle::defaultToRad(joint.motorTargetVelocity));
        b2RevoluteJoint_SetMaxMotorTorque(joint.joint, maxForce);
        b2RevoluteJoint_EnableMotor(joint.joint, joint.motorEnabled);
    }else if (type == b2_prismaticJoint){
        b2PrismaticJoint_SetLimits(joint.joint, lower / pointsToMeterScale2D, upper / pointsToMeterScale2D);
        b2PrismaticJoint_EnableLimit(joint.joint, joint.limitsEnabled);
        b2PrismaticJoint_SetTargetMotorSpeed(joint.joint, joint.motorTargetVelocity / pointsToMeterScale2D);
        b2PrismaticJoint_SetMaxMotorForce(joint.joint, maxForce);
        b2PrismaticJoint_EnableMotor(joint.joint, joint.motorEnabled);
    }else if (type == b2_wheelJoint){
        b2WheelJoint_SetLimits(joint.joint, lower / pointsToMeterScale2D, upper / pointsToMeterScale2D);
        b2WheelJoint_EnableLimit(joint.joint, joint.limitsEnabled);
        b2WheelJoint_SetTargetMotorSpeed(joint.joint, Angle::defaultToRad(joint.motorTargetVelocity));
        b2WheelJoint_SetMaxMotorTorque(joint.joint, maxForce);
        b2WheelJoint_EnableMotor(joint.joint, joint.motorEnabled);
    }else{
        return;
    }

    b2Joint_WakeBodies(joint.joint);
}

void PhysicsSystem::keepMotorInLimits2D(Joint2DComponent& joint, float step){
    const b2JointType type = b2Joint_GetType(joint.joint);
    if (type == b2_revoluteJoint){
        b2RevoluteJoint_SetTargetMotorSpeed(joint.joint, getSpeedInLimits(Angle::defaultToRad(joint.motorTargetVelocity),
            b2RevoluteJoint_GetCurrentAngle(joint.joint), b2RevoluteJoint_GetLowerLimit(joint.joint), b2RevoluteJoint_GetUpperLimit(joint.joint), step));
    }else if (type == b2_prismaticJoint){
        b2PrismaticJoint_SetTargetMotorSpeed(joint.joint, getSpeedInLimits(joint.motorTargetVelocity / pointsToMeterScale2D,
            b2PrismaticJoint_GetCurrentTranslation(joint.joint), b2PrismaticJoint_GetLowerLimit(joint.joint), b2PrismaticJoint_GetUpperLimit(joint.joint), step));
    }
}

float PhysicsSystem::getJointPosition2D(const Joint2DComponent& joint) const{
    if (steppingWorld2D || !b2Joint_IsValid(joint.joint)){
        return 0.0f;
    }

    const b2JointType type = b2Joint_GetType(joint.joint);
    if (type == b2_revoluteJoint){
        return Angle::radToDefault(b2RevoluteJoint_GetCurrentAngle(joint.joint));
    }else if (type == b2_prismaticJoint){
        return b2PrismaticJoint_GetCurrentTranslation(joint.joint) * pointsToMeterScale2D;
    }

    return 0.0f;
}

void PhysicsSystem::destroyJoint2D(Joint2DComponent& joint){
    if (b2Joint_IsValid(joint.joint)){
        if (steppingWorld2D){
            pendingJointDestroy2D.push_back(joint.joint);
        }else{
            b2DestroyJoint(joint.joint);
        }
        joint.joint = b2_nullJointId;
    }
    if (b2Body_IsValid(joint.targetBody)){
        if (steppingWorld2D){
            pendingBodyDestroy2D.push_back(joint.targetBody);
        }else{
            b2DestroyBody(joint.targetBody);
        }
        joint.targetBody = b2_nullBodyId;
    }
}

namespace{
    // turn of a rotation about Z, in radians
    float angleZ(const Quaternion& rotation){
        return 2.0f * std::atan2(rotation.z, rotation.w);
    }

    // -1 where a frame mirrors what is under it
    float handedness2D(const Transform* transform){
        return (transform && transform->worldScale.x * transform->worldScale.y < 0.0f) ? -1.0f : 1.0f;
    }

    // where a 2D bone is in the world, Box2D has no mirrored bodies
    struct BoneFrame2D{
        b2Vec2 origin;
        float angle; // of its +X as drawn, a flipped bone half a turn round
        Vector2 scale;
        float mirror;
    };

    BoneFrame2D boneFrame2D(const Transform& transform, float pointsToMeterScale){
        const Vector3 origin = transform.modelMatrix * Vector3::ZERO;
        const Vector3 axis = transform.modelMatrix * Vector3(1.0f, 0.0f, 0.0f);

        BoneFrame2D frame;
        frame.origin = {origin.x / pointsToMeterScale, origin.y / pointsToMeterScale};
        frame.angle = std::atan2(axis.y - origin.y, axis.x - origin.x);
        frame.scale = Vector2(std::fabs(transform.worldScale.x), std::fabs(transform.worldScale.y));
        frame.mirror = handedness2D(&transform);
        return frame;
    }

    // a part's shape in its body's frame, in meters, its sizes made safe
    struct PartShape2D{
        Ragdoll2DShape shape;
        b2Vec2 centre;
        float turn;
        float radius;
        float halfLength;
        b2Vec2 halfSize;
        float area;
    };

    PartShape2D partShape2D(const Ragdoll2DPart& part, const BoneFrame2D& frame, float pointsToMeterScale){
        const float along = frame.scale.x / pointsToMeterScale;
        const float across = frame.scale.y / pointsToMeterScale;

        PartShape2D shape;
        shape.shape = part.shape;
        shape.turn = Angle::degToRad(part.rotation) * frame.mirror;
        shape.centre = {part.position.x * along, part.position.y * across * frame.mirror};
        shape.radius = std::max(std::fabs(part.radius) * 0.5f * (along + across), 0.001f);
        shape.halfLength = std::fabs(part.halfLength) * along;
        shape.halfSize = {std::max(std::fabs(part.size.x) * 0.5f * along, 0.001f), std::max(std::fabs(part.size.y) * 0.5f * across, 0.001f)};
        // Box2D has no capsule under its slop, a circle stands in
        if (shape.shape == Ragdoll2DShape::CAPSULE && 2.0f * shape.halfLength <= B2_LINEAR_SLOP){
            shape.shape = Ragdoll2DShape::CIRCLE;
        }
        if (shape.shape == Ragdoll2DShape::CAPSULE){
            shape.area = 4.0f * shape.halfLength * shape.radius + B2_PI * shape.radius * shape.radius;
        }else if (shape.shape == Ragdoll2DShape::BOX){
            shape.area = 4.0f * shape.halfSize.x * shape.halfSize.y;
        }else{
            shape.area = B2_PI * shape.radius * shape.radius;
        }
        return shape;
    }

    // a bone's turn from rest, as its parent's frame measures it
    float boneTurn2D(Scene* scene, Entity bone, const Transform& transform, const Quaternion& rotation){
        Bone2DComponent* bone2d = scene->findComponent<Bone2DComponent>(bone);
        const float rest = angleZ((bone2d && bone2d->hasRest) ? bone2d->restRotation : rotation);
        Transform* parent = transform.parent != NULL_ENTITY ? scene->findComponent<Transform>(transform.parent) : NULL;
        // a mirrored parent turns it the other way
        return handedness2D(parent) * Angle::wrapRad(angleZ(rotation) - rest);
    }

    // how far a chain turned from rest, as its joint measures it:
    // from the bone up to the bone of the part above
    float chainTurn2D(Scene* scene, Entity bone, Entity parentBone){
        float turn = 0.0f;
        for (Entity current = bone; current != NULL_ENTITY && current != parentBone; ){
            Transform* transform = scene->findComponent<Transform>(current);
            if (!transform){
                break;
            }
            turn += boneTurn2D(scene, current, *transform, transform->rotation);
            current = transform->parent;
        }
        // a joint angle, however far the bones between turned
        return Angle::wrapRad(turn);
    }

    // where a bone is with the bodies above it at their animated pose
    b2Transform animatedPose2D(Scene* scene, const Ragdoll2DComponent& ragdoll, Entity root, Entity bone, float pointsToMeterScale){
        Entity chain[64];
        int count = 0;
        for (Entity current = bone; current != NULL_ENTITY && count < 64; ){
            Transform* transform = scene->findComponent<Transform>(current);
            if (!transform){
                break;
            }
            chain[count++] = current;
            if (current == root){
                break;
            }
            current = transform->parent;
        }
        Matrix4 world;
        if (count > 0){
            Transform& top = scene->getComponent<Transform>(chain[count - 1]);
            if (Transform* above = top.parent != NULL_ENTITY ? scene->findComponent<Transform>(top.parent) : NULL){
                world = above->modelMatrix;
            }
        }
        for (int i = count - 1; i >= 0; i--){
            const Transform& transform = scene->getComponent<Transform>(chain[i]);
            Vector3 position = transform.position;
            Quaternion rotation = transform.rotation;
            for (const Ragdoll2DBody& body : ragdoll.bodies){
                if (body.entity == chain[i]){
                    position = body.animatedPosition;
                    rotation = body.animatedRotation;
                    break;
                }
            }
            world = world * Matrix4::translateMatrix(position) * rotation.getRotationMatrix() * Matrix4::scaleMatrix(transform.scale);
        }
        const Vector3 origin = world * Vector3::ZERO;
        const Vector3 axis = world * Vector3(1.0f, 0.0f, 0.0f);
        return {{origin.x / pointsToMeterScale, origin.y / pointsToMeterScale}, b2MakeRot(std::atan2(axis.y - origin.y, axis.x - origin.x))};
    }

    // where a bone's joint sits on the part above, from the poses between
    // them, not where the two lie after a fall or a hit
    b2Vec2 jointAnchor2D(Scene* scene, const Ragdoll2DBody& body, const Ragdoll2DBody& parent, float pointsToMeterScale){
        Vector3 point = body.animatedPosition;
        Entity current = scene->getComponent<Transform>(body.entity).parent;
        while (current != NULL_ENTITY && current != parent.entity){
            const Transform& transform = scene->getComponent<Transform>(current);
            point = Matrix4::translateMatrix(transform.position) * transform.rotation.getRotationMatrix() * Matrix4::scaleMatrix(transform.scale) * point;
            current = transform.parent;
        }
        const Vector3 world = scene->getComponent<Transform>(parent.entity).modelMatrix * point;
        return b2Body_GetLocalPoint(parent.body, {world.x / pointsToMeterScale, world.y / pointsToMeterScale});
    }

    // animated pose of each bone and what its joint springs to
    void readAnimatedPose2D(Scene* scene, Ragdoll2DComponent& ragdoll){
        for (Ragdoll2DBody& body : ragdoll.bodies){
            Transform* transform = scene->findComponent<Transform>(body.entity);
            if (!transform){
                continue;
            }
            // what physics did not write; a clip may only turn a bone
            if (!body.synced || transform->position != body.syncedPosition){
                body.animatedPosition = transform->position;
            }
            if (!body.synced || transform->rotation != body.syncedRotation){
                body.animatedRotation = transform->rotation;
            }
            if (body.parent >= 0){
                // a parent a script flipped turns it the other way now
                resolveWorldPose(scene, transform->parent);
                const float own = boneTurn2D(scene, body.entity, *transform, body.animatedRotation);
                body.targetAngle = Angle::wrapRad(own + chainTurn2D(scene, transform->parent, ragdoll.bodies[body.parent].entity));
            }
        }
    }

    // how far a part is from its joint, which sits at the part's origin
    b2Vec2 ragdollJointGap2D(const Ragdoll2DBody& body, const Ragdoll2DBody& parent){
        const b2Vec2 anchor = b2Body_GetWorldPoint(parent.body, b2Joint_GetLocalFrameA(body.joint).p);
        return b2Sub(anchor, b2Body_GetPosition(body.body));
    }

    void shiftBody2D(b2BodyId body, b2Vec2 offset){
        b2Body_SetTransform(body, b2Add(b2Body_GetPosition(body), offset), b2Body_GetRotation(body));
    }

    // a part pulled faster than the solver follows would come off its
    // joint: the parts close up on the ones the animation holds
    void closeRagdollJoints2D(Ragdoll2DComponent& ragdoll, std::vector<char>& placed){
        if (!ragdoll.loaded || ragdoll.loadedMode == Ragdoll2DMode::KINEMATIC){
            return;
        }
        std::vector<Ragdoll2DBody>& bodies = ragdoll.bodies;
        bool awake = false;
        for (size_t b = 0; b < bodies.size() && !awake; b++){
            awake = b2Body_IsAwake(bodies[b].body);
        }
        // at rest nothing moved
        if (!awake){
            return;
        }
        placed.resize(bodies.size());
        for (size_t b = 0; b < bodies.size(); b++){
            placed[b] = bodies[b].kinematic;
        }
        // a smaller gap is not seen, and the solver closes it
        const float slack = 4.0f * B2_LINEAR_SLOP;

        // up from a held part to the root, then down to the rest
        for (size_t b = bodies.size(); b-- > 0; ){
            const int parent = bodies[b].parent;
            if (placed[b] && parent >= 0 && !placed[parent]){
                const b2Vec2 gap = ragdollJointGap2D(bodies[b], bodies[parent]);
                if (b2Dot(gap, gap) > slack * slack){
                    shiftBody2D(bodies[parent].body, b2Neg(gap));
                }
                placed[parent] = true;
            }
        }
        for (size_t b = 0; b < bodies.size(); b++){
            const int parent = bodies[b].parent;
            if (!placed[b] && parent >= 0){
                const b2Vec2 gap = ragdollJointGap2D(bodies[b], bodies[parent]);
                if (b2Dot(gap, gap) > slack * slack){
                    shiftBody2D(bodies[b].body, gap);
                }
            }
        }
    }
}

std::vector<Ragdoll2DPart> PhysicsSystem::generateRagdoll2DParts(Scene* scene, Entity entity, float minBoneSize){
    std::vector<Ragdoll2DPart> parts;

    // the transforms come parents first
    auto transforms = scene->getComponentArray<Transform>();
    for (int i = 0; i < transforms->size(); i++){
        Entity bone = transforms->getEntity(i);
        Bone2DComponent* bone2d = scene->findComponent<Bone2DComponent>(bone);
        if (!bone2d || std::fabs(bone2d->length) < minBoneSize){
            continue;
        }
        bool under = false;
        for (Entity current = bone; current != NULL_ENTITY; ){
            if (current == entity){
                under = true;
                break;
            }
            Transform* transform = scene->findComponent<Transform>(current);
            current = transform ? transform->parent : NULL_ENTITY;
        }
        const std::string name = scene->getEntityName(bone);
        if (!under || name.empty()){
            continue;
        }
        // found by name, a second bone of a name would never be
        bool taken = false;
        for (const Ragdoll2DPart& other : parts){
            taken = taken || other.bone == name;
        }
        if (taken){
            Log::warn("Two 2D bones under '%s' are named '%s', only the first gets a part", scene->getEntityName(entity).c_str(), name.c_str());
            continue;
        }

        const float length = std::fabs(bone2d->length);
        Ragdoll2DPart part;
        part.bone = name;
        part.radius = std::max(length * 0.15f, 1.0f);
        part.halfLength = std::max(length * 0.5f - part.radius, 0.0f);
        // too short for a capsule
        part.shape = part.halfLength > 0.0f ? Ragdoll2DShape::CAPSULE : Ragdoll2DShape::CIRCLE;
        part.position = Vector2(bone2d->length * 0.5f, 0.0f);
        part.size = Vector2(length, part.radius * 2.0f);
        parts.push_back(part);
    }

    return parts;
}

std::vector<Vector2> PhysicsSystem::getRagdoll2DPartOutline(Scene* scene, Entity bone, const Ragdoll2DPart& part){
    std::vector<Vector2> outline;
    Transform* transform = scene->findComponent<Transform>(bone);
    if (!transform){
        return outline;
    }

    // the shape Box2D gets, in points
    const float pointsToMeterScale = scene->getSystem<PhysicsSystem>()->getPointsToMeterScale2D();
    const BoneFrame2D frame = boneFrame2D(*transform, pointsToMeterScale);
    const PartShape2D shape = partShape2D(part, frame, pointsToMeterScale);
    const b2Transform body = {frame.origin, b2MakeRot(frame.angle)};
    const b2Rot turn = b2MakeRot(shape.turn);
    auto place = [&](float x, float y){
        const b2Vec2 point = b2TransformPoint(body, b2Add(shape.centre, b2RotateVector(turn, {x, y})));
        outline.push_back(Vector2(point.x * pointsToMeterScale, point.y * pointsToMeterScale));
    };

    if (shape.shape == Ragdoll2DShape::BOX){
        place(-shape.halfSize.x, -shape.halfSize.y);
        place(shape.halfSize.x, -shape.halfSize.y);
        place(shape.halfSize.x, shape.halfSize.y);
        place(-shape.halfSize.x, shape.halfSize.y);
    }else{
        const float half = shape.shape == Ragdoll2DShape::CAPSULE ? shape.halfLength : 0.0f;
        const int steps = 10;
        for (int k = 0; k <= steps; k++){
            const float a = -0.5f * B2_PI + B2_PI * k / steps;
            place(half + shape.radius * std::cos(a), shape.radius * std::sin(a));
        }
        for (int k = 0; k <= steps; k++){
            const float a = 0.5f * B2_PI + B2_PI * k / steps;
            place(-half + shape.radius * std::cos(a), shape.radius * std::sin(a));
        }
    }

    return outline;
}

void PhysicsSystem::createRagdoll2D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (!signature.test(scene->getComponentId<Ragdoll2DComponent>())){
        scene->addComponent<Ragdoll2DComponent>(entity);
    }
}

void PhysicsSystem::removeRagdoll2D(Entity entity){
    Signature signature = scene->getSignature(entity);

    if (signature.test(scene->getComponentId<Ragdoll2DComponent>())){
        destroyRagdoll2D(scene->getComponent<Ragdoll2DComponent>(entity));
        scene->removeComponent<Ragdoll2DComponent>(entity);
    }
}

void PhysicsSystem::destroyRagdoll2D(Ragdoll2DComponent& ragdoll){
    // joints first, a destroyed body takes its joints along
    for (Ragdoll2DBody& body : ragdoll.bodies){
        if (b2Joint_IsValid(body.joint)){
            if (steppingWorld2D){
                pendingJointDestroy2D.push_back(body.joint);
            }else{
                b2DestroyJoint(body.joint);
            }
        }
    }
    for (Ragdoll2DBody& body : ragdoll.bodies){
        if (b2Body_IsValid(body.body)){
            if (steppingWorld2D){
                pendingBodyDestroy2D.push_back(body.body);
            }else{
                b2DestroyBody(body.body);
            }
        }
    }
    ragdoll.bodies.clear();
    ragdoll.loaded = false;
}

bool PhysicsSystem::loadRagdoll2D(Entity entity){
    // The step locks the world; the update loop retries
    if (steppingWorld2D){
        return false;
    }

    Ragdoll2DComponent& ragdoll = scene->getComponent<Ragdoll2DComponent>(entity);
    // a rebuild keeps the animated pose, not where the bones fell
    const std::vector<Ragdoll2DBody> previous = ragdoll.bodies;
    destroyRagdoll2D(ragdoll);
    ragdoll.needReloadRagdoll = false;
    ragdoll.needUpdateMode = false;

    ensureWorld2D();
    if (!b2World_IsValid(world2D)){
        return false;
    }
    resolveWorldPose(scene, entity);

    // bones by name under the entity, itself included, one body each
    const std::string rootName = scene->getEntityName(entity);
    std::vector<Ragdoll2DBody> found;
    for (size_t p = 0; p < ragdoll.parts.size(); p++){
        const Ragdoll2DPart& part = ragdoll.parts[p];
        if (part.bone.empty()){
            continue;
        }
        Entity bone = (part.bone == rootName) ? entity : scene->findEntity(part.bone, entity);
        if (bone == NULL_ENTITY || !scene->findComponent<Transform>(bone)){
            continue;
        }
        bool taken = false;
        for (const Ragdoll2DBody& other : found){
            taken = taken || other.entity == bone;
        }
        if (taken){
            Log::warn("Ragdoll2D '%s' has more than one part on bone '%s', only the first is used", rootName.c_str(), part.bone.c_str());
            continue;
        }
        Ragdoll2DBody body;
        Transform& transform = scene->getComponent<Transform>(bone);
        body.animatedPosition = transform.position;
        body.animatedRotation = transform.rotation;
        for (const Ragdoll2DBody& old : previous){
            if (old.entity == bone){
                body.synced = old.synced;
                body.syncedPosition = old.syncedPosition;
                body.syncedRotation = old.syncedRotation;
                body.animatedPosition = old.animatedPosition;
                body.animatedRotation = old.animatedRotation;
            }
        }
        body.entity = bone;
        body.part = (int)p;
        body.kinematic = part.kinematic;
        found.push_back(body);
    }

    // each hangs from the nearest body above its bone
    for (size_t b = 0; b < found.size(); b++){
        if (found[b].entity == entity){
            continue;
        }
        for (Entity current = scene->getComponent<Transform>(found[b].entity).parent; current != NULL_ENTITY && found[b].parent < 0; ){
            for (size_t o = 0; o < found.size(); o++){
                if (o != b && found[o].entity == current){
                    found[b].parent = (int)o;
                    break;
                }
            }
            if (current == entity){
                break;
            }
            Transform* transform = scene->findComponent<Transform>(current);
            current = transform ? transform->parent : NULL_ENTITY;
        }
    }

    // parents first, so a bone is written after the one it hangs from
    std::vector<int> moved(found.size(), -1);
    for (size_t pass = 0; pass < found.size(); pass++){
        for (size_t b = 0; b < found.size(); b++){
            if (moved[b] >= 0 || (found[b].parent >= 0 && moved[found[b].parent] < 0)){
                continue;
            }
            moved[b] = (int)ragdoll.bodies.size();
            ragdoll.bodies.push_back(found[b]);
        }
    }
    for (Ragdoll2DBody& body : ragdoll.bodies){
        body.parent = body.parent >= 0 ? moved[body.parent] : -1;
    }
    if (ragdoll.bodies.empty()){
        return false;
    }

    std::vector<BoneFrame2D> frames(ragdoll.bodies.size());
    std::vector<PartShape2D> shapes(ragdoll.bodies.size());
    float totalArea = 0.0f;
    for (size_t b = 0; b < ragdoll.bodies.size(); b++){
        resolveWorldPose(scene, ragdoll.bodies[b].entity);
        frames[b] = boneFrame2D(scene->getComponent<Transform>(ragdoll.bodies[b].entity), pointsToMeterScale2D);
        shapes[b] = partShape2D(ragdoll.parts[ragdoll.bodies[b].part], frames[b], pointsToMeterScale2D);
        totalArea += shapes[b].area;
    }
    const float density = totalArea > 0.0f ? std::max(ragdoll.mass, 0.01f) / totalArea : 1.0f;
    const bool simulated = ragdoll.mode != Ragdoll2DMode::KINEMATIC;

    for (size_t b = 0; b < ragdoll.bodies.size(); b++){
        Ragdoll2DBody& body = ragdoll.bodies[b];
        const BoneFrame2D& frame = frames[b];
        const PartShape2D& shape = shapes[b];

        b2BodyDef bodyDef = b2DefaultBodyDef();
        bodyDef.type = (simulated && !body.kinematic) ? b2_dynamicBody : b2_kinematicBody;
        bodyDef.position = frame.origin;
        bodyDef.rotation = b2MakeRot(frame.angle);
        bodyDef.linearDamping = std::max(ragdoll.linearDamping, 0.0f);
        bodyDef.angularDamping = std::max(ragdoll.angularDamping, 0.0f);
        bodyDef.gravityScale = ragdoll.gravityScale;
        bodyDef.userData = reinterpret_cast<void*>((uint64_t)body.entity);
        body.body = b2CreateBody(world2D, &bodyDef);

        b2ShapeDef shapeDef = b2DefaultShapeDef();
        shapeDef.density = density;
        shapeDef.material.friction = std::max(ragdoll.friction, 0.0f);
        shapeDef.material.restitution = std::max(ragdoll.restitution, 0.0f);
        shapeDef.filter.categoryBits = ragdoll.categoryBits;
        shapeDef.filter.maskBits = ragdoll.maskBits;
        // one negative group a ragdoll, so its parts pass each other
        shapeDef.filter.groupIndex = -(int)(entity & 0x7FFFFFFF);
        shapeDef.enableContactEvents = false;
        shapeDef.enableSensorEvents = false;

        if (shape.shape == Ragdoll2DShape::CAPSULE){
            const b2Vec2 half = {std::cos(shape.turn) * shape.halfLength, std::sin(shape.turn) * shape.halfLength};
            b2Capsule capsule;
            capsule.center1 = shape.centre - half;
            capsule.center2 = shape.centre + half;
            capsule.radius = shape.radius;
            b2CreateCapsuleShape(body.body, &shapeDef, &capsule);
        }else if (shape.shape == Ragdoll2DShape::BOX){
            b2Polygon box = b2MakeOffsetBox(shape.halfSize.x, shape.halfSize.y, shape.centre, b2MakeRot(shape.turn));
            b2CreatePolygonShape(body.body, &shapeDef, &box);
        }else{
            b2Circle circle;
            circle.center = shape.centre;
            circle.radius = shape.radius;
            b2CreateCircleShape(body.body, &shapeDef, &circle);
        }
    }

    for (size_t b = 0; b < ragdoll.bodies.size(); b++){
        Ragdoll2DBody& body = ragdoll.bodies[b];
        if (body.parent < 0){
            continue;
        }
        Ragdoll2DBody& parent = ragdoll.bodies[body.parent];
        const Ragdoll2DPart& part = ragdoll.parts[body.part];
        const BoneFrame2D& frame = frames[b];

        // the joint reads zero at rest, whatever the bones' flips
        const float turn = chainTurn2D(scene, body.entity, parent.entity);
        const float reference = Angle::wrapRad(frame.angle - frames[body.parent].angle - turn);

        b2RevoluteJointDef jointDef = b2DefaultRevoluteJointDef();
        jointDef.base.bodyIdA = parent.body;
        jointDef.base.bodyIdB = body.body;
        jointDef.base.localFrameA.p = jointAnchor2D(scene, body, parent, pointsToMeterScale2D);
        jointDef.base.localFrameA.q = b2MakeRot(reference);
        jointDef.base.localFrameB = b2Transform_identity;
        jointDef.base.collideConnected = false;

        // limits are in the parent's frame, which may be mirrored
        float lower = Angle::degToRad(std::min(part.lowerAngle, part.upperAngle));
        float upper = Angle::degToRad(std::max(part.lowerAngle, part.upperAngle));
        Transform& transform = scene->getComponent<Transform>(body.entity);
        Transform* boneParent = transform.parent != NULL_ENTITY ? scene->findComponent<Transform>(transform.parent) : NULL;
        if (handedness2D(boneParent) < 0.0f){
            const float swapped = lower;
            lower = -upper;
            upper = -swapped;
        }
        jointDef.enableLimit = true;
        jointDef.lowerAngle = lower;
        jointDef.upperAngle = upper;
        if (ragdoll.jointFriction > 0.0f){
            jointDef.enableMotor = true;
            jointDef.motorSpeed = 0.0f;
            jointDef.maxMotorTorque = ragdoll.jointFriction;
        }
        body.targetAngle = turn;
        body.jointTarget = turn;
        jointDef.enableSpring = ragdoll.mode == Ragdoll2DMode::POWERED;
        jointDef.hertz = std::max(ragdoll.motorFrequency, 0.0f);
        jointDef.dampingRatio = std::max(ragdoll.motorDamping, 0.0f);
        jointDef.targetAngle = turn;
        body.joint = b2CreateRevoluteJoint(world2D, &jointDef);
    }

    ragdoll.loaded = true;
    ragdoll.loadedMode = ragdoll.mode;
    ragdoll.loadedScale = entityWorldScale2D(scene, entity);

    return true;
}

void PhysicsSystem::applyRagdoll2DMode(Ragdoll2DComponent& ragdoll){
    const bool simulated = ragdoll.mode != Ragdoll2DMode::KINEMATIC;
    for (Ragdoll2DBody& body : ragdoll.bodies){
        const bool wasDriven = ragdoll.loadedMode != Ragdoll2DMode::KINEMATIC && !body.kinematic;
        if (body.part >= 0 && body.part < (int)ragdoll.parts.size()){
            body.kinematic = ragdoll.parts[body.part].kinematic;
        }
        // a body physics lets go holds where it fell, or where a script put it;
        // the frame's animation comes after, see restoreRagdolls2D
        Transform* transform = scene->findComponent<Transform>(body.entity);
        if (transform && wasDriven && (!simulated || body.kinematic)){
            body.animatedPosition = transform->position;
            body.animatedRotation = transform->rotation;
        }
        // a body let go keeps the speed the animation gave it
        b2Body_SetType(body.body, (simulated && !body.kinematic) ? b2_dynamicBody : b2_kinematicBody);
        b2Body_SetAwake(body.body, true);
        if (b2Joint_IsValid(body.joint)){
            b2RevoluteJoint_EnableSpring(body.joint, ragdoll.mode == Ragdoll2DMode::POWERED);
            b2RevoluteJoint_SetSpringHertz(body.joint, std::max(ragdoll.motorFrequency, 0.0f));
            b2RevoluteJoint_SetSpringDampingRatio(body.joint, std::max(ragdoll.motorDamping, 0.0f));
            b2RevoluteJoint_EnableMotor(body.joint, ragdoll.jointFriction > 0.0f);
            b2RevoluteJoint_SetMaxMotorTorque(body.joint, std::max(ragdoll.jointFriction, 0.0f));
            // the pose the animation has now, not the one at load
            b2RevoluteJoint_SetTargetAngle(body.joint, body.targetAngle);
            body.jointTarget = body.targetAngle;
        }
    }
    ragdoll.loadedMode = ragdoll.mode;
    ragdoll.needUpdateMode = false;
}

void PhysicsSystem::updateRagdoll2D(Entity entity, Ragdoll2DComponent& ragdoll, float stepTime){
    // a scale a script just set
    resolveWorldPose(scene, entity);
    if (ragdoll.needReloadRagdoll || (ragdoll.loaded && entityWorldScale2D(scene, entity) != ragdoll.loadedScale)){
        loadRagdoll2D(entity);
    }
    if (!ragdoll.loaded){
        return;
    }

    if (ragdoll.needUpdateMode || ragdoll.mode != ragdoll.loadedMode){
        applyRagdoll2DMode(ragdoll);
    }

    // a bone a script moved in onFixedUpdate counts at this step
    readAnimatedPose2D(scene, ragdoll);

    // spread over the steps left in the frame, as a kinematic Body2D
    const float duration = stepTime * Engine::getFixedStepsLeft();
    for (Ragdoll2DBody& body : ragdoll.bodies){
        if (ragdoll.loadedMode == Ragdoll2DMode::KINEMATIC || body.kinematic){
            // reaches the animated pose, pushing what is in the way,
            // with the bodies above it at theirs, not where they fell
            b2Body_SetTargetTransform(body.body, animatedPose2D(scene, ragdoll, entity, body.entity, pointsToMeterScale2D), duration, true);
        }else if (ragdoll.loadedMode == Ragdoll2DMode::POWERED && b2Joint_IsValid(body.joint) &&
                std::fabs(body.targetAngle - body.jointTarget) > 1e-4f){
            b2RevoluteJoint_SetTargetAngle(body.joint, body.targetAngle);
            // a ragdoll at rest sleeps and would not see the new pose
            b2Joint_WakeBodies(body.joint);
            body.jointTarget = body.targetAngle;
        }
    }

    if (ragdoll.loadedMode != Ragdoll2DMode::KINEMATIC){
        for (const Ragdoll2DImpulse& push : ragdoll.pendingImpulses){
            if (push.bone == NULL_ENTITY){
                // shared by mass, so every part speeds up alike
                float mass = 0.0f;
                for (const Ragdoll2DBody& body : ragdoll.bodies){
                    if (b2Body_GetType(body.body) == b2_dynamicBody){
                        mass += b2Body_GetMass(body.body);
                    }
                }
                if (mass <= 0.0f){
                    continue;
                }
                for (const Ragdoll2DBody& body : ragdoll.bodies){
                    if (b2Body_GetType(body.body) == b2_dynamicBody){
                        const float share = b2Body_GetMass(body.body) / mass;
                        b2Body_ApplyLinearImpulseToCenter(body.body, {push.impulse.x * share, push.impulse.y * share}, true);
                    }
                }
                continue;
            }
            for (const Ragdoll2DBody& body : ragdoll.bodies){
                if (body.entity != push.bone || b2Body_GetType(body.body) != b2_dynamicBody){
                    continue;
                }
                if (push.atPoint){
                    b2Body_ApplyLinearImpulse(body.body, {push.impulse.x, push.impulse.y},
                        {push.point.x / pointsToMeterScale2D, push.point.y / pointsToMeterScale2D}, true);
                }else{
                    b2Body_ApplyLinearImpulseToCenter(body.body, {push.impulse.x, push.impulse.y}, true);
                }
            }
        }
        ragdoll.pendingImpulses.clear();
    }
}

void PhysicsSystem::restoreRagdolls2D(){
    if (paused){
        return;
    }

    // bones go back to the animated pose, unless moved since
    auto ragdolls2d = scene->getComponentArray<Ragdoll2DComponent>();
    for (size_t i = 0; i < ragdolls2d->size(); i++){
        Ragdoll2DComponent& ragdoll = ragdolls2d->getComponentFromIndex(i);
        // bodies about to be built again may not match their bones
        if (!ragdoll.loaded || ragdoll.needReloadRagdoll){
            continue;
        }
        // a switch asked for since the last step counts before the animation
        if (ragdoll.needUpdateMode || ragdoll.mode != ragdoll.loadedMode){
            applyRagdoll2DMode(ragdoll);
        }
        for (Ragdoll2DBody& body : ragdoll.bodies){
            Transform* transform = body.synced ? scene->findComponent<Transform>(body.entity) : NULL;
            if (!transform){
                continue;
            }
            if (transform->position == body.syncedPosition){
                transform->position = body.animatedPosition;
            }
            if (transform->rotation == body.syncedRotation){
                transform->rotation = body.animatedRotation;
            }
            transform->needUpdate = true;
            body.synced = false;
        }
    }
}

void PhysicsSystem::updateRagdolls2D(){
    if (paused){
        return;
    }

    RenderSystem* render = scene->getSystem<RenderSystem>().get();
    auto ragdolls2d = scene->getComponentArray<Ragdoll2DComponent>();
    for (size_t i = 0; i < ragdolls2d->size(); i++){
        Ragdoll2DComponent& ragdoll = ragdolls2d->getComponentFromIndex(i);
        // bodies about to be built again may not match their bones
        if (!ragdoll.loaded || ragdoll.needReloadRagdoll){
            continue;
        }
        const Entity root = ragdolls2d->getEntity(i);
        const bool simulated = ragdoll.loadedMode != Ragdoll2DMode::KINEMATIC;

        // kept while kinematic too, for a switch to powered
        readAnimatedPose2D(scene, ragdoll);
        if (!simulated){
            continue;
        }

        resolveWorldPose(scene, root);
        for (Ragdoll2DBody& body : ragdoll.bodies){
            Transform* transform = scene->findComponent<Transform>(body.entity);
            if (!transform || !b2Body_IsValid(body.body)){
                continue;
            }
            b2Transform pose;
            if (body.kinematic){
                // held at its animated pose when a falling body above would carry it off
                if (body.parent < 0 || ragdoll.bodies[body.parent].kinematic){
                    continue;
                }
                pose = animatedPose2D(scene, ragdoll, root, body.entity, pointsToMeterScale2D);
            }else{
                pose = b2Body_GetTransform(body.body);
            }
            // parents were written already, bones between the parts keep their pose
            resolveWorldPose(scene, transform->parent);

            Transform* parent = transform->parent != NULL_ENTITY ? scene->findComponent<Transform>(transform->parent) : NULL;
            // a parent scaled to nothing has no frame to put it in
            if (parent && std::fabs(parent->modelMatrix.determinant()) < 1e-12f){
                continue;
            }
            Vector3 position(pose.p.x * pointsToMeterScale2D, pose.p.y * pointsToMeterScale2D, transform->worldPosition.z);
            float angle = b2Rot_GetAngle(pose.q);
            if (parent){
                const Vector3 origin = parent->modelMatrix * Vector3::ZERO;
                const Vector3 axis = parent->modelMatrix * Vector3(1.0f, 0.0f, 0.0f);
                position = parent->modelMatrix.inverse() * position;
                angle = handedness2D(parent) * (angle - std::atan2(axis.y - origin.y, axis.x - origin.x));
            }
            // its own flip turns its +X half a turn
            if (transform->scale.x < 0.0f){
                angle -= B2_PI;
            }
            transform->position = Vector3(position.x, position.y, transform->position.z);
            transform->rotation = Quaternion(Angle::radToDefault(Angle::wrapRad(angle)), Vector3(0.0f, 0.0f, 1.0f));
            transform->needUpdate = true;
            render->updateTransform(*transform, body.entity);

            body.syncedPosition = transform->position;
            body.syncedRotation = transform->rotation;
            body.synced = true;
        }
    }
}
#endif

#ifdef DORIAX_PHYSICS_3D
// A joint that stops here keeps needUpdateJoint, so the update loop retries it
bool PhysicsSystem::prepareJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB){
    if (!loadBody3D(bodyA) || !loadBody3D(bodyB)){
        Log::error("Cannot create 3D joint, bodyA or bodyB could not be loaded");
        return false;
    }

    joint.loggedWait = false;
    joint.keptSettings = nullptr;

    destroyJoint3D(joint);

    return true;
}

// Rebuilds a joint from the frames it had
bool PhysicsSystem::loadKeptJoint3D(Joint3DComponent& joint){
    Body3DComponent& bodyA = scene->getComponent<Body3DComponent>(joint.bodyA);
    Body3DComponent& bodyB = scene->getComponent<Body3DComponent>(joint.bodyB);

    const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
    JPH::BodyID bodies[2] = {bodyA.body, bodyB.body};
    JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

    JPH::Body* lockBodyA = lock.GetBody(0);
    JPH::Body* lockBodyB = lock.GetBody(1);
    if (!lockBodyA || !lockBodyB){
        return false;
    }

    joint.joint = joint.keptSettings->Create(*lockBodyA, *lockBodyB);
    joint.keptSettings = nullptr;
    // the frames are seen from the centers of mass, which may have moved
    joint.joint->NotifyShapeChanged(bodyA.body, toJoltVector(getShapeCenterOfMass3D(lockBodyA) - joint.keptCenterOfMassA));
    joint.joint->NotifyShapeChanged(bodyB.body, toJoltVector(getShapeCenterOfMass3D(lockBodyB) - joint.keptCenterOfMassB));

    world3D.AddConstraint(joint.joint);
    joint.needUpdateMotor = true; // fixedUpdate applies it

    return true;
}

bool PhysicsSystem::loadFixedJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        JPH::FixedConstraintSettings settings;
        settings.mAutoDetectPoint = true;

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create fixed 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::FIXED;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadDistanceJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchorA, Vector3 anchorB, bool autoAnchors){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create distance 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        if (autoAnchors){
            JPH::RVec3 bodyPositionA = lockBodyA->GetPosition();
            anchorA = Vector3((float)bodyPositionA.GetX(), (float)bodyPositionA.GetY(), (float)bodyPositionA.GetZ());
        }

        if (autoAnchors){
            JPH::RVec3 bodyPositionB = lockBodyB->GetPosition();
            anchorB = Vector3((float)bodyPositionB.GetX(), (float)bodyPositionB.GetY(), (float)bodyPositionB.GetZ());
        }

        JPH::DistanceConstraintSettings settings;
        settings.mPoint1 = JPH::RVec3(anchorA.x, anchorA.y, anchorA.z);
        settings.mPoint2 = JPH::RVec3(anchorB.x, anchorB.y, anchorB.z);
        //settings.mMinDistance = 4.0f;
        //settings.mMaxDistance = 8.0f;

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::DISTANCE;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadPointJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchor){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        JPH::PointConstraintSettings settings;
        settings.mPoint1 = settings.mPoint2 = JPH::Vec3(anchor.x, anchor.y, anchor.z);

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create point 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::POINT;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadHingeJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchor, Vector3 axis, Vector3 normal){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        float axisLengthSq = axis.x * axis.x + axis.y * axis.y + axis.z * axis.z;
        if (axisLengthSq < 1.0e-6f){
            Log::warn("Hinge 3D joint axis is zero. Using default axis (1, 0, 0).");
            axis = Vector3(1.0f, 0.0f, 0.0f);
        }else{
            float invLength = 1.0f / std::sqrt(axisLengthSq);
            axis = Vector3(axis.x * invLength, axis.y * invLength, axis.z * invLength);
        }

        float normalLengthSq = normal.x * normal.x + normal.y * normal.y + normal.z * normal.z;
        if (normalLengthSq < 1.0e-6f){
            Log::warn("Hinge 3D joint normal is zero. Using default normal.");
            normal = (std::fabs(axis.y) < 0.999f) ? Vector3(0.0f, 1.0f, 0.0f) : Vector3(0.0f, 0.0f, 1.0f);
        }

        float axisDotNormal = axis.x * normal.x + axis.y * normal.y + axis.z * normal.z;
        normal = Vector3(normal.x - axis.x * axisDotNormal, normal.y - axis.y * axisDotNormal, normal.z - axis.z * axisDotNormal);
        normalLengthSq = normal.x * normal.x + normal.y * normal.y + normal.z * normal.z;

        if (normalLengthSq < 1.0e-6f){
            normal = Vector3(-axis.z, 0.0f, axis.x);
            normalLengthSq = normal.x * normal.x + normal.y * normal.y + normal.z * normal.z;
        }

        if (normalLengthSq < 1.0e-6f){
            normal = Vector3(0.0f, 0.0f, 1.0f);
        }else{
            float invNormalLength = 1.0f / std::sqrt(normalLengthSq);
            normal = Vector3(normal.x * invNormalLength, normal.y * invNormalLength, normal.z * invNormalLength);
        }

        JPH::HingeConstraintSettings settings;
        settings.mPoint1 = settings.mPoint2 = JPH::Vec3(anchor.x, anchor.y, anchor.z);
        settings.mHingeAxis1 = settings.mHingeAxis2 = JPH::Vec3(axis.x, axis.y, axis.z);
        settings.mNormalAxis1 = settings.mNormalAxis2 = JPH::Vec3(normal.x, normal.y, normal.z);

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create hinge 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::HINGE;
        joint.needUpdateMotor = true; // fixedUpdate applies it

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadConeJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchor, Vector3 twistAxis){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        float axisLengthSq = twistAxis.x * twistAxis.x + twistAxis.y * twistAxis.y + twistAxis.z * twistAxis.z;
        if (axisLengthSq < 1.0e-6f){
            Log::warn("Cone 3D joint twist axis is zero. Using default axis (1, 0, 0).");
            twistAxis = Vector3(1.0f, 0.0f, 0.0f);
        }else{
            float invLength = 1.0f / std::sqrt(axisLengthSq);
            twistAxis = Vector3(twistAxis.x * invLength, twistAxis.y * invLength, twistAxis.z * invLength);
        }

        JPH::ConeConstraintSettings settings;
        settings.mPoint1 = settings.mPoint2 = JPH::Vec3(anchor.x, anchor.y, anchor.z);
        settings.mTwistAxis1 = settings.mTwistAxis2 = JPH::Vec3(twistAxis.x, twistAxis.y, twistAxis.z);

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create cone 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::CONE;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadPrismaticJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 sliderAxis, float limitsMin, float limitsMax){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        if (limitsMax < limitsMin){
            std::swap(limitsMin, limitsMax);
        }

        // Jolt's slider starts at position 0 and requires 0 to be inside [min, max].
        // Older scenes may serialize absolute-only positive/negative ranges (e.g. [1.8, 27.4]),
        // so normalize them to a valid interval while preserving range size.
        if (limitsMin > 0.0f){
            float offset = limitsMin;
            limitsMin -= offset;
            limitsMax -= offset;
            Log::warn("Prismatic 3D joint limits did not include 0. Normalized range to [%f, %f]", limitsMin, limitsMax);
        }else if (limitsMax < 0.0f){
            float offset = limitsMax;
            limitsMin -= offset;
            limitsMax -= offset;
            Log::warn("Prismatic 3D joint limits did not include 0. Normalized range to [%f, %f]", limitsMin, limitsMax);
        }

        if (std::fabs(limitsMax - limitsMin) < 1.0e-6f){
            Log::warn("Prismatic 3D joint with equal limits is unsupported by Jolt SliderConstraint. Using fixed joint instead.");
            return loadFixedJoint3D(joint, bodyA, bodyB);
        }

        float axisLengthSq = sliderAxis.x * sliderAxis.x + sliderAxis.y * sliderAxis.y + sliderAxis.z * sliderAxis.z;
        if (axisLengthSq < 1.0e-6f){
            Log::warn("Prismatic 3D joint axis is zero. Using default axis (1, 0, 0).");
            sliderAxis = Vector3(1.0f, 0.0f, 0.0f);
        }else{
            float invLength = 1.0f / std::sqrt(axisLengthSq);
            sliderAxis = Vector3(sliderAxis.x * invLength, sliderAxis.y * invLength, sliderAxis.z * invLength);
        }

        JPH::SliderConstraintSettings settings;
        settings.mAutoDetectPoint = true;
        settings.SetSliderAxis(JPH::Vec3(sliderAxis.x, sliderAxis.y, sliderAxis.z));
		settings.mLimitsMin = limitsMin;
		settings.mLimitsMax = limitsMax;

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create prismatic 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::PRISMATIC;
        joint.needUpdateMotor = true; // fixedUpdate applies it

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadSwingTwistJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchor, Vector3 twistAxis, Vector3 planeAxis, float normalHalfConeAngle, float planeHalfConeAngle, float twistMinAngle, float twistMaxAngle){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        float twistAxisLengthSq = twistAxis.x * twistAxis.x + twistAxis.y * twistAxis.y + twistAxis.z * twistAxis.z;
        if (twistAxisLengthSq < 1.0e-6f){
            Log::warn("SwingTwist 3D joint twist axis is zero. Using default axis (1, 0, 0).");
            twistAxis = Vector3(1.0f, 0.0f, 0.0f);
        }else{
            float invLength = 1.0f / std::sqrt(twistAxisLengthSq);
            twistAxis = Vector3(twistAxis.x * invLength, twistAxis.y * invLength, twistAxis.z * invLength);
        }

        float planeAxisLengthSq = planeAxis.x * planeAxis.x + planeAxis.y * planeAxis.y + planeAxis.z * planeAxis.z;
        if (planeAxisLengthSq < 1.0e-6f){
            Log::warn("SwingTwist 3D joint plane axis is zero. Using default axis.");
            planeAxis = (std::fabs(twistAxis.y) < 0.999f) ? Vector3(0.0f, 1.0f, 0.0f) : Vector3(0.0f, 0.0f, 1.0f);
        }

        float twistDotPlane = twistAxis.x * planeAxis.x + twistAxis.y * planeAxis.y + twistAxis.z * planeAxis.z;
        planeAxis = Vector3(
            planeAxis.x - twistAxis.x * twistDotPlane,
            planeAxis.y - twistAxis.y * twistDotPlane,
            planeAxis.z - twistAxis.z * twistDotPlane
        );

        planeAxisLengthSq = planeAxis.x * planeAxis.x + planeAxis.y * planeAxis.y + planeAxis.z * planeAxis.z;
        if (planeAxisLengthSq < 1.0e-6f){
            planeAxis = Vector3(-twistAxis.z, 0.0f, twistAxis.x);
            planeAxisLengthSq = planeAxis.x * planeAxis.x + planeAxis.y * planeAxis.y + planeAxis.z * planeAxis.z;
        }

        if (planeAxisLengthSq < 1.0e-6f){
            planeAxis = Vector3(0.0f, 0.0f, 1.0f);
        }else{
            float invPlaneLength = 1.0f / std::sqrt(planeAxisLengthSq);
            planeAxis = Vector3(planeAxis.x * invPlaneLength, planeAxis.y * invPlaneLength, planeAxis.z * invPlaneLength);
        }

        if (twistMaxAngle < twistMinAngle){
            std::swap(twistMinAngle, twistMaxAngle);
        }

        constexpr float kMinConeAngle = 0.0f;
        constexpr float kMaxConeAngle = 179.9f;
        normalHalfConeAngle = std::clamp(normalHalfConeAngle, kMinConeAngle, kMaxConeAngle);
        planeHalfConeAngle = std::clamp(planeHalfConeAngle, kMinConeAngle, kMaxConeAngle);

        JPH::SwingTwistConstraintSettings settings;
        settings.mPosition1 = settings.mPosition2 = JPH::Vec3(anchor.x, anchor.y, anchor.z);
        settings.mTwistAxis1 = settings.mTwistAxis2 = JPH::Vec3(twistAxis.x, twistAxis.y, twistAxis.z);
        settings.mPlaneAxis1 = settings.mPlaneAxis2 = JPH::Vec3(planeAxis.x, planeAxis.y, planeAxis.z);
        settings.mNormalHalfConeAngle = Angle::defaultToRad(normalHalfConeAngle);
        settings.mPlaneHalfConeAngle = Angle::defaultToRad(planeHalfConeAngle);
        settings.mTwistMinAngle = Angle::defaultToRad(twistMinAngle);
        settings.mTwistMaxAngle = Angle::defaultToRad(twistMaxAngle);

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create swing twist 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::SWINGTWIST;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadSixDOFJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchorA, Vector3 anchorB, Vector3 axisX, Vector3 axisY){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        float axisXLengthSq = axisX.x * axisX.x + axisX.y * axisX.y + axisX.z * axisX.z;
        if (axisXLengthSq < 1.0e-6f){
            Log::warn("SixDOF 3D joint axisX is zero. Using default axis (1, 0, 0).");
            axisX = Vector3(1.0f, 0.0f, 0.0f);
        }else{
            float invLength = 1.0f / std::sqrt(axisXLengthSq);
            axisX = Vector3(axisX.x * invLength, axisX.y * invLength, axisX.z * invLength);
        }

        float axisYLengthSq = axisY.x * axisY.x + axisY.y * axisY.y + axisY.z * axisY.z;
        if (axisYLengthSq < 1.0e-6f){
            Log::warn("SixDOF 3D joint axisY is zero. Using default axis.");
            axisY = (std::fabs(axisX.y) < 0.999f) ? Vector3(0.0f, 1.0f, 0.0f) : Vector3(0.0f, 0.0f, 1.0f);
        }

        float axisDot = axisX.x * axisY.x + axisX.y * axisY.y + axisX.z * axisY.z;
        axisY = Vector3(
            axisY.x - axisX.x * axisDot,
            axisY.y - axisX.y * axisDot,
            axisY.z - axisX.z * axisDot
        );

        axisYLengthSq = axisY.x * axisY.x + axisY.y * axisY.y + axisY.z * axisY.z;
        if (axisYLengthSq < 1.0e-6f){
            axisY = Vector3(-axisX.z, 0.0f, axisX.x);
            axisYLengthSq = axisY.x * axisY.x + axisY.y * axisY.y + axisY.z * axisY.z;
        }

        if (axisYLengthSq < 1.0e-6f){
            axisY = Vector3(0.0f, 0.0f, 1.0f);
        }else{
            float invAxisYLength = 1.0f / std::sqrt(axisYLengthSq);
            axisY = Vector3(axisY.x * invAxisYLength, axisY.y * invAxisYLength, axisY.z * invAxisYLength);
        }

        JPH::SixDOFConstraintSettings settings;
        settings.mPosition1 = JPH::Vec3(anchorA.x, anchorA.y, anchorA.z);
        settings.mPosition2 = JPH::Vec3(anchorB.x, anchorB.y, anchorB.z);
        settings.mAxisX1 = settings.mAxisX2 = JPH::Vec3(axisX.x, axisX.y, axisX.z);
        settings.mAxisY1 = settings.mAxisY2 = JPH::Vec3(axisY.x, axisY.y, axisY.z);

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create six dof 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::SIXDOF;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadPathJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, std::vector<Vector3> positions, std::vector<Vector3> tangents, std::vector<Vector3> normals, Vector3 pathPosition, bool isLooping){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        JPH::Ref<JPH::PathConstraintPathHermite> path = new JPH::PathConstraintPathHermite;

        if (positions.size() != normals.size() || positions.size() != tangents.size()){
            Log::error("Cannot create joint, positions size is different from normals and tangents");
            return false;
        }

        for (int i = 0; i < positions.size(); i++){
            path->AddPoint(JPH::Vec3(positions[i].x, positions[i].y, positions[i].z), JPH::Vec3(tangents[i].x, tangents[i].y, tangents[i].z), JPH::Vec3(normals[i].x, normals[i].y, normals[i].z));
        }
        path->SetIsLooping(isLooping);

        JPH::PathConstraintSettings settings;
        settings.mPath = path;
        settings.mPathPosition = JPH::Vec3(pathPosition.x, pathPosition.y, pathPosition.z);

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create path 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::PATH;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

// A gear or rack reads these constraints, so it waits for them without it being an error
static bool isJoint3DReady(const Joint3DComponent& joint){
    return joint.joint && !joint.needUpdateJoint;
}

bool PhysicsSystem::loadGearJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Entity hingeA, Entity hingeB, int numTeethGearA, int numTeethGearB){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);
    Signature signatureHingeA = scene->getSignature(hingeA);
    Signature signatureHingeB = scene->getSignature(hingeB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        if (signatureHingeA.test(scene->getComponentId<Joint3DComponent>()) && signatureHingeB.test(scene->getComponentId<Joint3DComponent>())){

            Joint3DComponent myHingeA = scene->getComponent<Joint3DComponent>(hingeA);
            Joint3DComponent myHingeB = scene->getComponent<Joint3DComponent>(hingeB);

            if ((myHingeA.type != Joint3DType::HINGE) || (myHingeB.type != Joint3DType::HINGE)){
                Log::error("Cannot create joint, hingeA or hingeB is not hinge type");
                return false;
            }

            if (!isJoint3DReady(myHingeA) || !isJoint3DReady(myHingeB)){
                return false;
            }

            const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
            JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
            JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

            JPH::Body* lockBodyA = lock.GetBody(0);
            JPH::Body* lockBodyB = lock.GetBody(1);
            if (!lockBodyA || !lockBodyB){
                Log::error("Cannot create gear 3D joint, bodyA or bodyB is invalid");
                return false;
            }

            // Disable collision between gears
            JPH::Ref<JPH::GroupFilterTable> group_filter = new JPH::GroupFilterTable(2);
            group_filter->DisableCollision(0, 1);
            lockBodyA->SetCollisionGroup(JPH::CollisionGroup(group_filter, 0, 0));
            lockBodyB->SetCollisionGroup(JPH::CollisionGroup(group_filter, 0, 1));

            // each call builds a new object, the Ref keeps it alive
            JPH::Ref<JPH::ConstraintSettings> hingeRefA = myHingeA.joint->GetConstraintSettings();
            JPH::Ref<JPH::ConstraintSettings> hingeRefB = myHingeB.joint->GetConstraintSettings();
            JPH::HingeConstraintSettings* hingeSetA = (JPH::HingeConstraintSettings*)hingeRefA.GetPtr();
            JPH::HingeConstraintSettings* hingeSetB = (JPH::HingeConstraintSettings*)hingeRefB.GetPtr();

            if (numTeethGearA <= 0 || numTeethGearB <= 0){
                Log::warn("Gear 3D joint received non-positive teeth count. Clamping to at least 1.");
                numTeethGearA = std::max(1, numTeethGearA);
                numTeethGearB = std::max(1, numTeethGearB);
            }

            JPH::GearConstraintSettings settings;
            // those axes are local to each hinge's first body, these settings take world ones
            settings.mHingeAxis1 = myHingeA.joint->GetBody1()->GetRotation() * hingeSetA->mHingeAxis1;
            settings.mHingeAxis2 = myHingeB.joint->GetBody1()->GetRotation() * hingeSetB->mHingeAxis1;
            settings.SetRatio(numTeethGearA, numTeethGearB);

            joint.joint = settings.Create(*lockBodyA, *lockBodyB);

            ((JPH::GearConstraint *)joint.joint)->SetConstraints(myHingeA.joint, myHingeB.joint);
            world3D.AddConstraint(joint.joint);
            joint.type = Joint3DType::GEAR;
        }else{
            Log::error("Cannot create joint, error in hingeA or hingeB");
            return false;
        }

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadRackAndPinionJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Entity hinge, Entity slider, int numTeethRack, int numTeethGear, int rackLength){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);
    Signature signatureHinge = scene->getSignature(hinge);
    Signature signatureSlider = scene->getSignature(slider);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        if (signatureHinge.test(scene->getComponentId<Joint3DComponent>()) && signatureSlider.test(scene->getComponentId<Joint3DComponent>())){

            Joint3DComponent myHinge = scene->getComponent<Joint3DComponent>(hinge);
            Joint3DComponent mySlider = scene->getComponent<Joint3DComponent>(slider);

            if ((myHinge.type != Joint3DType::HINGE) || (mySlider.type != Joint3DType::PRISMATIC)){
                Log::error("Cannot create joint, hinge or slider is not hinge and prismatic (slider) types");
                return false;
            }

            if (!isJoint3DReady(myHinge) || !isJoint3DReady(mySlider)){
                return false;
            }

            const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
            JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
            JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

            JPH::Body* lockBodyA = lock.GetBody(0);
            JPH::Body* lockBodyB = lock.GetBody(1);
            if (!lockBodyA || !lockBodyB){
                Log::error("Cannot create rack and pinion 3D joint, bodyA or bodyB is invalid");
                return false;
            }

            // Disable collision between gears
            JPH::Ref<JPH::GroupFilterTable> group_filter = new JPH::GroupFilterTable(2);
            group_filter->DisableCollision(0, 1);
            lockBodyA->SetCollisionGroup(JPH::CollisionGroup(group_filter, 0, 0));
            lockBodyB->SetCollisionGroup(JPH::CollisionGroup(group_filter, 0, 1));

            // each call builds a new object, the Ref keeps it alive
            JPH::Ref<JPH::ConstraintSettings> hingeRef = myHinge.joint->GetConstraintSettings();
            JPH::Ref<JPH::ConstraintSettings> sliderRef = mySlider.joint->GetConstraintSettings();
            JPH::HingeConstraintSettings* hingeSetA = (JPH::HingeConstraintSettings*)hingeRef.GetPtr();
            JPH::SliderConstraintSettings* sliderSetB = (JPH::SliderConstraintSettings*)sliderRef.GetPtr();

            if (numTeethRack <= 0 || numTeethGear <= 0 || rackLength <= 0){
                Log::warn("RackAndPinion 3D joint received non-positive ratio inputs. Clamping to at least 1.");
                numTeethRack = std::max(1, numTeethRack);
                numTeethGear = std::max(1, numTeethGear);
                rackLength = std::max(1, rackLength);
            }

            JPH::RackAndPinionConstraintSettings settings;
            // those axes are local to each joint's first body, these settings take world ones
            settings.mHingeAxis = myHinge.joint->GetBody1()->GetRotation() * hingeSetA->mHingeAxis1;
            settings.mSliderAxis = mySlider.joint->GetBody1()->GetRotation() * sliderSetB->mSliderAxis1;
            settings.SetRatio(numTeethRack, rackLength, numTeethGear);

            joint.joint = settings.Create(*lockBodyA, *lockBodyB);

            ((JPH::RackAndPinionConstraint *)joint.joint)->SetConstraints(myHinge.joint, mySlider.joint);
            world3D.AddConstraint(joint.joint);
            joint.type = Joint3DType::RACKANDPINON;
        }else{
            Log::error("Cannot create joint, error in hinge or slider");
            return false;
        }

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

bool PhysicsSystem::loadPulleyJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchorA, Vector3 anchorB, Vector3 fixedPointA, Vector3 fixedPointB){
    Signature signatureA = scene->getSignature(bodyA);
    Signature signatureB = scene->getSignature(bodyB);

    if (signatureA.test(scene->getComponentId<Body3DComponent>()) && signatureB.test(scene->getComponentId<Body3DComponent>())){

        if (!prepareJoint3D(joint, bodyA, bodyB)){
            return false;
        }

        Body3DComponent myBodyA = scene->getComponent<Body3DComponent>(bodyA);
        Body3DComponent myBodyB = scene->getComponent<Body3DComponent>(bodyB);

        updateBody3DPosition(signatureA, bodyA, myBodyA);
        updateBody3DPosition(signatureB, bodyB, myBodyB);

        JPH::PulleyConstraintSettings settings;
        settings.mBodyPoint1 = JPH::Vec3(anchorA.x, anchorA.y, anchorA.z);
        settings.mBodyPoint2 = JPH::Vec3(anchorB.x, anchorB.y, anchorB.z);
        settings.mFixedPoint1 = JPH::Vec3(fixedPointA.x, fixedPointA.y, fixedPointA.z);
        settings.mFixedPoint2 = JPH::Vec3(fixedPointB.x, fixedPointB.y, fixedPointB.z);

        const JPH::BodyLockInterface& bodyLockInterface = getBodyLockInterface3D();
        JPH::BodyID bodies[2] = {myBodyA.body, myBodyB.body};
        JPH::BodyLockMultiWrite lock(bodyLockInterface, bodies, 2);

        JPH::Body* lockBodyA = lock.GetBody(0);
        JPH::Body* lockBodyB = lock.GetBody(1);
        if (!lockBodyA || !lockBodyB){
            Log::error("Cannot create pulley 3D joint, bodyA or bodyB is invalid");
            return false;
        }

        joint.joint = settings.Create(*lockBodyA, *lockBodyB);

        world3D.AddConstraint(joint.joint);
        joint.type = Joint3DType::PULLEY;

    }else{
        Log::error("Cannot create joint, error in bodyA or bodyB");
        return false;
    }

    return true;
}

static bool usesJoint3D(Scene* scene, const Joint3DComponent& other, const Joint3DComponent& joint){
    if (other.type == Joint3DType::GEAR){
        return scene->findComponent<Joint3DComponent>(other.hingeA) == &joint || scene->findComponent<Joint3DComponent>(other.hingeB) == &joint;
    }
    if (other.type == Joint3DType::RACKANDPINON){
        return scene->findComponent<Joint3DComponent>(other.hinge) == &joint || scene->findComponent<Joint3DComponent>(other.slider) == &joint;
    }
    return false;
}

void PhysicsSystem::destroyJoint3D(Joint3DComponent& joint){
    if (joint.joint){
        // asleep they would go on hanging from it
        for (const JPH::Body* body : {joint.joint->GetBody1(), joint.joint->GetBody2()}){
            if (!body->IsStatic()){
                pendingWake3D.push_back(body->GetWorldSpaceBounds());
            }
        }
        // Parked like a body, the Ref keeping the constraint alive until the flush.
        if (steppingWorld3D || insideCallback3D){
            pendingJointDestroy3D.push_back(joint.joint);
        }else{
            world3D.RemoveConstraint(joint.joint);
        }

        joint.joint = NULL;

        // A gear or rack keeps reading this constraint, even after its bodies are gone
        auto joints = scene->getComponentArray<Joint3DComponent>();
        for (size_t i = 0; i < joints->size(); i++){
            Joint3DComponent& other = joints->getComponentFromIndex(i);
            if (other.joint && usesJoint3D(scene, other, joint)){
                destroyJoint3D(other);
            }
        }
    }
}

// same shift as the limits in loadPrismaticJoint3D
static float getPrismaticLimitsOffset3D(const Joint3DComponent& joint){
    float limitsMin = std::min(joint.limitsMin, joint.limitsMax);
    float limitsMax = std::max(joint.limitsMin, joint.limitsMax);

    if (limitsMin > 0.0f) return limitsMin;
    if (limitsMax < 0.0f) return limitsMax;
    return 0.0f;
}

static JPH::EMotorState getJoint3DMotorStateToJolt(Joint3DMotorState state){
    if (state == Joint3DMotorState::VELOCITY){
        return JPH::EMotorState::Velocity;
    }else if (state == Joint3DMotorState::POSITION){
        return JPH::EMotorState::Position;
    }else if (state == Joint3DMotorState::POSITION_AND_VELOCITY){
        return JPH::EMotorState::PositionAndVelocity;
    }

    return JPH::EMotorState::Off;
}

void PhysicsSystem::updateJointMotor3D(Joint3DComponent& joint){
    // applied later while Jolt steps or a character moves
    if (steppingWorld3D || insideCallback3D){
        joint.needUpdateMotor = true;
        return;
    }

    joint.needUpdateMotor = false;

    if (!joint.joint){
        return;
    }

    JPH::MotorSettings motorSettings(std::max(joint.motorFrequency, 0.0f), std::max(joint.motorDamping, 0.0f));
    float maxForce = (joint.motorMaxForce > 0.0f) ? joint.motorMaxForce : FLT_MAX;
    motorSettings.SetForceLimit(maxForce);
    motorSettings.SetTorqueLimit(maxForce);
    JPH::EMotorState motorState = getJoint3DMotorStateToJolt(joint.motorState);
    JPH::EMotorState previousState = JPH::EMotorState::Off;

    if (joint.joint->GetSubType() == JPH::EConstraintSubType::Hinge){
        JPH::HingeConstraint* hinge = (JPH::HingeConstraint*)joint.joint;
        previousState = hinge->GetMotorState();
        hinge->GetMotorSettings() = motorSettings;
        hinge->SetTargetAngularVelocity(Angle::defaultToRad(joint.motorTargetVelocity));
        hinge->SetTargetAngle(Angle::defaultToRad(joint.motorTargetPosition));
        hinge->SetMotorState(motorState);
    }else if (joint.joint->GetSubType() == JPH::EConstraintSubType::Slider){
        JPH::SliderConstraint* slider = (JPH::SliderConstraint*)joint.joint;
        previousState = slider->GetMotorState();
        slider->GetMotorSettings() = motorSettings;
        slider->SetTargetVelocity(joint.motorTargetVelocity);
        slider->SetTargetPosition(joint.motorTargetPosition - getPrismaticLimitsOffset3D(joint));
        slider->SetMotorState(motorState);
    }else{
        return;
    }

    // a motor turned off wakes them too, or a held body would stay asleep
    if (motorState != JPH::EMotorState::Off || previousState != JPH::EMotorState::Off){
        getBodyInterface3D().ActivateConstraint(joint.joint);
    }
}

float PhysicsSystem::getJointPosition3D(const Joint3DComponent& joint) const{
    if (!joint.joint){
        return 0.0f;
    }

    if (joint.joint->GetSubType() == JPH::EConstraintSubType::Hinge){
        return Angle::radToDefault(((JPH::HingeConstraint*)joint.joint)->GetCurrentAngle());
    }else if (joint.joint->GetSubType() == JPH::EConstraintSubType::Slider){
        return ((JPH::SliderConstraint*)joint.joint)->GetCurrentPosition() + getPrismaticLimitsOffset3D(joint);
    }

    return 0.0f;
}

void PhysicsSystem::addBroadPhaseLayer3D(uint8_t index, uint32_t groupsToInclude){
    addBroadPhaseLayer3D(index, groupsToInclude, 0);
}

void PhysicsSystem::addBroadPhaseLayer3D(uint8_t index, uint32_t groupsToInclude, uint32_t groupsToExclude){
    if (index >= 0 && index < MAX_BROADPHASELAYER_3D){
        broad_phase_layer_interface->ConfigureLayer(JPH::BroadPhaseLayer(index), groupsToInclude, groupsToExclude);

        auto bodies3d = scene->getComponentArray<Body3DComponent>();
        if (bodies3d->size() > 0){
            Log::warn("BroadPhaseLayers should be add before any 3D body creation");
        }
    }else{
        Log::error("BroadPhaseLayer index should be from 0 to %i, increase MAX_BROADPHASELAYER_3D to more layers", (MAX_BROADPHASELAYER_3D-1));
    }
}
#endif

void PhysicsSystem::load(){
    // A newly loaded scene can receive a variable-timestep gameplay update before
    // the fixed-step accumulator has enough time for its first physics update.
    // Materialize physics objects now so Body2D/Body3D APIs are valid from the
    // first gameplay callback, but do not advance either physics world here.
#ifdef DORIAX_PHYSICS_2D
    auto bodies2d = scene->getComponentArray<Body2DComponent>();
    for (size_t i = 0; i < bodies2d->size(); i++){
        loadAndPlaceBody2D(bodies2d->getEntity(i));
    }

    auto joints2d = scene->getComponentArray<Joint2DComponent>();
    for (size_t i = 0; i < joints2d->size(); i++){
        Joint2DComponent& joint = joints2d->getComponentFromIndex(i);
        joint.loggedWait = false; // each run warns again
        if ((joint.needUpdateJoint || !b2Joint_IsValid(joint.joint))
            && loadJoint2D(joints2d->getEntity(i), joint)){
            joint.needUpdateJoint = false;
        }
    }

    // a script may have loaded one before its ground was built
    auto characters2d = scene->getComponentArray<Character2DComponent>();
    for (size_t i = 0; i < characters2d->size(); i++){
        Character2DComponent& character = characters2d->getComponentFromIndex(i);
        if (character.loaded){
            findCharacter2DGround(characters2d->getEntity(i), character, true, true);
        }else{
            loadCharacter2D(characters2d->getEntity(i));
        }
    }
#endif

#ifdef DORIAX_PHYSICS_3D
    // each run warns again
    warnedStepErrors3D = false;

    // bits edited since a body was made, before any callback
    auto bodies3d = scene->getComponentArray<Body3DComponent>();
    for (size_t i = 0; i < bodies3d->size(); i++){
        Entity entity = bodies3d->getEntity(i);
        bodies3d->getComponentFromIndex(i).loggedWait = false;
        loadAndPlaceBody3D(entity);
        Body3DComponent* body = scene->findComponent<Body3DComponent>(entity);
        if (body && (body->categoryBits != body->loadedCategoryBits || body->maskBits != body->loadedMaskBits)){
            applyBody3DFilter(*body);
        }
    }

    auto joints3d = scene->getComponentArray<Joint3DComponent>();
    for (size_t i = 0; i < joints3d->size(); i++){
        Joint3DComponent& joint = joints3d->getComponentFromIndex(i);
        joint.loggedWait = false;
        if ((joint.needUpdateJoint || !joint.joint)
            && loadJoint3D(joints3d->getEntity(i), joint)){
            joint.needUpdateJoint = false;
        }
    }

    auto softBodies3d = scene->getComponentArray<SoftBody3DComponent>();
    for (size_t i = 0; i < softBodies3d->size(); i++){
        SoftBody3DComponent& softBody = softBodies3d->getComponentFromIndex(i);
        softBody.loggedWait = false;
        if (softBody.categoryBits != softBody.loadedCategoryBits || softBody.maskBits != softBody.loadedMaskBits){
            applySoftBody3DFilter(softBody);
        }
    }
    auto ragdolls3d = scene->getComponentArray<Ragdoll3DComponent>();
    for (size_t i = 0; i < ragdolls3d->size(); i++){
        Ragdoll3DComponent& ragdoll = ragdolls3d->getComponentFromIndex(i);
        ragdoll.loggedWait = false;
        if (ragdoll.categoryBits != ragdoll.loadedCategoryBits || ragdoll.maskBits != ragdoll.loadedMaskBits){
            applyRagdoll3DFilter(ragdoll);
        }
    }

    auto vehicles3d = scene->getComponentArray<Vehicle3DComponent>();
    for (size_t i = 0; i < vehicles3d->size(); i++){
        vehicles3d->getComponentFromIndex(i).loggedWait = false;
    }

    auto characters3d = scene->getComponentArray<Character3DComponent>();
    for (size_t i = 0; i < characters3d->size(); i++){
        Entity entity = characters3d->getEntity(i);
        if (needsCharacterLoad3D(entity, characters3d->getComponentFromIndex(i))){
            loadCharacter3D(entity);
        }
        // a load runs scripts too, and its ground is found again
        Character3DComponent* character = scene->findComponent<Character3DComponent>(entity);
        if (character && (character->categoryBits != character->loadedCategoryBits || character->maskBits != character->loadedMaskBits)){
            applyCharacter3DFilter(*character, true);
        }else if (character && nearLayerChange3D(*character)){
            refreshCharacter3DContacts(character->character);
        }
    }

    // once all are in place
    activationListener3D->dispatchActivations();
#endif
}

void PhysicsSystem::destroy(){

}

void PhysicsSystem::update(double dt){
    // Variable-timestep update: physics intentionally does no work here.
    // All deterministic stepping happens in fixedUpdate(), driven by Engine's accumulator.
    (void)dt;

#ifdef DORIAX_PHYSICS_2D
    // a paused scene being restored drops the bodies of its old pose
    if (paused){
        auto ragdolls2d = scene->getComponentArray<Ragdoll2DComponent>();
        for (int i = 0; i < ragdolls2d->size(); i++){
            Ragdoll2DComponent& ragdoll = ragdolls2d->getComponentFromIndex(i);
            if (ragdoll.needReloadRagdoll && ragdoll.loaded){
                destroyRagdoll2D(ragdoll);
            }
        }
    }
#endif

#ifdef DORIAX_PHYSICS_3D
    // a paused scene being restored gets its meshes back
    if (paused){
        auto softBodies3d = scene->getComponentArray<SoftBody3DComponent>();
        for (int i = 0; i < softBodies3d->size(); i++){
            SoftBody3DComponent& softBody = softBodies3d->getComponentFromIndex(i);
            if (softBody.needReloadSoftBody && !softBody.body.IsInvalid()){
                destroySoftBody3D(softBodies3d->getEntity(i), softBody);
            }
        }

        auto ragdolls3d = scene->getComponentArray<Ragdoll3DComponent>();
        for (int i = 0; i < ragdolls3d->size(); i++){
            Ragdoll3DComponent& ragdoll = ragdolls3d->getComponentFromIndex(i);
            if (ragdoll.needReloadRagdoll && ragdoll.ragdoll){
                destroyRagdoll3D(ragdoll);
            }
        }
    }
#endif
}

// What scripts push in fixed steps without a world step would add up
void PhysicsSystem::clearForces(){
#ifdef DORIAX_PHYSICS_2D
    auto bodies2d = scene->getComponentArray<Body2DComponent>();
    for (size_t i = 0; i < bodies2d->size(); i++){
        const Body2DComponent& body = bodies2d->getComponentFromIndex(i);
        if (b2Body_IsValid(body.body)){
            b2Body_ClearForces(body.body);
        }
    }
#endif

#ifdef DORIAX_PHYSICS_3D
    if (!world3DReady){
        return;
    }
    JPH::BodyIDVector active;
    world3D.GetActiveBodies(JPH::EBodyType::RigidBody, active);
    for (const JPH::BodyID& id : active){
        JPH::BodyLockWrite lock(getBodyLockInterface3D(), id);
        if (lock.Succeeded() && lock.GetBody().IsDynamic()){
            lock.GetBody().ResetForce();
            lock.GetBody().ResetTorque();
        }
    }
#endif
}

void PhysicsSystem::fixedUpdate(double dt){
    if (paused) {
        return;
    }

    const float timeScale = scene->getTimeScale();
    if (timeScale == 0.0f){
        clearForces();
        return;
    }

    const float fixedStep = (float)dt * timeScale;
    // a longer step is split, to stay as exact
    const int stepSplit = (int)std::ceil(std::min(timeScale, 16.0f));

#ifdef DORIAX_PHYSICS_2D
	auto bodies2d = scene->getComponentArray<Body2DComponent>();
	auto characters2d = scene->getComponentArray<Character2DComponent>();
	// characters query the world, also without bodies
	if (characters2d->size() > 0){
		ensureWorld2D();
	}

	for (int i = 0; i < bodies2d->size(); i++){
		Body2DComponent& body = bodies2d->getComponentFromIndex(i);
		Entity entity = bodies2d->getEntity(i);
		Signature signature = scene->getSignature(entity);

        if (!b2Body_IsValid(body.body) || body.needReloadBody || body.needUpdateShapes || entityWorldScale2D(scene, entity) != body.loadedScale){
            loadBody2D(entity);
        }

        if (b2Body_IsValid(body.body)){
            updateBody2DPosition(signature, entity, body, fixedStep);

            body.newBody = false;
        }
    }
    auto joints2d = scene->getComponentArray<Joint2DComponent>();
    for (int i = 0; i < joints2d->size(); i++){
        Joint2DComponent& joint = joints2d->getComponentFromIndex(i);
        Entity entity = joints2d->getEntity(i);

        // Box2D ties a mouse joint only to bodyA, its target body follows bodyB here
        if (joint.type == Joint2DType::MOUSE && b2Joint_IsValid(joint.joint)){
            Body2DComponent* bodyB = scene->findComponent<Body2DComponent>(joint.bodyB);
            if (!bodyB || !b2Body_IsValid(bodyB->body)){
                destroyJoint2D(joint);
            }else if (b2Body_IsEnabled(bodyB->body) != b2Body_IsEnabled(joint.targetBody)){
                if (b2Body_IsEnabled(bodyB->body)){
                    b2Body_Enable(joint.targetBody);
                }else{
                    b2Body_Disable(joint.targetBody);
                }
            }
        }

        if (joint.needUpdateJoint || !b2Joint_IsValid(joint.joint)){
            if (loadJoint2D(entity, joint)){
                joint.needUpdateJoint = false;
            }
        }
        if (joint.needUpdateMotor){
            updateJointMotor2D(joint);
        }
        // Box2D limits are soft, a strong motor pushes through them
        if (joint.motorEnabled && joint.limitsEnabled && b2Joint_IsValid(joint.joint)){
            keepMotorInLimits2D(joint, fixedStep);
        }
    }

    auto ragdolls2d = scene->getComponentArray<Ragdoll2DComponent>();
    for (int i = 0; i < ragdolls2d->size(); i++){
        updateRagdoll2D(ragdolls2d->getEntity(i), ragdolls2d->getComponentFromIndex(i), fixedStep);
    }

    // With no 2D bodies the world was never created (lazy): skip all Box2D stepping/events.
    if (b2World_IsValid(world2D)){
        if (bodies2d->size() > 0 || ragdolls2d->size() > 0){
            // bodies and shapes are synced, once a step whatever the substeps
            if (scene->isWind2DEnabled()){
                applySceneWind2D();
            }

            int32_t subSteps = 4 * stepSplit;
            steppingWorld2D = true;
            b2World_Step(world2D, fixedStep, subSteps);
            steppingWorld2D = false;
            flushPendingDestroys2D();

            std::vector<char> placed;
            for (int i = 0; i < ragdolls2d->size(); i++){
                closeRagdollJoints2D(ragdolls2d->getComponentFromIndex(i), placed);
            }
        }

        b2BodyEvents events = b2World_GetBodyEvents(world2D);
        for (int i = 0; i < events.moveCount; ++i){
            const b2BodyMoveEvent* event = events.moveEvents + i;

            // the step's events can name an entity destroyed during it
            Entity entity = reinterpret_cast<uintptr_t>(event->userData);

            Body2DComponent* body = scene->findComponent<Body2DComponent>(entity);
            // a ragdoll part on a bone is not the bone's own Body2D
            if (!body || !B2_ID_EQUALS(event->bodyId, body->body)){
                continue;
            }
            // a following body is on its way to the Transform, the last step of the frame puts it there
            const bool followingPosition = body->followingPosition;
            const bool followingRotation = body->followingRotation;
            if ((followingPosition || followingRotation) && Engine::getFixedStepsLeft() == 1){
                updateBody2DPosition(scene->getSignature(entity), entity, *body);
            }

            updateTransformFromBody2D(entity, *body, 1.0f, !followingPosition, !followingRotation);
        }

        // where the bodies are now, outside the locked step
        for (size_t i = 0; i < characters2d->size(); i++){
            updateCharacter2D(characters2d->getEntity(i), characters2d->getComponentFromIndex(i), fixedStep);
        }

        Box2DAux::manageEvents(scene, world2D);
    }
#endif

#ifdef DORIAX_PHYSICS_3D
    auto bodies3d = scene->getComponentArray<Body3DComponent>();

	shapesLoading3D = false;
	for (int i = 0; i < bodies3d->size(); i++){
		Body3DComponent& body = bodies3d->getComponentFromIndex(i);
		Entity entity = bodies3d->getEntity(i);
		Signature signature = scene->getSignature(entity);

        if (body.body.IsInvalid() || body.needReloadBody || body.needUpdateShapes || entityWorldScale(scene, entity) != body.loadedScale){
            loadBody3D(entity);
        }

        if (!body.body.IsInvalid()){
            if (body.categoryBits != body.loadedCategoryBits || body.maskBits != body.loadedMaskBits){
                applyBody3DFilter(body);
            }
            updateBody3DPosition(signature, entity, body, fixedStep);

            body.newBody = false;
        }
    }
    auto joints3d = scene->getComponentArray<Joint3DComponent>();
    for (int i = 0; i < joints3d->size(); i++){
        Joint3DComponent& joint = joints3d->getComponentFromIndex(i);
        Entity entity = joints3d->getEntity(i);

        if (joint.needUpdateJoint || !joint.joint){
            if (loadJoint3D(entity, joint)){
                joint.needUpdateJoint = false;
            }
        }
        if (joint.needUpdateMotor){
            updateJointMotor3D(joint);
        }
    }

    // changed filters, before the characters meet them
    auto softBodies3d = scene->getComponentArray<SoftBody3DComponent>();
    for (int i = 0; i < softBodies3d->size(); i++){
        SoftBody3DComponent& softBody = softBodies3d->getComponentFromIndex(i);
        if (softBody.categoryBits != softBody.loadedCategoryBits || softBody.maskBits != softBody.loadedMaskBits){
            applySoftBody3DFilter(softBody);
        }
    }
    auto ragdolls3d = scene->getComponentArray<Ragdoll3DComponent>();
    for (int i = 0; i < ragdolls3d->size(); i++){
        Ragdoll3DComponent& ragdoll = ragdolls3d->getComponentFromIndex(i);
        if (ragdoll.categoryBits != ragdoll.loadedCategoryBits || ragdoll.maskBits != ragdoll.loadedMaskBits){
            applyRagdoll3DFilter(ragdoll);
        }
    }

    // or bodies fall through a ground still loading with the scene
    if (shapesLoading3D && SceneManager::isLoading()){
        for (int i = 0; i < bodies3d->size(); i++){
            // platform moves of each step would add up
            updateBody3DPosition(scene->getSignature(bodies3d->getEntity(i)), bodies3d->getEntity(i), bodies3d->getComponentFromIndex(i));
        }
        clearForces();
        return;
    }

    // before the step, like the bodies they push and stand on
    auto characters3d = scene->getComponentArray<Character3DComponent>();
    for (int i = 0; i < characters3d->size(); i++){
        Entity entity = characters3d->getEntity(i);

        if (needsCharacterLoad3D(entity, characters3d->getComponentFromIndex(i))){
            loadCharacter3D(entity);
        }

        // a load runs scripts too
        Character3DComponent* character = scene->findComponent<Character3DComponent>(entity);
        if (character && character->character){
            updateCharacter3D(entity, fixedStep);
        }
    }
    // after all moved, a setter's contact and the step's are one
    characterListener3D->dispatchContacts();

    for (int i = 0; i < softBodies3d->size(); i++){
        Entity entity = softBodies3d->getEntity(i);

        if (needsSoftBodyLoad3D(entity, softBodies3d->getComponentFromIndex(i))){
            loadSoftBody3D(entity);
        }

        SoftBody3DComponent& softBody = softBodies3d->getComponentFromIndex(i);
        if (!softBody.body.IsInvalid()){
            updateSoftBody3D(entity, softBody, fixedStep);
        }
    }

    for (int i = 0; i < ragdolls3d->size(); i++){
        Entity entity = ragdolls3d->getEntity(i);
        Ragdoll3DComponent& ragdoll = ragdolls3d->getComponentFromIndex(i);

        // one that failed is tried again at another scale
        resolveWorldPose(scene, entity);
        const bool changed = entityWorldScale(scene, entity) != ragdoll.loadedScale || (ragdoll.ragdoll && ragdollBonesChanged(scene, entity, ragdoll));
        if (ragdoll.needReloadRagdoll || changed){
            loadRagdoll3D(entity);
        }

        if (ragdoll.ragdoll){
            updateRagdoll3D(entity, ragdoll, fixedStep);
        }
    }

    auto vehicles3d = scene->getComponentArray<Vehicle3DComponent>();
    if (!pendingWake3D.empty()){
        std::vector<JPH::AABox> wake;
        wake.swap(pendingWake3D);
        // any layer, what rested there may have left it out
        for (const JPH::AABox& bounds : wake){
            getBodyInterface3D().ActivateBodiesInAABox(bounds, JPH::BroadPhaseLayerFilter(), JPH::ObjectLayerFilter());
            // the body of a vehicle is above what its wheels rest on
            for (int i = 0; i < vehicles3d->size(); i++){
                const Vehicle3DComponent& vehicle = vehicles3d->getComponentFromIndex(i);
                auto rests = [&](const Vehicle3DWheel& wheel){ return wheel.ground != NULL_ENTITY && bounds.Contains(toJoltVector(wheel.contactPosition)); };
                if (vehicle.vehicle && std::any_of(vehicle.wheels.begin(), vehicle.wheels.end(), rests)){
                    getBodyInterface3D().ActivateBody(vehicle.vehicle->GetVehicleBody()->GetID());
                }
            }
        }
    }

    if (world3DReady && (bodies3d->size() > 0 || softBodies3d->size() > 0 || ragdolls3d->size() > 0 || vehicles3d->size() > 0)){
		applyBuoyancy3D(fixedStep);
		for (int i = 0; i < vehicles3d->size(); i++){
			const Entity entity = vehicles3d->getEntity(i);
			Vehicle3DComponent& vehicle = vehicles3d->getComponentFromIndex(i);
			if (loadVehicle3D(entity)){
				updateVehicle3D(vehicle, scene->getComponent<Body3DComponent>(entity), fixedStep);
			}else{
				vehicle.speed = 0.0f;
				vehicle.gear = 0;
				vehicle.rpm = 0.0f;
				for (Vehicle3DWheel& wheel : vehicle.wheels){
					wheel.ground = NULL_ENTITY;
					wheel.slip = 0.0f;
				}
			}
		}

		const int cCollisionSteps = stepSplit;
		collisionStep3D = fixedStep / cCollisionSteps;

		// Clears the flag and drains the teardown queue from the destructor, so a C++
		// subscriber throwing out of a callback leaves neither behind.
		struct StepScope {
			PhysicsSystem* system;
			explicit StepScope(PhysicsSystem* s): system(s) { s->steppingWorld3D = true; }
			~StepScope() { system->steppingWorld3D = false; system->flushPendingDestroys3D(); }
		};

		const unsigned int activeBodies = world3D.GetNumActiveBodies(JPH::EBodyType::RigidBody) +
			world3D.GetNumActiveBodies(JPH::EBodyType::SoftBody) * SOFT_BODY_COST;
		JPH::JobSystem* stepJobs = (activeBodies < MIN_BODIES_FOR_WORKERS) ? &sharedPhysicsSmallJobSystem() : job_system;

		StepScope stepScope(this);
		JPH::EPhysicsUpdateError stepErrors = world3D.Update(fixedStep, cCollisionSteps, temp_allocator, stepJobs);
		// past the limits Jolt drops contacts
		if (stepErrors != JPH::EPhysicsUpdateError::None && !warnedStepErrors3D){
			warnedStepErrors3D = true;
			Log::warn("Too many 3D contacts, some were ignored (MAX_BODY_PAIRS_3D, MAX_CONTACT_CONSTRAINTS_3D)");
		}
	}else{
		// characters queued outside a step
		flushPendingDestroys3D();
	}

	for (int i = 0; i < bodies3d->size(); i++){
		Body3DComponent& body = bodies3d->getComponentFromIndex(i);
		Entity entity = bodies3d->getEntity(i);
		Signature signature = scene->getSignature(entity);

        // a following body is on its way to the Transform, the last step of the frame puts it there
        const bool followingPosition = body.followingPosition;
        const bool followingRotation = body.followingRotation;
        if ((followingPosition || followingRotation) && Engine::getFixedStepsLeft() == 1){
            updateBody3DPosition(signature, entity, body);
        }

        updateTransformFromBody3D(entity, body, 1.0f, !followingPosition, !followingRotation);
        // one made before the step has been stepped
        if (!body.body.IsInvalid()){
            body.newBody = false;
        }
    }

    for (int i = 0; i < vehicles3d->size(); i++){
        Vehicle3DComponent& vehicle = vehicles3d->getComponentFromIndex(i);
        if (vehicle.vehicle){
            readVehicle3D(vehicle, fixedStep);
            if (!interpolation){
                updateVehicle3DWheels(vehicle, 1.0f);
            }
        }
    }

    for (int i = 0; i < softBodies3d->size(); i++){
        SoftBody3DComponent& softBody = softBodies3d->getComponentFromIndex(i);
        if (softBody.body.IsInvalid()){
            continue;
        }

        readSoftBody3D(softBody);
        // one put on its skin starts there
        if (softBody.hardSkin){
            softBody.previousPositions = softBody.positions;
            softBody.hardSkin = false;
        }
        if (!interpolation && Engine::getFixedStepsLeft() == 1){
            updateSoftBody3DMesh(softBodies3d->getEntity(i), softBody, 1.0f);
        }
    }

    for (int i = 0; i < ragdolls3d->size(); i++){
        Ragdoll3DComponent& ragdoll = ragdolls3d->getComponentFromIndex(i);
        if (ragdoll.ragdoll){
            readRagdoll3D(ragdoll);
        }
    }

    // what woke or slept since the last step, nothing is held here
    activationListener3D->dispatchActivations();
#endif
}

// input events and the editor move entities between frames, physics would write over them
void PhysicsSystem::resolveMovedTransforms(bool onlyChildren){
    if (paused){
        return;
    }

    RenderSystem* render = scene->getSystem<RenderSystem>().get();
    auto resolve = [&](auto components){
        for (size_t i = 0; i < components->size(); i++){
            Entity entity = components->getEntity(i);
            Transform* transform = scene->findComponent<Transform>(entity);
            if (transform && (!onlyChildren || transform->parent != NULL_ENTITY)){
                render->updateTransformChain(entity);
            }
        }
    };

#ifdef DORIAX_PHYSICS_2D
    resolve(scene->getComponentArray<Body2DComponent>());
    resolve(scene->getComponentArray<Character2DComponent>());
#endif

#ifdef DORIAX_PHYSICS_3D
    resolve(scene->getComponentArray<Body3DComponent>());
    resolve(scene->getComponentArray<Character3DComponent>());
#endif
}

void PhysicsSystem::resolvePlacedParents(Entity entity, bool position, bool rotation){
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!transform || transform->parent == NULL_ENTITY){
        return;
    }

    if (Engine::isInFixedUpdate()){
        PlacedParts& parts = placedBodies[entity];
        parts.position |= position;
        parts.rotation |= rotation;
    }else{
        resolveWorldPose(scene, transform->parent);
    }
}

void PhysicsSystem::settlePlacedBodies(double alpha){
    for (const auto& placed : placedBodies){
        settlePlacedBody(placed.first, (float)alpha);
    }
    placedBodies.clear();
}

void PhysicsSystem::settlePlacedBody(Entity entity, float alpha){
    Transform* transform = scene->findComponent<Transform>(entity);
    if (!transform || transform->parent == NULL_ENTITY){
        return;
    }

    // a parent may have been put too
    settlePlacedBody(transform->parent, alpha);
    auto it = placedBodies.find(entity);
    if (it == placedBodies.end()){
        return;
    }
    const PlacedParts parts = it->second;
    it->second = PlacedParts();
    resolveWorldPose(scene, transform->parent);

#ifdef DORIAX_PHYSICS_2D
    if (Body2DComponent* body = scene->findComponent<Body2DComponent>(entity)){
        updateTransformFromBody2D(entity, *body, alpha, parts.position, parts.rotation);
    }
    Character2DComponent* character2d = scene->findComponent<Character2DComponent>(entity);
    if (character2d && transform->worldPosition == character2d->syncedPosition){
        updateTransformFromCharacter2D(entity, *character2d, alpha);
    }
#endif

#ifdef DORIAX_PHYSICS_3D
    if (Body3DComponent* body = scene->findComponent<Body3DComponent>(entity)){
        updateTransformFromBody3D(entity, *body, alpha, parts.position, parts.rotation);
    }
    Character3DComponent* character3d = scene->findComponent<Character3DComponent>(entity);
    if (character3d && transform->worldPosition == character3d->syncedPosition){
        updateTransformFromCharacter3D(entity, *character3d, alpha);
    }
#endif
}

void PhysicsSystem::interpolate(double alpha){
    if (paused || !interpolation || scene->getTimeScale() == 0.0f){
        return;
    }

#ifdef DORIAX_PHYSICS_2D
    auto bodies2d = scene->getComponentArray<Body2DComponent>();
    for (size_t i = 0; i < bodies2d->size(); i++){
        Body2DComponent& body = bodies2d->getComponentFromIndex(i);
        Entity entity = bodies2d->getEntity(i);
        Transform* transform = scene->findComponent<Transform>(entity);

        // a script's change waits for the step, the rest is drawn on
        if (body.type != BodyType::STATIC && transform){
            updateTransformFromBody2D(entity, body, (float)alpha, !movedXY(*transform, body), transform->worldRotation == body.syncedRotation);
        }
    }

    auto characters2d = scene->getComponentArray<Character2DComponent>();
    for (size_t i = 0; i < characters2d->size(); i++){
        Character2DComponent& character = characters2d->getComponentFromIndex(i);
        Entity entity = characters2d->getEntity(i);
        Transform* transform = scene->findComponent<Transform>(entity);

        if (transform && transform->worldPosition.x == character.syncedPosition.x && transform->worldPosition.y == character.syncedPosition.y){
            updateTransformFromCharacter2D(entity, character, (float)alpha);
        }
    }
#endif

#ifdef DORIAX_PHYSICS_3D
    auto bodies3d = scene->getComponentArray<Body3DComponent>();
    for (size_t i = 0; i < bodies3d->size(); i++){
        Body3DComponent& body = bodies3d->getComponentFromIndex(i);
        Entity entity = bodies3d->getEntity(i);
        Transform* transform = scene->findComponent<Transform>(entity);

        if (body.type != BodyType::STATIC && transform){
            updateTransformFromBody3D(entity, body, (float)alpha, transform->worldPosition == body.syncedPosition, transform->worldRotation == body.syncedRotation);
        }
    }

    auto characters3d = scene->getComponentArray<Character3DComponent>();
    for (size_t i = 0; i < characters3d->size(); i++){
        Character3DComponent& character = characters3d->getComponentFromIndex(i);
        Entity entity = characters3d->getEntity(i);
        Transform* transform = scene->findComponent<Transform>(entity);

        if (transform && transform->worldPosition == character.syncedPosition){
            updateTransformFromCharacter3D(entity, character, (float)alpha);
        }
    }

    auto vehicles3d = scene->getComponentArray<Vehicle3DComponent>();
    for (size_t i = 0; i < vehicles3d->size(); i++){
        updateVehicle3DWheels(vehicles3d->getComponentFromIndex(i), (float)alpha);
    }

    // ragdolls draw their bones after the animation
    interpolationAlpha3D = (float)alpha;

    auto softBodies3d = scene->getComponentArray<SoftBody3DComponent>();
    for (size_t i = 0; i < softBodies3d->size(); i++){
        SoftBody3DComponent& softBody = softBodies3d->getComponentFromIndex(i);
        if (!softBody.body.IsInvalid()){
            updateSoftBody3DMesh(softBodies3d->getEntity(i), softBody, (float)alpha);
        }
    }
#endif
}

void PhysicsSystem::draw(){

}

void PhysicsSystem::onComponentAdded(Entity entity, ComponentId componentId) {

}

void PhysicsSystem::onComponentRemoved(Entity entity, ComponentId componentId) {
#ifdef DORIAX_PHYSICS_2D
	if (componentId == scene->getComponentId<Body2DComponent>()) {
		Body2DComponent& body2d = scene->getComponent<Body2DComponent>(entity);
		destroyBody2D(body2d);
	} else if (componentId == scene->getComponentId<Joint2DComponent>()) {
		Joint2DComponent& joint2d = scene->getComponent<Joint2DComponent>(entity);
		destroyJoint2D(joint2d);
	} else if (componentId == scene->getComponentId<Ragdoll2DComponent>()) {
		destroyRagdoll2D(scene->getComponent<Ragdoll2DComponent>(entity));
	} else if (componentId == scene->getComponentId<Transform>()) {
		// a bone gone: rebuilt without it, its id may be reused
		auto ragdolls2d = scene->getComponentArray<Ragdoll2DComponent>();
		for (int i = 0; i < ragdolls2d->size(); i++) {
			Ragdoll2DComponent& ragdoll = ragdolls2d->getComponentFromIndex(i);
			for (Ragdoll2DBody& body : ragdoll.bodies) {
				if (body.entity == entity) {
					body.entity = NULL_ENTITY;
					ragdoll.needReloadRagdoll = true;
				}
			}
			std::vector<Ragdoll2DImpulse>& pushes = ragdoll.pendingImpulses;
			pushes.erase(std::remove_if(pushes.begin(), pushes.end(), [entity](const Ragdoll2DImpulse& push){ return push.bone == entity; }), pushes.end());
		}
	} else if (componentId == scene->getComponentId<TilemapComponent>()) {
		// boxes built from these tiles go with them
		if (Body2DComponent* body2d = scene->findComponent<Body2DComponent>(entity)) {
			body2d->needUpdateShapes = true;
		}
	}
#endif
#ifdef DORIAX_PHYSICS_3D
	if (componentId == scene->getComponentId<Body3DComponent>()) {
		Body3DComponent& body3d = scene->getComponent<Body3DComponent>(entity);
		destroyBody3D(body3d);
		warnedNonNormalizedRotations.erase(entity);
		reportedInvalidRotations.erase(entity);
	} else if (componentId == scene->getComponentId<Joint3DComponent>()) {
		Joint3DComponent& joint3d = scene->getComponent<Joint3DComponent>(entity);
		destroyJoint3D(joint3d);
	} else if (componentId == scene->getComponentId<Character3DComponent>()) {
		Character3DComponent& character3d = scene->getComponent<Character3DComponent>(entity);
		destroyCharacter3D(character3d);
	} else if (componentId == scene->getComponentId<SoftBody3DComponent>()) {
		SoftBody3DComponent& softBody3d = scene->getComponent<SoftBody3DComponent>(entity);
		destroySoftBody3D(entity, softBody3d);
	} else if (componentId == scene->getComponentId<Ragdoll3DComponent>()) {
		Ragdoll3DComponent& ragdoll3d = scene->getComponent<Ragdoll3DComponent>(entity);
		destroyRagdoll3D(ragdoll3d);
	} else if (componentId == scene->getComponentId<Vehicle3DComponent>()) {
		Vehicle3DComponent& vehicle3d = scene->getComponent<Vehicle3DComponent>(entity);
		destroyVehicle3D(vehicle3d);
		setVehicle3DWheels(entity, vehicle3d, {});
	}
#endif
}

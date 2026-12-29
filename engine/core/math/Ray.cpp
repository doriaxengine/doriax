// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Ray.h"

#include "Scene.h"
#include "component/MeshComponent.h"
#ifdef DORIAX_PHYSICS_2D
#include "object/physics/Body2D.h"
#include "util/Box2DAux.h"
#endif
#ifdef DORIAX_PHYSICS_3D
#include "object/physics/Body3D.h"
#include "util/JoltPhysicsAux.h"
#endif
#include <algorithm>
#include <stdlib.h>

using namespace doriax;


const RayReturn Ray::NO_HIT( {false, -1, Vector3::ZERO, Vector3::ZERO, NULL_ENTITY, 0} );

Ray::Ray(){

}

Ray::Ray(const Ray &ray) noexcept{
    (*this) = ray;
}

Ray::Ray(Vector3 origin, Vector3 direction){
    this->origin = origin;
    this->direction = direction;
}

Ray& Ray::operator=(const Ray &r) noexcept{

    this->origin = r.origin;
    this->direction = r.direction;

    return *this;
}

Vector3 Ray::operator*(float t){
    return getPoint(t);
}

void Ray::setOrigin(Vector3 origin){
    this->origin = origin;
}

Vector3 Ray::getOrigin() const{
    return origin;
}

void Ray::setDirection(Vector3 direction){
    this->direction = direction;
}

Vector3 Ray::getDirection() const{
    return direction;
}

Vector3 Ray::getPoint(float distance) const{
    return Vector3(origin + (direction * distance));
}

RayReturn Ray::intersects(const Plane& plane) const{
    float denom = plane.normal.dotProduct(getDirection());

    if (abs(denom) < std::numeric_limits<float>::epsilon()) {
        // when plane is parallel
        return NO_HIT;
    }else{
        float nom = plane.normal.dotProduct(getOrigin()) + plane.d;
        float dist = -(nom/denom);
        if ((dist >= 0) && (dist <= 1)) // anything beyond this length will not be a hit
            return {true, dist, getPoint(dist), plane.normal, NULL_ENTITY, 0};
    }

    return NO_HIT;
}

RayReturn Ray::intersects(const AABB& box) const{

    if (box.isNull()) return NO_HIT;
    if (box.isInfinite()) return NO_HIT;

    float lowt = 0.0f;
    float t;
    bool hit = false;
    Vector3 hitpoint;
    Vector3 normal;
    const Vector3& min = box.getMinimum();
    const Vector3& max = box.getMaximum();
    const Vector3& rayorig = getOrigin();
    const Vector3& raydir = getDirection();

    // inside box
    if ( rayorig > min && rayorig < max ) {
        return {true, 0, getPoint(0), Vector3::ZERO, NULL_ENTITY, 0};
    }

    // Min x
    if (rayorig.x <= min.x && raydir.x > 0) {
        t = (min.x - rayorig.x) / raydir.x;

        hitpoint = rayorig + raydir * t;
        if (hitpoint.y >= min.y && hitpoint.y <= max.y && hitpoint.z >= min.z && hitpoint.z <= max.z && (!hit || t < lowt)) {
            hit = true;
            lowt = t;
            normal = Vector3(-1, 0, 0);
        }
    }
    // Max x
    if (rayorig.x >= max.x && raydir.x < 0) {
        t = (max.x - rayorig.x) / raydir.x;

        hitpoint = rayorig + raydir * t;
        if (hitpoint.y >= min.y && hitpoint.y <= max.y && hitpoint.z >= min.z && hitpoint.z <= max.z && (!hit || t < lowt)) {
            hit = true;
            lowt = t;
            normal = Vector3(1, 0, 0);
        }
    }
    // Min y
    if (rayorig.y <= min.y && raydir.y > 0) {
        t = (min.y - rayorig.y) / raydir.y;

        hitpoint = rayorig + raydir * t;
        if (hitpoint.x >= min.x && hitpoint.x <= max.x && hitpoint.z >= min.z && hitpoint.z <= max.z && (!hit || t < lowt)) {
            hit = true;
            lowt = t;
            normal = Vector3(0, -1, 0);
        }
    }
    // Max y
    if (rayorig.y >= max.y && raydir.y < 0) {
        t = (max.y - rayorig.y) / raydir.y;

        hitpoint = rayorig + raydir * t;
        if (hitpoint.x >= min.x && hitpoint.x <= max.x && hitpoint.z >= min.z && hitpoint.z <= max.z && (!hit || t < lowt)) {
            hit = true;
            lowt = t;
            normal = Vector3(0, 1, 0);
        }
    }
    // Min z
    if (rayorig.z <= min.z && raydir.z > 0) {
        t = (min.z - rayorig.z) / raydir.z;

        hitpoint = rayorig + raydir * t;
        if (hitpoint.x >= min.x && hitpoint.x <= max.x && hitpoint.y >= min.y && hitpoint.y <= max.y && (!hit || t < lowt)) {
            hit = true;
            lowt = t;
            normal = Vector3(0, 0, -1);
        }
    }
    // Max z
    if (rayorig.z >= max.z && raydir.z < 0) {
        t = (max.z - rayorig.z) / raydir.z;

        hitpoint = rayorig + raydir * t;
        if (hitpoint.x >= min.x && hitpoint.x <= max.x && hitpoint.y >= min.y && hitpoint.y <= max.y && (!hit || t < lowt)) {
            hit = true;
            lowt = t;
            normal = Vector3(0, 0, 1);
        }
    }

    if (hit)
        if ((lowt >= 0) && (lowt <= 1)){ // anything beyond this length will not be a hit
            return {true, lowt, getPoint(lowt), normal, NULL_ENTITY, 0};
        }

    return NO_HIT;
}

RayReturn Ray::intersects(const OBB& obb) const{

    if (obb.isNull()) return NO_HIT;
    if (obb.isInfinite()) return NO_HIT;

    // First transform the ray into the OBB's local space
    Vector3 localOrigin = origin - obb.getCenter();

    // Get the OBB axes
    Vector3 dirX = obb.getAxisX();
    Vector3 dirY = obb.getAxisY();
    Vector3 dirZ = obb.getAxisZ();

    // Convert ray origin and direction to OBB space
    Vector3 obbSpaceOrigin(
        localOrigin.dotProduct(dirX),
        localOrigin.dotProduct(dirY),
        localOrigin.dotProduct(dirZ)
    );

    Vector3 obbSpaceDirection(
        direction.dotProduct(dirX),
        direction.dotProduct(dirY),
        direction.dotProduct(dirZ)
    );

    // Now we can treat it as an AABB intersection test in the OBB's local space
    Vector3 halfExtents = obb.getHalfExtents();
    Vector3 min = -halfExtents;
    Vector3 max = halfExtents;

    // Ray-AABB intersection algorithm (slab method)
    float tmin = -std::numeric_limits<float>::infinity();
    float tmax = std::numeric_limits<float>::infinity();

    // Track the axes of the entry and exit faces
    int minAxis = -1;
    int maxAxis = -1;

    // Check intersection with each pair of planes
    for (int i = 0; i < 3; ++i) {
        if (std::abs(obbSpaceDirection[i]) < 1e-6f) {
            // Ray is parallel to the slab, check if ray origin is inside slab
            if (obbSpaceOrigin[i] < min[i] || obbSpaceOrigin[i] > max[i]) {
                return NO_HIT;
            }
        } else {
            // Compute intersection with the planes
            float ood = 1.0f / obbSpaceDirection[i];
            float t1 = (min[i] - obbSpaceOrigin[i]) * ood;
            float t2 = (max[i] - obbSpaceOrigin[i]) * ood;

            // Make t1 the intersection with the near plane, t2 with far plane
            if (t1 > t2) {
                std::swap(t1, t2);
            }

            // Update tmin and tmax
            if (t1 > tmin) {
                tmin = t1;
                minAxis = i;
            }
            if (t2 < tmax) {
                tmax = t2;
                maxAxis = i;
            }

            // Exit early if no intersection
            if (tmin > tmax) {
                return NO_HIT;
            }
        }
    }

    // If tmax < 0, the ray is intersecting the OBB but the whole OBB is behind the ray origin
    if (tmax < 0) {
        return NO_HIT;
    }

    // If tmin < 0, the ray origin is inside the OBB, use tmax and the exit normal
    const bool exiting = tmin < 0;
    float t = exiting ? tmax : tmin;
    if (t > 1.0f) { // Beyond the ray length
        return NO_HIT;
    }

    // Calculate the hit point in world space
    Vector3 hitPoint = getPoint(t);

    // Determine the normal in OBB space, along the ray only when it exits
    const int hitAxis = exiting ? maxAxis : minAxis;
    Vector3 obbNormal = Vector3::ZERO;
    obbNormal[hitAxis] = ((obbSpaceDirection[hitAxis] > 0) == exiting) ? 1 : -1;

    // Transform the normal back to world space
    Vector3 worldNormal = (
        obbNormal.x * dirX +
        obbNormal.y * dirY +
        obbNormal.z * dirZ
    );
    worldNormal.normalize();

    return {true, t, hitPoint, worldNormal, NULL_ENTITY, 0};
}

RayReturn Ray::intersects(const Sphere& sphere) const{
    Vector3 rayorig = origin - sphere.center;
    float radius = sphere.radius;

    // discard inside sphere
    //if (rayorig.squaredLength() <= radius*radius && discardInside){
    //    return {true, 0, Vector3::ZERO, Vector3::ZERO, NULL_ENTITY, 0};
    //}

    float a = direction.dotProduct(direction);
    float b = 2 * rayorig.dotProduct(direction);
    float c = rayorig.dotProduct(rayorig) - radius * radius;

    // determinant
    float d = (b * b) - (4 * a * c);
    if (d >= 0){
        float t = ( -b - sqrt(d) ) / (2 * a);
        if (t < 0){
            t = ( -b + sqrt(d) ) / (2 * a);
        }
        if (!(t >= 0 && t <= 1)){ // also NaN, from a zero direction
            return NO_HIT;
        }

        Vector3 point = getPoint(t);
        Vector3 normal = (point - sphere.center).normalize();

        return {true, t, point, normal, NULL_ENTITY, 0};
    }

    return NO_HIT;
}

#ifdef DORIAX_PHYSICS_2D
RayReturn Ray::intersects(const Body2D& body) const{
    Body2DComponent& bodycomp = body.getComponent<Body2DComponent>();

    if (!b2Body_IsValid(bodycomp.body)){
        return NO_HIT;
    }

    float ptmScale = body.getPointsToMeterScale();

    Vector3 end = origin + direction;
    b2Vec2 bOrigin = {origin.x / ptmScale, origin.y / ptmScale};
    b2Vec2 bEnd = {end.x / ptmScale, end.y / ptmScale};

    b2Vec2 translation = b2Sub(bEnd, bOrigin);

    const int shapesCount = b2Body_GetShapeCount(bodycomp.body);
    if (shapesCount == 0){
        return NO_HIT;
    }
    std::vector<b2ShapeId> shapeIds(shapesCount);
    int returnCount = b2Body_GetShapes(bodycomp.body, &shapeIds.front(), shapesCount);

    float closestFraction = FLT_MAX;
    b2Vec2 intersectionPoint = {0, 0};
    b2Vec2 intersectionNormal = {0, 0};
    size_t shapeIndex = 0;
    for (int i = 0; i < returnCount; ++i){
        b2ShapeId shapeid = shapeIds[i];
        b2WorldCastOutput castOutput = b2Shape_CastRay(shapeid, bOrigin, translation);

        if (castOutput.hit && !Box2DAux::startsInside(castOutput.normal) && castOutput.fraction < closestFraction){
            closestFraction = castOutput.fraction;
            intersectionPoint = castOutput.point;
            intersectionNormal = castOutput.normal;
            shapeIndex = reinterpret_cast<size_t>(b2Shape_GetUserData(shapeid));
        }
    }

    if (closestFraction >= 0 && closestFraction <= 1){
        Vector3 point = Vector3(intersectionPoint.x * ptmScale, intersectionPoint.y * ptmScale, 0);
        Vector3 normal = Vector3(intersectionNormal.x, intersectionNormal.y, 0);

        return {true, closestFraction, point, normal, body.getEntity(), shapeIndex};
    }

    return NO_HIT;
}

RayReturn Ray::intersects(const Body2D& body, size_t shape) const{
    Body2DComponent& bodycomp = body.getComponent<Body2DComponent>();

    if (shape >= bodycomp.numShapes || !b2Shape_IsValid(bodycomp.shapes[shape].shape)){
        return NO_HIT;
    }

    float ptmScale = body.getPointsToMeterScale();

    Vector3 end = origin + direction;
    b2Vec2 bOrigin = {origin.x / ptmScale, origin.y / ptmScale};
    b2Vec2 bEnd = {end.x / ptmScale, end.y / ptmScale};

    b2Vec2 translation = b2Sub(bEnd, bOrigin);

    b2ShapeId shapeid = bodycomp.shapes[shape].shape;
    b2WorldCastOutput castOutput = b2Shape_CastRay(shapeid, bOrigin, translation);

    if (castOutput.hit && !Box2DAux::startsInside(castOutput.normal)){
        Vector3 point = Vector3(castOutput.point.x * ptmScale, castOutput.point.y * ptmScale, 0);
        Vector3 normal = Vector3(castOutput.normal.x, castOutput.normal.y, 0);

        return {true, castOutput.fraction, point, normal, body.getEntity(), shape};
    }

    return NO_HIT;
}
#endif

#ifdef DORIAX_PHYSICS_3D
RayReturn Ray::intersects(const Body3D& body) const{
    Body3DComponent& bodycomp = body.getComponent<Body3DComponent>();
    std::shared_ptr<PhysicsSystem> physicsSystem = body.getScene()->getSystem<PhysicsSystem>();

    if (!bodycomp.body.IsInvalid()){
        JPH::RRayCast ray(JPH::RVec3(origin.x, origin.y, origin.z), JPH::Vec3(direction.x, direction.y, direction.z));
        JPH::RayCastResult hit;

        const JPH::TransformedShape bodyShape = physicsSystem->getBodyInterface3D().GetTransformedShape(bodycomp.body);

        if (bodyShape.CastRay(ray, hit)){
            JPH::Vec3 normal = bodyShape.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, ray.GetPointOnRay(hit.mFraction));

            size_t shapeIndex = bodyShape.mShape->GetSubShapeUserData(hit.mSubShapeID2);

            return {true, hit.mFraction, getPoint(hit.mFraction), Vector3(normal.GetX(), normal.GetY(), normal.GetZ()), body.getEntity(), shapeIndex};
        }
    }

    return NO_HIT;
}

RayReturn Ray::intersects(const Body3D& body, size_t shape) const{
    Body3DComponent& bodycomp = body.getComponent<Body3DComponent>();
    std::shared_ptr<PhysicsSystem> physicsSystem = body.getScene()->getSystem<PhysicsSystem>();

    // a shape added since the body was built has nothing to hit yet
    if (!bodycomp.body.IsInvalid() && shape < bodycomp.numShapes && bodycomp.shapes[shape].shape){
        JPH::RRayCast ray(JPH::RVec3(origin.x, origin.y, origin.z), JPH::Vec3(direction.x, direction.y, direction.z));
        JPH::RayCastResult hit;

        JPH::RVec3 bodyPosition;
        JPH::Quat bodyRotation;
        physicsSystem->getBodyInterface3D().GetPositionAndRotation(bodycomp.body, bodyPosition, bodyRotation);

        const Shape3D& shapeData = bodycomp.shapes[shape];
        const Vector3 position = shapeData.position * bodycomp.loadedScale;
        const JPH::Quat rotation = physicsSystem->toValidatedJoltRotation(shapeData.rotation, body.getEntity(), static_cast<int>(shape));
        JPH::TransformedShape bodyShape(bodyPosition, bodyRotation, shapeData.shape, bodycomp.body);
        bodyShape.SetWorldTransform(bodyPosition + bodyRotation * JPH::Vec3(position.x, position.y, position.z), bodyRotation * rotation, JPH::Vec3::sOne());

        if (bodyShape.CastRay(ray, hit)){
            JPH::Vec3 normal = bodyShape.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, ray.GetPointOnRay(hit.mFraction));

            return {true, hit.mFraction, getPoint(hit.mFraction), Vector3(normal.GetX(), normal.GetY(), normal.GetZ()), body.getEntity(), shape};
        }
    }

    return NO_HIT;
}
#endif

RayReturn Ray::intersects(Scene* scene, RayFilter raytest) const{
    return intersects(scene, raytest, false);
}

RayReturn Ray::intersects(Scene* scene, RayFilter raytest, bool onlyStatic) const{
    return intersects(scene, raytest, onlyStatic, (uint16_t)~0u, (uint16_t)~0u);
}

RayReturn Ray::intersects(Scene* scene, RayFilter raytest, uint16_t categoryBits, uint16_t maskBits) const{
    return intersects(scene, raytest, false, categoryBits, maskBits);
}

RayReturn Ray::intersects(Scene* scene, RayFilter raytest, Entity ignoreEntity) const{
    const std::vector<Entity> ignoreEntities{ignoreEntity};
    return intersects(scene, raytest, false, (uint16_t)~0u, (uint16_t)~0u, &ignoreEntities);
}

RayReturn Ray::intersects(Scene* scene, RayFilter raytest, const std::vector<Entity>& ignoreEntities) const{
    return intersects(scene, raytest, false, (uint16_t)~0u, (uint16_t)~0u, &ignoreEntities);
}

RayReturn Ray::intersects(Scene* scene, RayFilter raytest, bool onlyStatic, uint16_t categoryBits, uint16_t maskBits) const{
    return intersects(scene, raytest, onlyStatic, categoryBits, maskBits, nullptr);
}

RayReturn Ray::intersects(Scene* scene, RayFilter raytest, bool onlyStatic, uint16_t categoryBits, uint16_t maskBits, Entity ignoreEntity) const{
    const std::vector<Entity> ignoreEntities{ignoreEntity};
    return intersects(scene, raytest, onlyStatic, categoryBits, maskBits, &ignoreEntities);
}

RayReturn Ray::intersects(Scene* scene, RayFilter raytest, bool onlyStatic, uint16_t categoryBits, uint16_t maskBits, const std::vector<Entity>& ignoreEntities) const{
    return intersects(scene, raytest, onlyStatic, categoryBits, maskBits, &ignoreEntities);
}

RayReturn Ray::intersects(Scene* scene, RayFilter raytest, bool onlyStatic, uint16_t categoryBits, uint16_t maskBits, const std::vector<Entity>* ignoreEntities) const{
    if (raytest == RayFilter::BOUNDS){
        RayReturn closest = NO_HIT;
        auto meshes = scene->getComponentArray<MeshComponent>();

        for (size_t i = 0; i < meshes->size(); i++){
            Entity entity = meshes->getEntity(i);
            if (ignoreEntities && std::find(ignoreEntities->begin(), ignoreEntities->end(), entity) != ignoreEntities->end()){
                continue;
            }

            RayReturn hit = intersects(meshes->getComponentFromIndex(i).worldAABB);
            if (hit && (!closest || hit.distance < closest.distance)){
                hit.body = entity;
                closest = hit;
            }
        }
        return closest;
    }

#ifdef DORIAX_PHYSICS_2D
    if (raytest == RayFilter::BODY_2D){

        b2WorldId world = scene->getSystem<PhysicsSystem>()->getWorld2D();

        // The Box2D world is created lazily; with no 2D bodies in the scene there is nothing to hit.
        if (!b2World_IsValid(world)){
            return {false, 0, Vector3(0,0,0), Vector3(0,0,0), NULL_ENTITY, 0};
        }

        // Box2D locks the world during a step
        if (scene->getSystem<PhysicsSystem>()->isSteppingWorld2D()){
            Log::error("Cannot cast a 2D ray while the physics world is stepping");
            return {false, 0, Vector3(0,0,0), Vector3(0,0,0), NULL_ENTITY, 0};
        }

        float ptmScale = scene->getSystem<PhysicsSystem>()->getPointsToMeterScale2D();

        Vector3 end = origin + direction;
        b2Vec2 bOrigin = {origin.x / ptmScale, origin.y / ptmScale};
        b2Vec2 bEnd = {end.x / ptmScale, end.y / ptmScale};

        b2Vec2 translation = b2Sub(bEnd, bOrigin);

        b2QueryFilter filter;
        filter.categoryBits = categoryBits;
        filter.maskBits = maskBits;

        std::vector<Box2DWorldRayCastOutput> outputs;

        Box2DWorldRayCastContext context = {&outputs, onlyStatic, ignoreEntities};

        b2World_CastRay(world, bOrigin, translation, filter, Box2DAux::CastCallback, &context);

        float closestFraction = FLT_MAX;
        b2Vec2 intersectionPoint = {0, 0};
        b2Vec2 intersectionNormal = {0, 0};
        Entity entity = NULL_ENTITY;
        size_t shapeIndex = 0;
        for (size_t i = 0; i < outputs.size(); i++){
                if ( outputs[i].fraction < closestFraction ) {
                    closestFraction = outputs[i].fraction;
                    intersectionPoint = outputs[i].point;
                    intersectionNormal = outputs[i].normal;
                    entity = reinterpret_cast<uintptr_t>(b2Body_GetUserData(outputs[i].bodyId));
                    shapeIndex = reinterpret_cast<size_t>(b2Shape_GetUserData(outputs[i].shapeId));
                }
        }

        if (closestFraction >= 0 && closestFraction <= 1){
            Vector3 point = Vector3(intersectionPoint.x * ptmScale, intersectionPoint.y * ptmScale, 0);
            Vector3 normal = Vector3(intersectionNormal.x, intersectionNormal.y, 0);

            return {true, closestFraction, point, normal, entity, shapeIndex};
        }

    }
#endif

#ifdef DORIAX_PHYSICS_3D
    if (raytest == RayFilter::BODY_3D){

        std::shared_ptr<PhysicsSystem> physicsSystem = scene->getSystem<PhysicsSystem>();
        // no world, nothing to hit
        JPH::PhysicsSystem* world = physicsSystem->hasWorld3D() ? physicsSystem->getWorld3D() : nullptr;

        if (world){
            JPH::RayCast ray(JPH::Vec3(origin.x, origin.y, origin.z), JPH::Vec3(direction.x, direction.y, direction.z));
            JPH::RayCastResult hit;

            JPH::ObjectLayer objectLayer = getObjectLayer3D(categoryBits, maskBits);

            if (physicsSystem->getNarrowPhaseQuery3D().CastRay(JPH::RRayCast(ray), hit, { }, world->GetDefaultLayerFilter(objectLayer), OnlyStaticBodyFilter(onlyStatic, ignoreEntities))){
                JPH::Vec3 normal;
                Entity entity = NULL_ENTITY;
                size_t shapeIndex = 0;
                JPH::BodyLockRead lock(physicsSystem->getBodyLockInterface3D(), hit.mBodyID);
                if (lock.Succeeded()){
                    const JPH::Body &hit_body = lock.GetBody();
                    normal = hit_body.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, ray.GetPointOnRay(hit.mFraction));
                    entity = hit_body.GetUserData();
                    shapeIndex = hit_body.GetShape()->GetSubShapeUserData(hit.mSubShapeID2);
                }

                return {true, hit.mFraction, getPoint(hit.mFraction), Vector3(normal.GetX(), normal.GetY(), normal.GetZ()), entity, shapeIndex};
            }
        }

    }
#endif

    return NO_HIT;
}

#ifdef DORIAX_PHYSICS_3D
RayReturn Ray::intersects(Scene* scene, uint8_t broadPhaseLayer3D) const{
    return intersects(scene, broadPhaseLayer3D, (uint16_t)~0u, (uint16_t)~0u);
}

RayReturn Ray::intersects(Scene* scene, uint8_t broadPhaseLayer3D, uint16_t categoryBits, uint16_t maskBits) const{
    return intersects(scene, broadPhaseLayer3D, categoryBits, maskBits, nullptr);
}

RayReturn Ray::intersects(Scene* scene, uint8_t broadPhaseLayer3D, Entity ignoreEntity) const{
    const std::vector<Entity> ignoreEntities{ignoreEntity};
    return intersects(scene, broadPhaseLayer3D, (uint16_t)~0u, (uint16_t)~0u, &ignoreEntities);
}

RayReturn Ray::intersects(Scene* scene, uint8_t broadPhaseLayer3D, const std::vector<Entity>& ignoreEntities) const{
    return intersects(scene, broadPhaseLayer3D, (uint16_t)~0u, (uint16_t)~0u, &ignoreEntities);
}

RayReturn Ray::intersects(Scene* scene, uint8_t broadPhaseLayer3D, uint16_t categoryBits, uint16_t maskBits, Entity ignoreEntity) const{
    const std::vector<Entity> ignoreEntities{ignoreEntity};
    return intersects(scene, broadPhaseLayer3D, categoryBits, maskBits, &ignoreEntities);
}

RayReturn Ray::intersects(Scene* scene, uint8_t broadPhaseLayer3D, uint16_t categoryBits, uint16_t maskBits, const std::vector<Entity>& ignoreEntities) const{
    return intersects(scene, broadPhaseLayer3D, categoryBits, maskBits, &ignoreEntities);
}

RayReturn Ray::intersects(Scene* scene, uint8_t broadPhaseLayer3D, uint16_t categoryBits, uint16_t maskBits, const std::vector<Entity>* ignoreEntities) const{
    std::shared_ptr<PhysicsSystem> physicsSystem = scene->getSystem<PhysicsSystem>();
    JPH::PhysicsSystem* world = physicsSystem->hasWorld3D() ? physicsSystem->getWorld3D() : nullptr;

    if (world && broadPhaseLayer3D < MAX_BROADPHASELAYER_3D){
        JPH::RayCast ray(JPH::Vec3(origin.x, origin.y, origin.z), JPH::Vec3(direction.x, direction.y, direction.z));
        JPH::RayCastResult hit;

        JPH::ObjectLayer objectLayer = getObjectLayer3D(categoryBits, maskBits);

        if (physicsSystem->getNarrowPhaseQuery3D().CastRay(JPH::RRayCast(ray), hit, JPH::SpecifiedBroadPhaseLayerFilter(JPH::BroadPhaseLayer(broadPhaseLayer3D)), world->GetDefaultLayerFilter(objectLayer), OnlyStaticBodyFilter(false, ignoreEntities))){
            JPH::Vec3 normal;
            Entity entity = NULL_ENTITY;
            size_t shapeIndex = 0;

            JPH::BodyLockRead lock(physicsSystem->getBodyLockInterface3D(), hit.mBodyID);
            if (lock.Succeeded()){
                const JPH::Body &hit_body = lock.GetBody();
                normal = hit_body.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, ray.GetPointOnRay(hit.mFraction));
                entity = hit_body.GetUserData();
                shapeIndex = hit_body.GetShape()->GetSubShapeUserData(hit.mSubShapeID2);
            }

            return {true, hit.mFraction, getPoint(hit.mFraction), Vector3(normal.GetX(), normal.GetY(), normal.GetZ()), entity, shapeIndex};
        }
    }

    return NO_HIT;
}
#endif

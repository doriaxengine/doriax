// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef PHYSICSSYSTEM_H
#define PHYSICSSYSTEM_H

#include "SubSystem.h"
#include "math/Vector2.h"
#include "math/Vector3.h"
#include "math/Vector4.h"
#include "math/Quaternion.h"
#include "math/Rect.h"
#include "component/TilemapComponent.h"
#ifdef DORIAX_PHYSICS_2D
#include "component/Body2DComponent.h"
#include "component/Joint2DComponent.h"
#include "component/Ragdoll2DComponent.h"
#include "component/Character2DComponent.h"
#include "object/physics/Contact2D.h"
#include "object/physics/Manifold2D.h"
#include "box2d/box2d.h"
#endif

#ifdef DORIAX_PHYSICS_3D
#include "object/physics/Body3D.h"
#include "object/physics/CollideShapeResult3D.h"
#include "object/physics/Contact3D.h"
#include "component/Character3DComponent.h"
#include "component/Ragdoll3DComponent.h"
#include "component/SoftBody3DComponent.h"
#include "component/Vehicle3DComponent.h"
#include "Jolt/Jolt.h"
#include "Jolt/Core/JobSystemThreadPool.h"
#include "Jolt/Physics/Body/MotionQuality.h"
#include "Jolt/Physics/PhysicsSystem.h"
#include "Jolt/Physics/Collision/BroadPhase/BroadPhaseLayerInterfaceMask.h"
#include "Jolt/Physics/Collision/BroadPhase/ObjectVsBroadPhaseLayerFilterMask.h"
#include "Jolt/Physics/Collision/ObjectLayerPairFilterMask.h"
#endif

#include <cstdint>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

namespace doriax{

	struct JoltCallbackScope;
	class JoltActivationListener;
	class JoltCharacterCollision;
	class JoltCharacterListener;
	class JoltContactListener;
	class JoltSoftBodyContactListener;
	

	class DORIAX_API PhysicsSystem : public SubSystem {
		friend struct JoltCallbackScope;

	private:
		Vector2 gravity2D;
		Vector3 gravity3D;

		bool interpolation = true;

		// parts of the bodies put in this fixed step
		struct PlacedParts{
			bool position = false;
			bool rotation = false;
		};
		std::map<Entity, PlacedParts> placedBodies;

		void settlePlacedBody(Entity entity, float alpha);

		void logRetry(bool& logged, Entity entity, const std::string& message);

#ifdef DORIAX_PHYSICS_2D
		b2WorldId world2D;
		float pointsToMeterScale2D;
		bool steppingWorld2D = false;

		// Handles a teardown could not release while stepping.
		std::vector<b2BodyId> pendingBodyDestroy2D;
		std::vector<b2JointId> pendingJointDestroy2D;

		void flushPendingDestroys2D();
		bool prepareJoint2D(Joint2DComponent& joint, Entity bodyA, Entity bodyB);
#endif
#ifdef DORIAX_PHYSICS_3D
		bool lock3DBodies;
		bool world3DReady = false;
		bool steppingWorld3D = false;
		bool warnedStepErrors3D = false;
		float collisionStep3D = 0.0f; // s, the impulses of Jolt are of the last one
		bool shapesLoading3D = false; // of a body in this step
		// in a Jolt callback that may hold bodies: what changes the world waits
		bool insideCallback3D = false;

		void flushPendingDestroys3D();
		bool prepareJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB);
		bool loadKeptJoint3D(Joint3DComponent& joint);
		bool useLockedInterfaces3D() const;

		JoltActivationListener* activationListener3D;
		JoltCharacterCollision* characterCollision3D;
		JoltCharacterListener* characterListener3D;
		JoltContactListener* contactListener3D;
		JoltSoftBodyContactListener* softBodyListener3D;

        // Process-wide singletons shared by every scene; not owned here.
        JPH::TempAllocator* temp_allocator;
        JPH::JobSystemThreadPool* job_system;

		JPH::PhysicsSystem world3D;

		// Handles a teardown could not release while stepping. After world3D so they are
		// destroyed first, releasing while the world they belong to is still alive.
		std::vector<JPH::BodyID> pendingBodyDestroy3D;
		std::vector<JPH::Ref<JPH::TwoBodyConstraint>> pendingJointDestroy3D;
		std::vector<JPH::CharacterVirtual*> pendingCharacterDestroy3D;
		std::vector<JPH::Ragdoll*> pendingRagdollDestroy3D;
		std::vector<JPH::Ref<JPH::VehicleConstraint>> pendingVehicleDestroy3D;
		// around filter changes, woken before the next step
		std::vector<JPH::AABox> pendingWake3D;
		std::vector<JPH::Ragdoll*> ragdolls3D;
		JPH::CollisionGroup::GroupID nextRagdollGroup3D = 1;
		float interpolationAlpha3D = 1.0f;

		JPH::BroadPhaseLayerInterfaceMask* broad_phase_layer_interface;
		JPH::ObjectVsBroadPhaseLayerFilterMask* object_vs_broadphase_layer_filter;
		JPH::ObjectLayerPairFilterMask* object_vs_object_layer_filter;

		std::unordered_set<Entity> warnedNonNormalizedRotations;
		std::unordered_set<Entity> reportedInvalidRotations;
#endif

		void clearForces();

#ifdef DORIAX_PHYSICS_2D
		void ensureWorld2D();
		// the scene wind on bodies affected by it, right before the step
		void applySceneWind2D();
		// opposite the scene gravity, +Y without one
		b2Vec2 getCharacter2DUp() const;
		// in meters at the entity scale, false when it cannot be moved
		bool getCharacter2DCapsule(Entity entity, Character2DComponent& character, b2Capsule& capsule);
		// what holds it up; wasOnGround keeps a ground it moves away from, sampleVelocity reads its body's
		void findCharacter2DGround(Entity entity, Character2DComponent& character, bool wasOnGround, bool sampleVelocity = false);
		void updateCharacter2D(Entity entity, Character2DComponent& character, float stepTime);
		void updateTransformFromCharacter2D(Entity entity, Character2DComponent& character, float alpha);
		void updateBody2DPosition(Signature signature, Entity entity, Body2DComponent& body, float stepTime = 0.0f);
		bool loadJoint2D(Entity entity, Joint2DComponent& joint);
		bool syncBody2DShapes(Entity entity, Body2DComponent& body);
		static Vector2 absScale2D(const Vector2& scale);
		static float maxScaleXY(const Vector2& scale);
#endif
#ifdef DORIAX_PHYSICS_3D
		// at the first 3D use, its pools take about 12 MB
		void ensureWorld3D();
		void updateBody3DPosition(Signature signature, Entity entity, Body3DComponent& body, float stepTime = 0.0f);
		// wakes what may start or stop touching it
		void setObjectLayer3D(JPH::BodyID id, JPH::ObjectLayer layer);
		void applyBuoyancy3D(float dt);
		bool loadJoint3D(Entity entity, Joint3DComponent& joint);
		bool syncBody3DShapes(Entity entity, Body3DComponent& body);
		bool isShapeSourceLoading(Entity entity, const Shape3D& shapeData) const;
		bool createShape3DForIndex(Entity entity, Body3DComponent& body, size_t index, std::string& error);

		bool createGenericJoltBody(Entity entity, Body3DComponent& body, JPH::ShapeRefC shape);

		JPH::ShapeRefC createCharacterShape3D(Entity entity, float height, float radius, float size);
		// contacts under it hold the character up, a ramp it walks always does
		JPH::Plane getCharacter3DSupportingVolume(const Character3DComponent& character, float radius, const Vector3& scale, float padding);
		void refreshCharacter3DContacts(JPH::CharacterVirtual* character);
		bool nearLayerChange3D(const Character3DComponent& character) const;
		void updateCharacter3D(Entity entity, float stepTime);
		// not built yet, asked again, or failed at another scale
		bool needsCharacterLoad3D(Entity entity, const Character3DComponent& character);

		void updateVehicle3D(Vehicle3DComponent& vehicle, const Body3DComponent& body, float stepTime);
		void readVehicle3D(Vehicle3DComponent& vehicle, float stepTime);
		void updateVehicle3DWheels(Vehicle3DComponent& vehicle, float alpha);
		void setVehicle3DWheels(Entity entity, Vehicle3DComponent& vehicle, const std::vector<Vehicle3DWheel>& wheels);

		bool needsSoftBodyLoad3D(Entity entity, const SoftBody3DComponent& softBody);
		void updateSoftBody3D(Entity entity, SoftBody3DComponent& softBody, float stepTime);
		void applyWind3D(Entity entity, SoftBody3DComponent& softBody, float stepTime);
		void readSoftBody3D(SoftBody3DComponent& softBody);
		void updateSoftBody3DMesh(Entity entity, SoftBody3DComponent& softBody, float alpha);

		void updateRagdoll3D(Entity entity, Ragdoll3DComponent& ragdoll, float stepTime);
		void readRagdoll3D(Ragdoll3DComponent& ragdoll);
		void applyRagdoll3DMode(Ragdoll3DComponent& ragdoll);

		static Vector3 absScale(const Vector3& scale);
		static float maxScaleXZ(const Vector3& scale);
		static float maxScaleXYZ(const Vector3& scale);
#endif

	public:
		PhysicsSystem(Scene* scene);
		virtual ~PhysicsSystem();

		Vector2 getGravity2D() const;
		void setGravity2D(Vector2 gravity);
		void setGravity2D(float x, float y);

		Vector3 getGravity3D() const;
		void setGravity3D(Vector3 gravity);
		void setGravity3D(float x, float y, float z);

		// sets both 2D (x, y) and 3D worlds
		Vector3 getGravity() const;
		void setGravity(Vector3 gravity);
		void setGravity(float x, float y);
		void setGravity(float x, float y, float z);

		void clearSubscriptions();
		// Removes the event callbacks with the substring in their tag
		void removeSubscriptionsByTag(const std::string& substring);

		// Draws bodies between their last two fixed steps, so they move smoothly at any frame rate
		void setInterpolation(bool interpolation);
		bool isInterpolation() const;

#ifdef DORIAX_PHYSICS_2D
		float getPointsToMeterScale2D() const;
		void setPointsToMeterScale2D(float pointsToMeterScale2D);

		// True inside preSolve2D and shouldCollide2D. Box2D locks the world for the whole
		// step, so a body can only be read then. Other changes are refused or wait for it.
		bool isSteppingWorld2D() const;

		// pushes shapes facing the position, impulsePerLength is per metre of their outline
		void explode2D(Vector2 position, float radius, float falloff, float impulsePerLength);
		void explode2D(Vector2 position, float radius, float falloff, float impulsePerLength, uint16_t maskBits);

		// wind in m/s for the next step, on one shape or all with shapeIndex -1; false if not finite
		bool applyWind2D(const Body2DComponent& body, int shapeIndex, b2Vec2 wind, float drag, float lift, bool wake);
#endif

#ifdef DORIAX_PHYSICS_3D
        void setLock3DBodies(bool lock3DBodies);
        bool isLock3DBodies() const;

        // Everything reaching a Jolt body goes through these: during a step the locking
        // variants deadlock, as the calling thread already holds the locks. Queries take
        // body locks of their own, so a ray cast needs the no-lock one too.
        JPH::BodyInterface& getBodyInterface3D();
        const JPH::BodyLockInterface& getBodyLockInterface3D();
        const JPH::NarrowPhaseQuery& getNarrowPhaseQuery3D();

        // True inside a contact or collision callback. Jolt keeps the broad
        // phase and the constraint list locked for the whole step, so a body or joint
        // cannot be created then (refused, retried next update) and teardown is queued.
        bool isSteppingWorld3D() const;
        // false until the first 3D body, character, ragdoll or world access
        bool hasWorld3D() const;

		static JPH::EMotionQuality getBody3DMotionQualityToJolt(Body3DMotionQuality motionQuality);
#endif

#ifdef DORIAX_PHYSICS_2D
		FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long)> beginContact2D;
		FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long)> endContact2D;
		FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long)> beginSensorContact2D;
		FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long)> endSensorContact2D;
		FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long, Vector2, Vector2, float)> hitContact2D;
		FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long, Manifold2D)> preSolve2D;

		FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long)> shouldCollide2D;
#endif

#ifdef DORIAX_PHYSICS_3D
		FunctionSubscribe<void(Body3D)> onBodyActivated3D;
		FunctionSubscribe<void(Body3D)> onBodyDeactivated3D;
		// each side is a Body3D or a Character3D, through its inner body
		FunctionSubscribe<void(Collider3D, Collider3D, Contact3D)> onContactAdded3D;
		FunctionSubscribe<void(Collider3D, Collider3D, Contact3D)> onContactPersisted3D;
		FunctionSubscribe<void(Collider3D, Collider3D, unsigned long, unsigned long)> onContactRemoved3D;

		FunctionSubscribe<bool(Collider3D, Collider3D, Vector3, CollideShapeResult3D)> shouldCollide3D;
#endif

#ifdef DORIAX_PHYSICS_2D
		void createBody2D(Entity entity);
		void removeBody2D(Entity entity);
		void createCharacter2D(Entity entity);
		void removeCharacter2D(Entity entity);
#endif

#ifdef DORIAX_PHYSICS_3D
		void createBody3D(Entity entity);
		void removeBody3D(Entity entity);
		void createCharacter3D(Entity entity);
		void removeCharacter3D(Entity entity);
		void createSoftBody3D(Entity entity);
		void removeSoftBody3D(Entity entity);
		void createVehicle3D(Entity entity);
		void removeVehicle3D(Entity entity);
		void createRagdoll3D(Entity entity);
		void removeRagdoll3D(Entity entity);
#endif

#ifdef DORIAX_PHYSICS_2D
		b2WorldId getWorld2D() const;
		b2BodyId getBody(Entity entity);

		bool loadBody2D(Entity entity);
		void loadAndPlaceBody2D(Entity entity);
		void destroyBody2D(Body2DComponent& body);

		// starts from its Transform and finds its ground
		bool loadCharacter2D(Entity entity);
		// teleports and finds its ground again at once
		void setCharacter2DPosition(Entity entity, Character2DComponent& character, Vector2 position);
		// with checkFit, false when the new capsule does not fit
		bool setCharacter2DShape(Entity entity, Character2DComponent& character, float height, float radius, bool checkFit);
		// points/s, one launched off the ground leaves it
		void setCharacter2DVelocity(Character2DComponent& character, Vector2 velocity);

		void createRagdoll2D(Entity entity);
		void removeRagdoll2D(Entity entity);
		bool loadRagdoll2D(Entity entity);
		void applyRagdoll2DMode(Ragdoll2DComponent& ragdoll);
		void destroyRagdoll2D(Ragdoll2DComponent& ragdoll);
		void updateRagdoll2D(Entity entity, Ragdoll2DComponent& ragdoll, float stepTime);
		// puts the animated pose back before the frame's animation
		void restoreRagdolls2D();
		// writes the simulated bones over the animated pose, once a frame
		void updateRagdolls2D();
		// a capsule along each 2D bone under the entity, shorter bones left out
		static std::vector<Ragdoll2DPart> generateRagdoll2DParts(Scene* scene, Entity entity, float minBoneSize = 0.0f);
		// a part's shape on its bone as Box2D builds it, in points
		static std::vector<Vector2> getRagdoll2DPartOutline(Scene* scene, Entity bone, const Ragdoll2DPart& part);
#endif

#ifdef DORIAX_PHYSICS_3D
		JPH::PhysicsSystem* getWorld3D();
		bool loadBody3D(Entity entity);
		void loadAndPlaceBody3D(Entity entity);
		void wakeRestingOn3D(JPH::BodyID id);
		void destroyBody3D(Body3DComponent& body);

		bool loadCharacter3D(Entity entity);
		void destroyCharacter3D(Character3DComponent& character);
		// teleports and finds its ground again at once
		void setCharacter3DPosition(Entity entity, Character3DComponent& character, Vector3 position);
		// with checkFit, false when the new capsule does not fit
		bool setCharacter3DShape(Entity entity, Character3DComponent& character, float height, float radius, bool checkFit);
		// applies maxSlopeAngle and supportAngle to a built character
		void updateCharacter3DSupport(Character3DComponent& character);

		// after its Body3D is loaded
		bool loadVehicle3D(Entity entity);
		void destroyVehicle3D(Vehicle3DComponent& vehicle);
		// the entities under it named as wheels, sized by their meshes; the front ones steer
		static std::vector<Vehicle3DAxle> findVehicle3DAxles(Scene* scene, Entity entity);
		// a box around it over its axles, as heavy as a car of its size
		static Shape3D fitVehicle3DBody(Scene* scene, Entity entity, const std::vector<Vehicle3DAxle>& axles);

		bool loadSoftBody3D(Entity entity);
		// gives the mesh its rest shape back
		void destroySoftBody3D(Entity entity, SoftBody3DComponent& softBody);
		// welded mesh vertices in world space, as pins count them
		static bool getSoftBody3DVertices(Scene* scene, Entity entity, std::vector<Vector3>& positions, std::vector<Vector3>* normals = nullptr);
		// keeps a closed mesh round, 0 for an open or skinned one
		static float getSoftBody3DBallPressure(Scene* scene, Entity entity, float mass);

		bool loadRagdoll3D(Entity entity);
		void destroyRagdoll3D(Ragdoll3DComponent& ragdoll);
		// switches a built ragdoll, after the step if one runs
		void setRagdoll3DMode(Ragdoll3DComponent& ragdoll, Ragdoll3DMode mode);
		// filter bits of a built one, after the step if one runs
		void applyBody3DFilter(Body3DComponent& body);
		void applyCharacter3DFilter(Character3DComponent& character, bool refresh = true);
		void applySoftBody3DFilter(SoftBody3DComponent& softBody);
		void applyRagdoll3DFilter(Ragdoll3DComponent& ragdoll);
		// gives the bones written last frame their animated pose back
		void restoreRagdolls3D();
		// writes the ragdoll pose over the animated bones
		void updateRagdolls3D();
		// parts fitted to each bone's skin, small bones join parents
		static std::vector<Ragdoll3DPart> generateRagdoll3DParts(Scene* scene, Entity entity, float minBoneSize);
#endif

		// Draws the body in its entity, alpha of the way from its pose before the last step.
		// The transform sync of the next step then does not undo a pose written to the body.
#ifdef DORIAX_PHYSICS_2D
		void updateTransformFromBody2D(Entity entity, Body2DComponent& body, float alpha, bool writePosition = true, bool writeRotation = true);
#endif
#ifdef DORIAX_PHYSICS_3D
		void updateTransformFromBody3D(Entity entity, Body3DComponent& body, float alpha, bool writePosition = true, bool writeRotation = true);
		void updateTransformFromCharacter3D(Entity entity, Character3DComponent& character, float alpha);
#endif

		// Geometry of the entity's meshes, or of its model's mesh nodes when it has none.
		// The signature changes with it, so what is built from it knows when to rebuild.
		static uint64_t getMeshSignature(Scene* scene, Entity entity);
		// in the entity's local space: planes xyz = outward normal and w = distance; needs 3D physics
		static bool getMeshConvexHull(Scene* scene, Entity entity, std::vector<Vector4>& planes, std::vector<Vector3>& points);
		// adds three corners each, moved by the matrix
		static void getMeshTriangles(Scene* scene, Entity entity, const Matrix4& matrix, std::vector<Vector3>& corners);
		// boxes of a tilemap shape source in local space, tiles that touch are merged
		static std::vector<Rect> getTilemapCollisionRects(const TilemapComponent& tilemap);

#ifdef DORIAX_PHYSICS_3D
		JPH::Quat toValidatedJoltRotation(const Quaternion& rotation, Entity entity, int shapeIndex);
#endif

#ifdef DORIAX_PHYSICS_2D
		int loadShape2D(Body2DComponent& body, void* shape, Shape2DType type);
		void destroyShape2D(Body2DComponent& body, size_t index);
#endif

#ifdef DORIAX_PHYSICS_3D
		int loadShape3D(Body3DComponent& body, const Vector3& position, const Quaternion& rotation, JPH::ShapeSettings* shapeSettings);
		void destroyShape3D(Body3DComponent& body, size_t index);
#endif

#ifdef DORIAX_PHYSICS_2D
		bool loadDistanceJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchorA, Vector2 anchorB, bool autoAnchors, bool rope);
		bool loadRevoluteJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchor);
		bool loadPrismaticJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchor, Vector2 axis);
		//bool loadPulleyJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 groundAnchorA, Vector2 groundAnchorB, Vector2 anchorA, Vector2 anchorB, Vector2 axis, float ratio);
		//bool loadGearJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Entity revoluteJoint, Entity prismaticJoint, float ratio);
		bool loadMouseJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 target);
		bool loadWheelJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchor, Vector2 axis);
		bool loadWeldJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB, Vector2 anchor);
		bool loadMotorJoint2D(Entity entity, Joint2DComponent& joint, Entity bodyA, Entity bodyB);
		void destroyJoint2D(Joint2DComponent& joint);
		void updateJointMotor2D(Joint2DComponent& joint);
		void keepMotorInLimits2D(Joint2DComponent& joint, float step);
		float getJointPosition2D(const Joint2DComponent& joint) const;
#endif

#ifdef DORIAX_PHYSICS_3D
		bool loadFixedJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB);
		bool loadDistanceJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchorA, Vector3 anchorB, bool autoAnchors);
		bool loadPointJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchor);
		bool loadHingeJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchor, Vector3 axis, Vector3 normal);
		bool loadConeJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchor, Vector3 twistAxis);
		bool loadPrismaticJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 sliderAxis, float limitsMin, float limitsMax);
		bool loadSwingTwistJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchor, Vector3 twistAxis, Vector3 planeAxis, float normalHalfConeAngle, float planeHalfConeAngle, float twistMinAngle, float twistMaxAngle);
		bool loadSixDOFJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchorA, Vector3 anchorB, Vector3 axisX, Vector3 axisY);
		bool loadPathJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, std::vector<Vector3> positions, std::vector<Vector3> tangents, std::vector<Vector3> normals, Vector3 pathPosition, bool isLooping);
		bool loadGearJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Entity hingeA, Entity hingeB, int numTeethGearA, int numTeethGearB);
		bool loadRackAndPinionJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Entity hinge, Entity slider, int numTeethRack, int numTeethGear, int rackLength);
		bool loadPulleyJoint3D(Joint3DComponent& joint, Entity bodyA, Entity bodyB, Vector3 anchorA, Vector3 anchorB, Vector3 fixedPointA, Vector3 fixedPointB);
		void destroyJoint3D(Joint3DComponent& joint);
		void updateJointMotor3D(Joint3DComponent& joint);
		float getJointPosition3D(const Joint3DComponent& joint) const;

		void addBroadPhaseLayer3D(uint8_t index, uint32_t groupsToInclude);
		void addBroadPhaseLayer3D(uint8_t index, uint32_t groupsToInclude, uint32_t groupsToExclude);
#endif

		void load() override;
		void draw() override;
		void destroy() override;
		void update(double dt) override;
		void fixedUpdate(double dt) override;
		// Called once per frame before the fixed steps, and between them for what has a parent
		void resolveMovedTransforms(bool onlyChildren = false);
		// Called once per frame after the fixed steps
		void interpolate(double alpha);
		// Parents of a body being put may have moved, in a fixed step they wait for its end
		void resolvePlacedParents(Entity entity, bool position, bool rotation);
		// Called after each fixed step, bodies put in it stay there under moved parents
		void settlePlacedBodies(double alpha);

		void onComponentAdded(Entity entity, ComponentId componentId) override;
		void onComponentRemoved(Entity entity, ComponentId componentId) override;
	};

}

#endif //PHYSICSSYSTEM_H

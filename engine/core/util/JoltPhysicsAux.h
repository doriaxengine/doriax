// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef JoltPhysicsAux_h
#define JoltPhysicsAux_h

#include "subsystem/PhysicsSystem.h"
#include "object/physics/Body3D.h"
#include "object/physics/CollideShapeResult3D.h"
#include "object/physics/Contact3D.h"

#include <mutex>

#include "Jolt/Jolt.h"

#include "Jolt/RegisterTypes.h"
#include "Jolt/Core/Factory.h"
#include "Jolt/Core/TempAllocator.h"
#include "Jolt/Core/JobSystemThreadPool.h"
#include "Jolt/Core/JobSystemSingleThreaded.h"
#include "Jolt/Physics/PhysicsSettings.h"
#include "Jolt/Physics/PhysicsSystem.h"

#include "Jolt/Physics/Body/BodyLockMulti.h"

#include "Jolt/Physics/Collision/RayCast.h"
#include "Jolt/Physics/Collision/CastResult.h"
#include "Jolt/Physics/Collision/CollideShape.h"
#include "Jolt/Physics/Collision/CollisionDispatch.h"
#include "Jolt/Physics/Collision/ShapeCast.h"
#include "Jolt/Geometry/RayAABox.h"

#include "Jolt/Physics/Collision/Shape/BoxShape.h"
#include "Jolt/Physics/Collision/Shape/SphereShape.h"
#include "Jolt/Physics/Collision/Shape/CapsuleShape.h"
#include "Jolt/Physics/Collision/Shape/TaperedCapsuleShape.h"
#include "Jolt/Physics/Collision/Shape/CylinderShape.h"
#include "Jolt/Physics/Collision/Shape/ConvexHullShape.h"
#include "Jolt/Physics/Collision/Shape/MeshShape.h"
#include "Jolt/Physics/Collision/Shape/HeightFieldShape.h"
#include "Jolt/Physics/Collision/Shape/StaticCompoundShape.h"
#include "Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h"
#include "Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h"

#include "Jolt/Physics/Collision/BroadPhase/BroadPhaseLayerInterfaceMask.h"
#include "Jolt/Physics/Collision/BroadPhase/ObjectVsBroadPhaseLayerFilterMask.h"
#include "Jolt/Physics/Collision/ObjectLayerPairFilterMask.h"

#include "Jolt/Physics/Body/BodyCreationSettings.h"
#include "Jolt/Physics/Body/BodyActivationListener.h"
#include "Jolt/Physics/Collision/GroupFilterTable.h"

#include "Jolt/Physics/Vehicle/VehicleCollisionTester.h"
#include "Jolt/Physics/Vehicle/VehicleConstraint.h"
#include "Jolt/Physics/Vehicle/WheeledVehicleController.h"

#include "Jolt/Physics/Constraints/FixedConstraint.h"
#include "Jolt/Physics/Constraints/DistanceConstraint.h"
#include "Jolt/Physics/Constraints/PointConstraint.h"
#include "Jolt/Physics/Constraints/HingeConstraint.h"
#include "Jolt/Physics/Constraints/ConeConstraint.h"
#include "Jolt/Physics/Constraints/SliderConstraint.h"
#include "Jolt/Physics/Constraints/SwingTwistConstraint.h"
#include "Jolt/Physics/Constraints/SixDOFConstraint.h"
#include "Jolt/Physics/Constraints/PathConstraint.h"
#include "Jolt/Physics/Constraints/PathConstraintPathHermite.h"
#include "Jolt/Physics/Constraints/GearConstraint.h"
#include "Jolt/Physics/Constraints/RackAndPinionConstraint.h"
#include "Jolt/Physics/Constraints/PulleyConstraint.h"

#include "Jolt/Physics/SoftBody/SoftBodyContactListener.h"
#include "Jolt/Physics/SoftBody/SoftBodyCreationSettings.h"
#include "Jolt/Physics/SoftBody/SoftBodyMotionProperties.h"
#include "Jolt/Physics/SoftBody/SoftBodySharedSettings.h"
#include "Jolt/Physics/Ragdoll/Ragdoll.h"
#include "Jolt/Skeleton/Skeleton.h"
#include "Jolt/Skeleton/SkeletonPose.h"

#include <algorithm>
#include <vector>

namespace doriax{

	// every bit is Jolt's invalid layer, stored as category 0, mask 1
	inline JPH::ObjectLayer getObjectLayer3D(uint16_t categoryBits, uint16_t maskBits){
		if (categoryBits == 0xFFFF && maskBits == 0xFFFF){
			return JPH::ObjectLayerPairFilterMask::sGetObjectLayer(0, 1);
		}
		// with no category it meets nothing, whatever its mask
		return JPH::ObjectLayerPairFilterMask::sGetObjectLayer(categoryBits, categoryBits ? maskBits : 0);
	}

	inline JPH::ObjectLayer readObjectLayer3D(JPH::ObjectLayer layer){
		return layer == JPH::ObjectLayerPairFilterMask::sGetObjectLayer(0, 1) ? JPH::ObjectLayerPairFilterMask::sGetObjectLayer(0xFFFF, 0xFFFF) : layer;
	}

	// Jolt's mask filters, with every bit read back
	class JoltObjectLayerPairFilter : public JPH::ObjectLayerPairFilterMask{
	public:
		virtual bool ShouldCollide(JPH::ObjectLayer inObject1, JPH::ObjectLayer inObject2) const override{
			return ObjectLayerPairFilterMask::ShouldCollide(readObjectLayer3D(inObject1), readObjectLayer3D(inObject2));
		}
	};

	class JoltBroadPhaseLayerInterface : public JPH::BroadPhaseLayerInterfaceMask{
	public:
		using BroadPhaseLayerInterfaceMask::BroadPhaseLayerInterfaceMask;

		virtual JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer inLayer) const override{
			return BroadPhaseLayerInterfaceMask::GetBroadPhaseLayer(readObjectLayer3D(inLayer));
		}
	};

	class JoltObjectVsBroadPhaseLayerFilter : public JPH::ObjectVsBroadPhaseLayerFilterMask{
	public:
		using ObjectVsBroadPhaseLayerFilterMask::ObjectVsBroadPhaseLayerFilterMask;

		virtual bool ShouldCollide(JPH::ObjectLayer inLayer1, JPH::BroadPhaseLayer inLayer2) const override{
			return ObjectVsBroadPhaseLayerFilterMask::ShouldCollide(readObjectLayer3D(inLayer1), inLayer2);
		}
	};

	class OnlyStaticBodyFilter : public JPH::BodyFilter{
	private:
		bool onlyStatic;
		const std::vector<Entity>* ignoreEntities = nullptr;

		bool isIgnored(Entity entity) const{
			if (!ignoreEntities){
				return false;
			}
			for (Entity ignored : *ignoreEntities){
				if (ignored != NULL_ENTITY && entity == ignored){
					return true;
				}
			}
			return false;
		}

	public:
		explicit OnlyStaticBodyFilter(const bool onlyStatic, const std::vector<Entity>* ignoreEntities = nullptr){
			this->onlyStatic = onlyStatic;
			this->ignoreEntities = ignoreEntities;
		}

		virtual bool ShouldCollideLocked(const JPH::Body &inBody) const override{
			if (onlyStatic && inBody.GetMotionType() != JPH::EMotionType::Static){
				return false;
			}
			if (isIgnored(static_cast<Entity>(inBody.GetUserData()))){
				return false;
			}
			return true;
		}
	};

	// Jolt calls listeners from its worker threads, but scripts run one at a time
	inline std::recursive_mutex joltCallbackMutex;

	// a script run while Jolt may hold bodies; restores the flag even when it throws
	struct JoltCallbackScope {
		PhysicsSystem* system;
		bool previous;
		explicit JoltCallbackScope(PhysicsSystem* s): system(s), previous(s->insideCallback3D) { s->insideCallback3D = true; }
		~JoltCallbackScope() { system->insideCallback3D = previous; }
	};

	// the body of a Body3D
	inline bool isBody3D(Scene* scene, const JPH::BodyID& id, Entity entity){
		Body3DComponent* body = scene->findComponent<Body3DComponent>(entity);
		return body && body->body == id;
	}

	// slower than 1 cm/s it stands, as eased input never reaches zero
	inline bool isCharacterStanding3D(const Character3DComponent& character){
		return JPH::Vec3(character.moveVelocity.x, 0.0f, character.moveVelocity.z).IsNearZero(1.0e-4f);
	}

	// the inner body of a character, on an entity that is not a Body3D
	inline bool isCharacterBody3D(Scene* scene, const JPH::BodyID& id, Entity entity){
		Character3DComponent* character = scene->findComponent<Character3DComponent>(entity);
		return character && character->character && character->character->GetInnerBodyID() == id && !scene->findComponent<Body3DComponent>(entity);
	}

	// the entity itself or one under it
	inline bool isEntityOrChild3D(Scene* scene, Entity entity, Entity owner){
		while (entity != NULL_ENTITY){
			if (entity == owner){
				return true;
			}
			Transform* transform = scene->findComponent<Transform>(entity);
			entity = transform ? transform->parent : NULL_ENTITY;
		}
		return false;
	}

	inline bool isRagdollBody3D(Scene* scene, const JPH::BodyID& id, Entity entity);

	// the character a body is the inner body of, if any
	inline Entity innerBodyCharacter3D(Scene* scene, const JPH::Body& body){
		if (!body.IsKinematic()){
			return NULL_ENTITY;
		}
		const Entity entity = static_cast<Entity>(body.GetUserData());
		Character3DComponent* character = scene->findComponent<Character3DComponent>(entity);
		const bool inner = character && character->character && character->character->GetInnerBodyID() == body.GetID();
		return inner ? entity : NULL_ENTITY;
	}

	// a character's inner body and a part of its own ragdoll
	inline bool isOwnRagdollContact3D(Scene* scene, const JPH::Body& inner, const JPH::Body& other){
		const Entity entity = innerBodyCharacter3D(scene, inner);
		if (entity == NULL_ENTITY){
			return false;
		}
		const Entity part = static_cast<Entity>(other.GetUserData());
		BoneComponent* bone = scene->findComponent<BoneComponent>(part);
		return bone && isRagdollBody3D(scene, other.GetID(), part) && isEntityOrChild3D(scene, bone->model, entity);
	}

	// the body of a part, invalid for parts changed since the build
	inline JPH::BodyID ragdollPartBodyID3D(const Ragdoll3DComponent& ragdoll, const Ragdoll3DPart& part){
		if (!ragdoll.ragdoll || part.body < 0 || part.body >= (int)ragdoll.ragdoll->GetBodyCount()){
			return JPH::BodyID();
		}
		return ragdoll.ragdoll->GetBodyID(part.body);
	}

	// a part of a ragdoll, on the entity of its bone
	inline bool isRagdollBody3D(Scene* scene, const JPH::BodyID& id, Entity entity){
		BoneComponent* bone = scene->findComponent<BoneComponent>(entity);
		Ragdoll3DComponent* ragdoll = bone ? scene->findComponent<Ragdoll3DComponent>(bone->model) : NULL;
		if (!ragdoll || !ragdoll->ragdoll){
			return false;
		}
		for (const Ragdoll3DPart& part : ragdoll->parts){
			if (part.entity == entity && part.body >= 0){
				return ragdollPartBodyID3D(*ragdoll, part) == id;
			}
		}
		return false;
	}

	class JoltActivationListener : public JPH::BodyActivationListener{
	private:
		struct Pending {
			JPH::BodyID body;
			Entity entity;
			bool active;
		};

        Scene* scene;
        PhysicsSystem* physicsSystem;
		// heard after the step, Jolt calls with its active list locked
		std::vector<Pending> pending;
		// only around the queue, Jolt's workers never wait on a script
		std::mutex pendingMutex;

		void add(const JPH::BodyID& body, uint64_t userData, bool active){
			std::lock_guard<std::mutex> lock(pendingMutex);
			pending.push_back({body, static_cast<Entity>(userData), active});
		}

	public:
        JoltActivationListener(Scene* scene, PhysicsSystem* physicsSystem){
            this->scene = scene;
            this->physicsSystem = physicsSystem;
        }

		virtual void OnBodyActivated(const JPH::BodyID &inBodyID, uint64_t inBodyUserData) override{
			if (!physicsSystem->onBodyActivated3D.empty()){
				add(inBodyID, inBodyUserData, true);
			}
		}

		virtual void OnBodyDeactivated(const JPH::BodyID &inBodyID, uint64_t inBodyUserData) override{
			if (!physicsSystem->onBodyDeactivated3D.empty()){
				add(inBodyID, inBodyUserData, false);
			}
		}

		void clear(){
			std::lock_guard<std::mutex> lock(pendingMutex);
			pending.clear();
		}

		// where nothing is held
		void dispatchActivations(){
			std::vector<Pending> events;
			{
				std::lock_guard<std::mutex> lock(pendingMutex);
				if (pending.empty()){
					return;
				}
				events.swap(pending);
			}

			for (const Pending& event : events){
				// a character's inner body, or one removed or rebuilt since
				if (!isBody3D(scene, event.body, event.entity)){
					continue;
				}
				if (event.active){
					physicsSystem->onBodyActivated3D(Body3D(scene, event.entity));
				}else{
					physicsSystem->onBodyDeactivated3D(Body3D(scene, event.entity));
				}
			}
		}
	};

	// characters meet the ones their bits allow, as bodies do
	class JoltCharacterCollision : public JPH::CharacterVsCharacterCollisionSimple{
	private:
		Scene* scene;

		// each one's category in the other's mask
		bool collide(const JPH::CharacterVirtual* character, const JPH::CharacterVirtual* other) const{
			Character3DComponent* a = scene->findComponent<Character3DComponent>(static_cast<Entity>(character->GetUserData()));
			Character3DComponent* b = scene->findComponent<Character3DComponent>(static_cast<Entity>(other->GetUserData()));
			return !a || !b || ((a->categoryBits & b->maskBits) && (b->categoryBits & a->maskBits));
		}

	public:
		JoltCharacterCollision(Scene* scene){
			this->scene = scene;
		}

		// the loops of Jolt's simple version, with the bits test
		virtual void CollideCharacter(const JPH::CharacterVirtual *inCharacter, JPH::RMat44Arg inCenterOfMassTransform, const JPH::CollideShapeSettings &inCollideShapeSettings, JPH::RVec3Arg inBaseOffset, JPH::CollideShapeCollector &ioCollector) const override{
			const JPH::Mat44 transform1 = inCenterOfMassTransform.PostTranslated(-inBaseOffset).ToMat44();
			const JPH::Shape* shape1 = inCharacter->GetShape();
			const JPH::AABox bounds1 = shape1->GetWorldSpaceBounds(transform1, JPH::Vec3::sOne());
			JPH::CollideShapeSettings settings = inCollideShapeSettings;

			for (const JPH::CharacterVirtual* other : mCharacters){
				if (other == inCharacter || ioCollector.ShouldEarlyOut()){
					continue;
				}

				const JPH::Mat44 transform2 = other->GetCenterOfMassTransform().PostTranslated(-inBaseOffset).ToMat44();
				// as far as its padding
				settings.mMaxSeparationDistance = inCollideShapeSettings.mMaxSeparationDistance + other->GetCharacterPadding();

				// bounds before the bits, only near ones look them up
				const JPH::Shape* shape2 = other->GetShape();
				JPH::AABox bounds2 = shape2->GetWorldSpaceBounds(transform2, JPH::Vec3::sOne());
				bounds2.ExpandBy(JPH::Vec3::sReplicate(settings.mMaxSeparationDistance));
				if (!bounds1.Overlaps(bounds2) || !collide(inCharacter, other)){
					continue;
				}

				// how the collector knows the character
				ioCollector.SetUserData(reinterpret_cast<JPH::uint64>(other));
				JPH::CollisionDispatch::sCollideShapeVsShape(shape1, shape2, JPH::Vec3::sOne(), JPH::Vec3::sOne(), transform1, transform2, JPH::SubShapeIDCreator(), JPH::SubShapeIDCreator(), settings, ioCollector);
			}

			ioCollector.SetUserData(0);
		}

		virtual void CastCharacter(const JPH::CharacterVirtual *inCharacter, JPH::RMat44Arg inCenterOfMassTransform, JPH::Vec3Arg inDirection, const JPH::ShapeCastSettings &inShapeCastSettings, JPH::RVec3Arg inBaseOffset, JPH::CastShapeCollector &ioCollector) const override{
			const JPH::Mat44 transform1 = inCenterOfMassTransform.PostTranslated(-inBaseOffset).ToMat44();
			const JPH::ShapeCast shapeCast(inCharacter->GetShape(), JPH::Vec3::sOne(), transform1, inDirection);
			const JPH::Vec3 origin = shapeCast.mShapeWorldBounds.GetCenter();
			const JPH::Vec3 extents = shapeCast.mShapeWorldBounds.GetExtent() + JPH::Vec3::sReplicate(inShapeCastSettings.mExtraConvexRadius);
			JPH::ShapeCastSettings settings = inShapeCastSettings;

			for (const JPH::CharacterVirtual* other : mCharacters){
				if (other == inCharacter || ioCollector.ShouldEarlyOut()){
					continue;
				}

				const JPH::Mat44 transform2 = other->GetCenterOfMassTransform().PostTranslated(-inBaseOffset).ToMat44();
				settings.mExtraConvexRadius = inShapeCastSettings.mExtraConvexRadius + other->GetCharacterPadding();

				const JPH::Shape* shape2 = other->GetShape();
				JPH::AABox bounds2 = shape2->GetWorldSpaceBounds(transform2, JPH::Vec3::sOne());
				bounds2.ExpandBy(extents + JPH::Vec3::sReplicate(other->GetCharacterPadding()));
				if (!JPH::RayAABoxHits(origin, inDirection, bounds2.mMin, bounds2.mMax) || !collide(inCharacter, other)){
					continue;
				}

				ioCollector.SetUserData(reinterpret_cast<JPH::uint64>(other));
				JPH::CollisionDispatch::sCastShapeVsShapeWorldSpace(shapeCast, settings, shape2, JPH::Vec3::sOne(), { }, transform2, JPH::SubShapeIDCreator(), JPH::SubShapeIDCreator(), ioCollector);
			}

			ioCollector.SetUserData(0);
		}
	};

	// What a character walks into: shouldCollide3D decides at once, the contact events run
	// once its update ends. Sensors find it through its inner body instead.
	class JoltCharacterListener : public JPH::CharacterContactListener{
	private:
		enum class Kind { ADDED, PERSISTED, REMOVED };

		struct Pending {
			Kind kind;
			const JPH::CharacterVirtual* source;
			Entity character;
			JPH::BodyID body;
			JPH::SubShapeID subShape;
			JPH::RVec3 position;
			JPH::Vec3 normal; // from the character to the body
			float distance;
		};

		Scene* scene;
		PhysicsSystem* physicsSystem;
		std::vector<Pending> pending;

		// an entity with a Body3D too counts as its body
		bool reports(const JPH::CharacterVirtual* character) const{
			return !scene->findComponent<Body3DComponent>(static_cast<Entity>(character->GetUserData()));
		}

		void add(Kind kind, const JPH::CharacterVirtual* character, const JPH::CharacterContact& contact){
			// kept for either event, a new contact is never persisted
			const bool heard = !physicsSystem->onContactAdded3D.empty() || !physicsSystem->onContactPersisted3D.empty();
			if (!heard || contact.mIsSensorB || !reports(character)){
				return;
			}
			// a refresh before the move finds it too, one event is reported
			for (auto event = pending.rbegin(); event != pending.rend(); ++event){
				if (event->source == character && event->body == contact.mBodyB && event->subShape == contact.mSubShapeIDB){
					if (event->kind == Kind::REMOVED){
						break;
					}
					event->position = contact.mPosition;
					event->normal = -contact.mContactNormal;
					event->distance = contact.mDistance;
					return;
				}
			}
			pending.push_back({kind, character, static_cast<Entity>(character->GetUserData()), contact.mBodyB, contact.mSubShapeIDB,
				contact.mPosition, -contact.mContactNormal, contact.mDistance});
		}

		size_t shapeIndex(const JPH::BodyID& id, const JPH::SubShapeID& subShape) const{
			JPH::BodyLockRead lock(physicsSystem->getWorld3D()->GetBodyLockInterfaceNoLock(), id);
			return lock.Succeeded() ? lock.GetBody().GetShape()->GetSubShapeUserData(subShape) : 0;
		}

	public:
		JoltCharacterListener(Scene* scene, PhysicsSystem* physicsSystem){
			this->scene = scene;
			this->physicsSystem = physicsSystem;
		}

		virtual bool OnContactValidate(const JPH::CharacterVirtual *inCharacter, const JPH::CharacterContact &inContact) override{
			const Entity body = static_cast<Entity>(inContact.mUserData);
			const bool collider = isBody3D(scene, inContact.mBodyB, body) || isRagdollBody3D(scene, inContact.mBodyB, body);
			if (physicsSystem->shouldCollide3D.empty() || inContact.mIsSensorB || !collider || !reports(inCharacter)){
				return true;
			}

			std::lock_guard<std::recursive_mutex> lock(joltCallbackMutex);

			JPH::CollideShapeResult result;
			result.mContactPointOn1 = JPH::Vec3::sZero();
			result.mContactPointOn2 = JPH::Vec3::sZero();
			result.mPenetrationAxis = -inContact.mContactNormal;
			result.mPenetrationDepth = -inContact.mDistance;
			result.mSubShapeID2 = inContact.mSubShapeIDB;
			result.mBodyID2 = inContact.mBodyB;
			const Vector3 position(inContact.mPosition.GetX(), inContact.mPosition.GetY(), inContact.mPosition.GetZ());

			// the character is still moving
			JoltCallbackScope scope(physicsSystem);
			return physicsSystem->shouldCollide3D.callRet(Collider3D(scene, static_cast<Entity>(inCharacter->GetUserData())), Collider3D(scene, body),
				position, CollideShapeResult3D(scene, 0, shapeIndex(inContact.mBodyB, inContact.mSubShapeIDB), &result), true);
		}

		virtual void OnContactAdded(const JPH::CharacterVirtual *inCharacter, const JPH::CharacterContact &inContact, JPH::CharacterContactSettings &ioSettings) override{
			add(Kind::ADDED, inCharacter, inContact);
		}

		virtual void OnContactPersisted(const JPH::CharacterVirtual *inCharacter, const JPH::CharacterContact &inContact, JPH::CharacterContactSettings &ioSettings) override{
			add(Kind::PERSISTED, inCharacter, inContact);
		}

		virtual void OnContactRemoved(const JPH::CharacterVirtual *inCharacter, const JPH::BodyID &inBodyID2, const JPH::SubShapeID &inSubShapeID2) override{
			// kept unheard too, it parts a contact from the next one
			const bool heard = !physicsSystem->onContactAdded3D.empty() || !physicsSystem->onContactPersisted3D.empty() || !physicsSystem->onContactRemoved3D.empty();
			if (!heard || !reports(inCharacter)){
				return;
			}
			pending.push_back({Kind::REMOVED, inCharacter, static_cast<Entity>(inCharacter->GetUserData()), inBodyID2, inSubShapeID2, JPH::RVec3::sZero(), JPH::Vec3::sZero(), 0.0f});
		}

		// standing still, a character stays on a slope it can walk, yet is still pushed out of it
		virtual void OnContactSolve(const JPH::CharacterVirtual *inCharacter, const JPH::BodyID &inBodyID2, const JPH::SubShapeID &inSubShapeID2,
				JPH::RVec3Arg inContactPosition, JPH::Vec3Arg inContactNormal, JPH::Vec3Arg inContactVelocity, const JPH::PhysicsMaterial *inContactMaterial,
				JPH::Vec3Arg inCharacterVelocity, JPH::Vec3 &ioNewCharacterVelocity) override{
			Character3DComponent* character = scene->findComponent<Character3DComponent>(static_cast<Entity>(inCharacter->GetUserData()));
			if (character && isCharacterStanding3D(*character) && inContactVelocity.IsNearZero() && !inCharacter->IsSlopeTooSteep(inContactNormal)){
				ioNewCharacterVelocity = std::max(0.0f, ioNewCharacterVelocity.Dot(inContactNormal)) * inContactNormal;
			}
		}

		// a character destroyed, which an entity made later may reuse the id of
		void forget(const JPH::CharacterVirtual* character){
			pending.erase(std::remove_if(pending.begin(), pending.end(), [&](const Pending& event){ return event.source == character; }), pending.end());
		}

		void clear(){
			pending.clear();
		}

		// the contacts since the last call, without what a callback has destroyed since
		void dispatchContacts(){
			std::vector<Pending> events;
			events.swap(pending);

			for (const Pending& event : events){
				// queued for any event, only some may be heard
				if ((event.kind == Kind::ADDED && physicsSystem->onContactAdded3D.empty()) || (event.kind == Kind::PERSISTED && physicsSystem->onContactPersisted3D.empty())
						|| (event.kind == Kind::REMOVED && physicsSystem->onContactRemoved3D.empty())){
					continue;
				}
				Character3DComponent* character = scene->findComponent<Character3DComponent>(event.character);
				if (!character || character->character != event.source){
					continue;
				}

				Entity entity = NULL_ENTITY;
				size_t shape = 0;
				JPH::ContactSettings settings;
				{
					JPH::BodyLockRead lock(physicsSystem->getWorld3D()->GetBodyLockInterfaceNoLock(), event.body);
					if (!lock.Succeeded()){
						continue;
					}
					const JPH::Body& body = lock.GetBody();
					entity = static_cast<Entity>(body.GetUserData());
					shape = body.GetShape()->GetSubShapeUserData(event.subShape);
					settings.mCombinedFriction = body.GetFriction();
					settings.mCombinedRestitution = body.GetRestitution();
				}
				// a body, or a part of a ragdoll
				Body3DComponent* body = scene->findComponent<Body3DComponent>(entity);
				const bool reported = body && body->body == event.body && !body->sensor;
				if (!reported && !isRagdollBody3D(scene, event.body, entity)){
					continue;
				}

				if (event.kind == Kind::REMOVED){
					physicsSystem->onContactRemoved3D(Collider3D(scene, event.character), Collider3D(scene, entity), 0, (unsigned long)shape);
					continue;
				}

				// one point, where the character touches
				JPH::ContactManifold manifold;
				manifold.mBaseOffset = event.position;
				manifold.mWorldSpaceNormal = event.normal;
				manifold.mPenetrationDepth = -event.distance;
				manifold.mSubShapeID2 = event.subShape;
				manifold.mRelativeContactPointsOn1.push_back(JPH::Vec3::sZero());
				manifold.mRelativeContactPointsOn2.push_back(JPH::Vec3::sZero());

				Contact3D contact(scene, 0, shape, &manifold, &settings);
				if (event.kind == Kind::ADDED){
					physicsSystem->onContactAdded3D(Collider3D(scene, event.character), Collider3D(scene, entity), contact);
				}else{
					physicsSystem->onContactPersisted3D(Collider3D(scene, event.character), Collider3D(scene, entity), contact);
				}
			}
		}
	};

	// what the callbacks of a step need, they run in its threads
	struct JoltWheelSettings : public JPH::WheelSettingsWV{
		JPH::Vec3 rest = JPH::Vec3::sZero(); // center in the body
		float share = 0.0f; // of the vehicle's mass
		float grip = 1.0f;
		float driveTorque = 0.0f; // Nm
	};

	// the ground under a wheel, not the walls and vehicles at its side, higher than its center at rest
	class JoltWheelCollector : public JPH::CastShapeCollector{
	public:
		const JPH::BodyLockInterface& locks;
		const JPH::CollisionGroup& vehicle;
		const JPH::Vec3 down;
		const float center;

		JPH::Body* body = nullptr;
		JPH::ShapeCastResult hit;
		bool ground = false;

		JoltWheelCollector(const JPH::BodyLockInterface& locks, const JPH::CollisionGroup& vehicle, JPH::Vec3Arg down, float center): locks(locks), vehicle(vehicle), down(down), center(center) { }

		virtual void AddHit(const ResultType& result) override{
			JPH::Body* other = locks.TryGetBody(result.mBodyID2);
			if (!other || other->IsSensor() || other->IsSoftBody() || !other->GetCollisionGroup().CanCollide(vehicle) || result.mPenetrationAxis.Normalized().Dot(down) < 0.5f){
				return;
			}
			const bool under = result.mContactPointOn2.Dot(down) > center;
			if (body && (ground != under ? ground : result.GetEarlyOutFraction() >= hit.GetEarlyOutFraction())){
				return;
			}
			body = other;
			hit = result;
			ground = under;
			if (ground){
				UpdateEarlyOutFraction(result.GetEarlyOutFraction());
			}
		}
	};

	class JoltWheelTester : public JPH::VehicleCollisionTesterCastCylinder{
	public:
		using JPH::VehicleCollisionTesterCastCylinder::VehicleCollisionTesterCastCylinder;

		virtual bool Collide(JPH::PhysicsSystem& inPhysicsSystem, const JPH::VehicleConstraint& inVehicleConstraint, JPH::uint inWheelIndex, JPH::RVec3Arg inOrigin, JPH::Vec3Arg inDirection, const JPH::BodyID& inVehicleBodyID, JPH::Body*& outBody, JPH::SubShapeID& outSubShapeID, JPH::RVec3& outContactPosition, JPH::Vec3& outContactNormal, float& outSuspensionLength) const override{
			const JoltWheelSettings& wheel = *static_cast<const JoltWheelSettings*>(inVehicleConstraint.GetWheel(inWheelIndex)->GetSettings());
			const float halfWidth = 0.5f * wheel.mWidth;
			JPH::CylinderShape cylinder(halfWidth, wheel.mRadius, 0.5f * std::min(halfWidth, wheel.mRadius));
			cylinder.SetEmbedded();
			JPH::RMat44 start = inVehicleConstraint.GetWheelWorldTransform(inWheelIndex, JPH::Vec3::sAxisY(), JPH::Vec3::sAxisX());
			start.SetTranslation(inOrigin);

			JPH::ShapeCastSettings settings;
			settings.mUseShrunkenShapeAndConvexRadius = true;
			settings.mReturnDeepestPoint = true;
			JoltWheelCollector collector(inPhysicsSystem.GetBodyLockInterfaceNoLock(), inVehicleConstraint.GetVehicleBody()->GetCollisionGroup(), inDirection, wheel.mPosition.GetY() - wheel.rest.GetY());
			inPhysicsSystem.GetNarrowPhaseQueryNoLock().CastShape(JPH::RShapeCast(&cylinder, JPH::Vec3::sOne(), start, inDirection * wheel.mSuspensionMaxLength), settings, inOrigin, collector,
				inPhysicsSystem.GetDefaultBroadPhaseLayerFilter(GetObjectLayer()), inPhysicsSystem.GetDefaultLayerFilter(GetObjectLayer()), JPH::IgnoreSingleBodyFilter(inVehicleBodyID));
			if (!collector.body){
				return false;
			}
			outBody = collector.body;
			outSubShapeID = collector.hit.mSubShapeID2;
			outContactPosition = inOrigin + collector.hit.mContactPointOn2;
			outContactNormal = -collector.hit.mPenetrationAxis.Normalized();
			outSuspensionLength = wheel.mSuspensionMaxLength * collector.hit.mFraction;
			return true;
		}
	};

	// cloth on a model against that model's character and ragdoll
	class JoltSoftBodyContactListener : public JPH::SoftBodyContactListener{
	private:
		Scene* scene;

	public:
		JoltSoftBodyContactListener(Scene* scene){
			this->scene = scene;
		}

		virtual JPH::SoftBodyValidateResult OnSoftBodyContactValidate(const JPH::Body &inSoftBody, const JPH::Body &inOtherBody, JPH::SoftBodyContactSettings &ioSettings) override{
			// callbacks on other threads may change the scene
			std::lock_guard<std::recursive_mutex> lock(joltCallbackMutex);
			const Entity cloth = static_cast<Entity>(inSoftBody.GetUserData());
			const Entity character = innerBodyCharacter3D(scene, inOtherBody);
			if (character != NULL_ENTITY && isEntityOrChild3D(scene, cloth, character)){
				return JPH::SoftBodyValidateResult::RejectContact;
			}
			// the ragdoll of its model pushes it, never the reverse
			const Entity part = static_cast<Entity>(inOtherBody.GetUserData());
			BoneComponent* bone = scene->findComponent<BoneComponent>(part);
			if (bone && isRagdollBody3D(scene, inOtherBody.GetID(), part) && isEntityOrChild3D(scene, cloth, bone->model)){
				ioSettings.mInvMassScale2 = 0.0f;
				ioSettings.mInvInertiaScale2 = 0.0f;
			}
			return JPH::SoftBodyValidateResult::AcceptContact;
		}
	};

	class JoltContactListener : public JPH::ContactListener{
    private:
        Scene* scene;
        PhysicsSystem* physicsSystem;

        // a body, a ragdoll part, or the inner body of a character
        bool isCollider3D(const JPH::BodyID& id, Entity entity) const{
            return isBody3D(scene, id, entity) || isRagdollBody3D(scene, id, entity) || isCharacterBody3D(scene, id, entity);
        }

        // two bodies or parts, or a character in a sensor; the rest a character touches it reports itself
        bool isReported(const JPH::BodyID& id1, Entity entity1, const JPH::BodyID& id2, Entity entity2) const{
            auto isPart = [&](const JPH::BodyID& id, Entity entity){
                return isBody3D(scene, id, entity) || isRagdollBody3D(scene, id, entity);
            };
            if (isPart(id1, entity1) && isPart(id2, entity2)){
                return true;
            }
            auto sensor = [&](const JPH::BodyID& id, Entity entity){
                return isBody3D(scene, id, entity) && scene->getComponent<Body3DComponent>(entity).sensor;
            };
            return (isCharacterBody3D(scene, id1, entity1) && sensor(id2, entity2)) || (isCharacterBody3D(scene, id2, entity2) && sensor(id1, entity1));
        }

        template<typename Event>
        void dispatchContact(Event& event, const JPH::Body &inBody1, const JPH::Body &inBody2, const JPH::ContactManifold &inManifold, JPH::ContactSettings &ioSettings){
            if (event.empty()){
                return;
            }

            std::lock_guard<std::recursive_mutex> lock(joltCallbackMutex);

            const Entity entity1 = inBody1.GetUserData();
            const Entity entity2 = inBody2.GetUserData();
            if (!isReported(inBody1.GetID(), entity1, inBody2.GetID(), entity2)){
                return;
            }

            const size_t shape1 = inBody1.GetShape()->GetSubShapeUserData(inManifold.mSubShapeID1);
            const size_t shape2 = inBody2.GetShape()->GetSubShapeUserData(inManifold.mSubShapeID2);
            event(Collider3D(scene, entity1), Collider3D(scene, entity2), Contact3D(scene, shape1, shape2, &inManifold, &ioSettings));
        }

	public:
        JoltContactListener(Scene* scene, PhysicsSystem* physicsSystem){
            this->scene = scene;
            this->physicsSystem = physicsSystem;
        }

		// See: ContactListener
		virtual JPH::ValidateResult	OnContactValidate(const JPH::Body &inBody1, const JPH::Body &inBody2, JPH::RVec3Arg inBaseOffset, const JPH::CollideShapeResult &inCollisionResult) override{
			// a character's inner body lets its own ragdoll fall
			if (inBody1.IsKinematic() || inBody2.IsKinematic()){
				std::lock_guard<std::recursive_mutex> lock(joltCallbackMutex);
				if (isOwnRagdollContact3D(scene, inBody1, inBody2) || isOwnRagdollContact3D(scene, inBody2, inBody1)){
					return JPH::ValidateResult::RejectAllContactsForThisBodyPair;
				}
			}

			if (physicsSystem->shouldCollide3D.empty()){
				return JPH::ValidateResult::AcceptAllContactsForThisBodyPair;
			}

			std::lock_guard<std::recursive_mutex> lock(joltCallbackMutex);

			Entity entity1 = inBody1.GetUserData();
			Entity entity2 = inBody2.GetUserData();

			if (!isCollider3D(inBody1.GetID(), entity1) || !isCollider3D(inBody2.GetID(), entity2)){
				return JPH::ValidateResult::AcceptAllContactsForThisBodyPair;
			}

			const size_t shape1 = inBody1.GetShape()->GetSubShapeUserData(inCollisionResult.mSubShapeID1);
			const size_t shape2 = inBody2.GetShape()->GetSubShapeUserData(inCollisionResult.mSubShapeID2);
			if (!physicsSystem->shouldCollide3D.callRet(Collider3D(scene, entity1), Collider3D(scene, entity2), Vector3(inBaseOffset.GetX(), inBaseOffset.GetY(), inBaseOffset.GetZ()),
					CollideShapeResult3D(scene, shape1, shape2, &inCollisionResult), true)){
				return JPH::ValidateResult::RejectAllContactsForThisBodyPair;
			}

			return JPH::ValidateResult::AcceptAllContactsForThisBodyPair;
		}

		virtual void OnContactAdded(const JPH::Body &inBody1, const JPH::Body &inBody2, const JPH::ContactManifold &inManifold, JPH::ContactSettings &ioSettings) override{
			dispatchContact(physicsSystem->onContactAdded3D, inBody1, inBody2, inManifold, ioSettings);
		}

		virtual void OnContactPersisted(const JPH::Body &inBody1, const JPH::Body &inBody2, const JPH::ContactManifold &inManifold, JPH::ContactSettings &ioSettings) override{
			dispatchContact(physicsSystem->onContactPersisted3D, inBody1, inBody2, inManifold, ioSettings);
		}

		virtual void OnContactRemoved(const JPH::SubShapeIDPair &inSubShapePair) override{
			if (physicsSystem->onContactRemoved3D.empty()){
				return;
			}

			std::lock_guard<std::recursive_mutex> lock(joltCallbackMutex);

			JPH::BodyInterface &body_interface = physicsSystem->getWorld3D()->GetBodyInterfaceNoLock();

			const JPH::BodyID body1Id = inSubShapePair.GetBody1ID();
			const JPH::BodyID body2Id = inSubShapePair.GetBody2ID();

			if (body1Id.IsInvalid() || body2Id.IsInvalid()){
				return;
			}

			if (!body_interface.IsAdded(body1Id) || !body_interface.IsAdded(body2Id)){
				return;
			}

			auto shape1 = body_interface.GetShape(body1Id);
			auto shape2 = body_interface.GetShape(body2Id);

			if (!shape1 || !shape2){
				return;
			}

			Entity entity1 = body_interface.GetUserData(body1Id);
			Entity entity2 = body_interface.GetUserData(body2Id);

			if (!isReported(body1Id, entity1, body2Id, entity2)){
				return;
			}

			size_t shapeIndex1 = shape1->GetSubShapeUserData(inSubShapePair.GetSubShapeID1());
			size_t shapeIndex2 = shape2->GetSubShapeUserData(inSubShapePair.GetSubShapeID2());

			physicsSystem->onContactRemoved3D(Collider3D(scene, entity1), Collider3D(scene, entity2), (unsigned long)shapeIndex1, (unsigned long)shapeIndex2);
		}
	};

}

#endif //JoltPhysicsAux_h

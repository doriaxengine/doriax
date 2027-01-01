// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef ACTIONSYSTEM_H
#define ACTIONSYSTEM_H

#include "SubSystem.h"

#include <unordered_map>
#include <unordered_set>

#include "component/Transform.h"
#include "component/SpriteComponent.h"
#include "component/MeshComponent.h"
#include "component/UILayoutComponent.h"
#include "component/UIComponent.h"
#include "component/ImageComponent.h"
#include "component/ActionComponent.h"
#include "component/TimedActionComponent.h"
#include "component/SpriteAnimationComponent.h"
#include "component/PositionActionComponent.h"
#include "component/RotationActionComponent.h"
#include "component/ScaleActionComponent.h"
#include "component/ColorActionComponent.h"
#include "component/AlphaActionComponent.h"
#include "component/PointsComponent.h"
#include "component/ParticlesComponent.h"
#include "component/InstancedMeshComponent.h"
#include "component/AnimationComponent.h"
#include "component/KeyframeTracksComponent.h"
#include "component/TranslateTracksComponent.h"
#include "component/RotateTracksComponent.h"
#include "component/ScaleTracksComponent.h"
#include "component/MorphTracksComponent.h"

namespace doriax{

	class DORIAX_API ActionSystem : public SubSystem {

    private:

		// Per-target weighted pose accumulator used to blend keyframe-track
		// animations (translate/rotate/scale/morph) that target the same bone.
		// Each contributing animation adds its sampled value scaled by its blend
		// weight; flushPoseBlend() then writes the normalized (weighted-average)
		// result once per target. This makes blending order-independent and lets
		// multiple animations crossfade smoothly.
		struct TransformBlendAccum {
			Vector3 positionSum = Vector3(0, 0, 0);
			float positionWeight = 0.0f;
			Vector3 scaleSum = Vector3(0, 0, 0);
			float scaleWeight = 0.0f;
			Quaternion rotationSum = Quaternion(0, 0, 0, 0);
			Quaternion rotationRef;
			bool hasRotationRef = false;
			float rotationWeight = 0.0f;
		};
		struct MorphBlendAccum {
			float sums[MAX_MORPHTARGETS] = {0};
			float weights[MAX_MORPHTARGETS] = {0};
		};
		std::unordered_map<Entity, TransformBlendAccum> transformBlend;
		std::unordered_map<Entity, MorphBlendAccum> morphBlend;

		// editor previews start actions at their beginning, with no start offset
		bool previewing = false;

		// non-loop animations that ended in this update: they stop after the
		// all-actions pass, where the children ending now take their last value
		std::vector<Entity> endedAnimations;

		// animations inside others run after them, from the time they set
		std::vector<Entity> nestedAnimations;
		std::vector<Entity> lastNestedAnimations;
		unsigned int updateCount = 1;

		// scales the time of every action in the scene, editor previews excluded
		float timeScale = 1.0f;

		void clearPoseBlend();
		void flushPoseBlend();

		// nullptr when the entity or its action is not there now
		ActionComponent* findAction(Entity entity);
		// callbacks may destroy the entity or move its components: the action
		// as it is after them, nullptr when gone
		ActionComponent* actionStateChange(Entity entity, ActionComponent& action);

		void actionComponentStart(ActionComponent& action);
		void actionComponentStop(ActionComponent& action, bool ended);
		void actionComponentPause(ActionComponent& action);
		void actionUpdate(double dt, ActionComponent& action);

		void animationUpdate(double dt, Entity entity, ActionComponent& actionRef, AnimationComponent& animRef);
		std::vector<Entity> animationChildEntities(const AnimationComponent& animcomp);
		void setNestedTime(Entity entity, ActionComponent& action, float lastTime, float duration);
		float getNestedTime(Entity entity, const ActionComponent& action, float time, float duration);
		void updateAnimations(double dt);
		void processAnimation(double dt, Entity entity);
		// a clip that ended while it faded out leaves the blend at the pace of its fade
		void fadeLastPose(double dt, const ActionComponent& action, AnimationComponent& animcomp);
		void animationStopChildren(const std::vector<Entity>& children, bool ended = false);
		void stopEndedAnimations();
		bool animationEnded(Entity entity) const;
		void animationPauseChildren(const std::vector<Entity>& children);

		// Sprite action functions
		bool hasFrames(Signature signature) const;
		void setTargetFrame(Entity target, SpriteAnimationComponent& spriteanim);
		void spriteActionStart(Entity target, SpriteAnimationComponent& spriteanim);
		void spriteActionStop(SpriteAnimationComponent& spriteanim);
		// true when it stopped the action: onStop ran
		bool spriteActionUpdate(double dt, Entity entity, ActionComponent& action, SpriteAnimationComponent& spriteanim, float nextTime);

		bool spriteActionSeek(const ActionComponent& action, SpriteAnimationComponent& spriteanim);

		void timedActionStop(TimedActionComponent& timedaction);
		// true when a non-looping action reached its end
		bool timedActionTime(ActionComponent& action, TimedActionComponent& timedaction);

		void positionActionUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, PositionActionComponent& posaction, Transform& transform);
		void rotationActionUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, RotationActionComponent& rotaction, Transform& transform);
		void scaleActionUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, ScaleActionComponent& scaleaction, Transform& transform);

		void colorActionMeshUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, ColorActionComponent& coloraction, MeshComponent& mesh);
		void colorActionUIUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, ColorActionComponent& coloraction, UIComponent& ui);
		void alphaActionMeshUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, AlphaActionComponent& alphaaction, MeshComponent& mesh);
		void alphaActionUIUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, AlphaActionComponent& alphaaction, UIComponent& ui);

		//Particle helpers functions
		float getParticleInverseScale(float value);
		Vector3 getParticleDisplayScale(Vector3 scale, Transform* targetTransform);
		bool isParticleWorldSpace(ParticlesComponent& particles, Transform* targetTransform);
		void updateParticleTargetTransform(Transform& transform);
		void updateParticleTargetCache(ParticlesComponent& particles, Transform* targetTransform);
		Vector3 samplePositionInitializer(ParticlePositionInitializer& init);
		int sampleBurstCount(ParticleBurst& burst);
		void sortParticleBursts(ParticlesComponent& particles);
		void sortParticleColorGradient(ParticlesComponent& particles);
		float getParticleCycleDuration(ParticlesComponent& particles);
		Vector3 getParticleSimulationPosition(ParticlesComponent& particles, Transform* targetTransform, Vector3 position);
		Vector3 getParticleSimulationDirection(ParticlesComponent& particles, Transform* targetTransform, Vector3 direction);
		Quaternion getParticleSimulationRotation(ParticlesComponent& particles, Transform* targetTransform, Quaternion rotation);
		Vector3 getParticleDisplayPosition(ParticlesComponent& particles, Transform* targetTransform, Vector3 position);
		Quaternion getParticleDisplayRotation(ParticlesComponent& particles, Transform* targetTransform, Quaternion rotation);
		Vector3 getParticleDisplayScale(ParticlesComponent& particles, Transform* targetTransform, Vector3 scale);
		void syncParticleInstance(size_t idx, ParticlesComponent& particles, InstancedMeshComponent& instmesh, Transform* targetTransform);
		void syncParticlePoint(size_t idx, ParticlesComponent& particles, PointsComponent& points, Transform* targetTransform);

		int findUnusedParticle(ParticlesComponent& particles);

		float getFloatInitializerValue(float& min, float& max);
		Vector3 getVector3InitializerValue(Vector3& min, Vector3& max, bool linearSort);
		Quaternion getQuaternionInitializerValue(Quaternion& min, Quaternion& max, bool shortestPath);
		Rect getSpriteInitializerValue(std::vector<int>& frames, SpriteComponent& sprite);
		Rect getSpriteInitializerValue(std::vector<int>& frames, PointsComponent& points);
		void applyParticleInitializers(size_t idx, ParticlesComponent& particles, InstancedMeshComponent& instmesh, SpriteComponent* sprite, Transform* targetTransform);
		void applyParticleInitializers(size_t idx, ParticlesComponent& particles, PointsComponent& points, Transform* targetTransform);

		float getTimeFromParticleTime(float time, float dt, float fromTime, float toTime);
		bool getParticleModifierValue(float particleTime, float dt, float fromTime, float toTime, Ease& function, float& value);
		float getFloatModifierValue(float& value, float& fromValue, float& toValue);
		Vector3 getVector3ModifierValue(float& value, Vector3& fromValue, Vector3& toValue);
		Quaternion getQuaternionModifierValue(float& value, Quaternion& fromValue, Quaternion& toValue, bool shortestPath);
		Rect getSpriteModifierValue(float& value, std::vector<int>& frames, SpriteComponent& sprite);
		Rect getSpriteModifierValue(float& value, std::vector<int>& frames, PointsComponent& points);
		void applyParticleModifiers(size_t idx, float dt, ParticlesComponent& particles, InstancedMeshComponent& instmesh, SpriteComponent* sprite, Transform* targetTransform);
		void applyParticleModifiers(size_t idx, float dt, ParticlesComponent& particles, PointsComponent& points, Transform* targetTransform);
		void advanceParticle(size_t idx, float dt, ParticlesComponent& particles, InstancedMeshComponent& instmesh, SpriteComponent* sprite, Transform* targetTransform);
		void advanceParticle(size_t idx, float dt, ParticlesComponent& particles, PointsComponent& points, Transform* targetTransform);

		void particleActionStart(ParticlesComponent& particles, InstancedMeshComponent& instmesh, MeshComponent& mesh);
		void particleActionStart(ParticlesComponent& particles, PointsComponent& points);
		void restartEmitter(ParticlesComponent& particles, float startTime);
		// true when it stopped the action: onStop ran
		bool particlesActionUpdate(double dt, Entity entity, Entity target, ActionComponent& action, ParticlesComponent& particles, InstancedMeshComponent& instmesh);
		bool particlesActionUpdate(double dt, Entity entity, Entity target, ActionComponent& action, ParticlesComponent& particles, PointsComponent& points);

		//Keyframe
		bool keyframeTime(ActionComponent& action, const KeyframeTracksComponent& keyframe);
		void keyframeUpdate(double dt, ActionComponent& action, KeyframeTracksComponent& keyframe);
		void translateTracksUpdate(KeyframeTracksComponent& keyframe, TranslateTracksComponent& translatetracks, Entity target, float weight);
		void scaleTracksUpdate(KeyframeTracksComponent& keyframe, ScaleTracksComponent& scaletracks, Entity target, float weight);
		void rotateTracksUpdate(KeyframeTracksComponent& keyframe, RotateTracksComponent& rotatetracks, Entity target, float weight);
		void morphTracksUpdate(KeyframeTracksComponent& keyframe, MorphTracksComponent& morpthtracks, Entity target, float weight);
		void tracksUpdate(Entity entity, const Signature& signature, const Signature& targetSignature, KeyframeTracksComponent& keyframe, Entity target, float weight);

		void processRunningAction(double dt, Entity entity, ActionComponent& action);

		float getDuration(Entity entity, int depth);
		bool isAnimationReachable(Entity from, Entity target, std::unordered_set<Entity>& visited);

	public:
		ActionSystem(Scene* scene);

		// after the clips pose, transforms updated: bones set here are drawn
		FunctionSubscribe<void()> onPostAnimation;

		void actionStart(Entity entity, bool newRun = true);
		// a running one plays from its beginning, without events of its own
		void animationRestart(Entity entity);
		void actionStop(Entity entity, bool ended = false);
		void actionPause(Entity entity);
		void particleActionReset(Entity entity);

		// Reconstruct the current point without reading back the compute buffer.
		static Vector3 pointDisplacement(const PointMotion& motion){
			return (motion.velocity + motion.acceleration * (0.5f * motion.elapsed)) * motion.elapsed;
		}
		static void applyPointAppearance(const PointAppearance& style, const PointMotion& motion, Vector4& color, float& size, float& rotation, Rect& rect);

		// 1 is real time, 0 stops time without pausing callbacks
		void setTimeScale(float timeScale);
		float getTimeScale() const;

		void updateAnimationPreview(double dt, Entity entity);
		void updateAnimationPreview(double dt, const std::vector<Entity>& entities);
		void updateActionPreview(double dt, Entity entity);

		float getDuration(Entity entity);
		float getFrameDuration(const ActionFrame& frame);
		// The pose relative tracks add to, where an anchored UI element moves by its layout offset
		bool getRelativeTrackPose(Entity target, Vector3& position, Quaternion& rotation, Vector3& scale);
		// Maps relative translate values from base to the target's parent space
		Matrix4 getRelativeTrackMatrix(Entity target, const Vector3& base);
		// True if target is reachable from `from` through action frames (from == target counts),
		// i.e. adding `from` as an action of target's animation would create a cycle.
		bool isAnimationReachable(Entity from, Entity target);

		void load() override;
		void resetRunningActions();
		void draw() override;
		void destroy() override;
		void update(double dt) override;

		void onComponentAdded(Entity entity, ComponentId componentId) override;
		void onComponentRemoved(Entity entity, ComponentId componentId) override;
	};

}

#endif //ACTIONSYSTEM_H

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ActionSystem.h"

#include "Scene.h"
#include "util/Color.h"
#include "util/Angle.h"
#include "math/Interpolation.h"
#include "subsystem/MeshSystem.h"
#include "subsystem/PhysicsSystem.h"
#include "subsystem/RenderSystem.h"
#include "subsystem/UISystem.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <functional>
#include <unordered_set>
#include <utility>

using namespace doriax;

float ActionSystem::getParticleInverseScale(float value){
    if (value == 0.0f)
        return 1.0f;

    return 1.0f / value;
}

Vector3 ActionSystem::getParticleDisplayScale(Vector3 scale, Transform* targetTransform){
    if (!targetTransform)
        return scale;

    return Vector3(
        scale.x * getParticleInverseScale(targetTransform->worldScale.x),
        scale.y * getParticleInverseScale(targetTransform->worldScale.y),
        scale.z * getParticleInverseScale(targetTransform->worldScale.z));
}

bool ActionSystem::isParticleWorldSpace(ParticlesComponent& particles, Transform* targetTransform){
    return !particles.localSpace && targetTransform;
}

void ActionSystem::updateParticleTargetTransform(Transform& transform){
    Matrix4 translateMatrix = Matrix4::translateMatrix(transform.position);
    Matrix4 rotationMatrix = transform.rotation.getRotationMatrix();
    Matrix4 scaleMatrix = Matrix4::scaleMatrix(transform.scale);

    transform.localMatrix = translateMatrix * rotationMatrix * scaleMatrix;

    if (transform.parent != NULL_ENTITY){
        Transform* transformParent = scene->findComponent<Transform>(transform.parent);
        if (transformParent){
            updateParticleTargetTransform(*transformParent);

            transform.modelMatrix = transformParent->modelMatrix * transform.localMatrix;
            transform.worldPosition = transformParent->modelMatrix * transform.position;
            transform.worldScale = transformParent->worldScale * transform.scale;
            transform.worldRotation = transformParent->worldRotation * transform.rotation;
            return;
        }
    }

    transform.modelMatrix = transform.localMatrix;
    transform.worldPosition = transform.position;
    transform.worldScale = transform.scale;
    transform.worldRotation = transform.rotation;
}

Vector3 ActionSystem::getParticleSimulationPosition(ParticlesComponent& particles, Transform* targetTransform, Vector3 position){
    if (isParticleWorldSpace(particles, targetTransform))
        return targetTransform->modelMatrix * position;

    return position;
}

Vector3 ActionSystem::getParticleSimulationDirection(ParticlesComponent& particles, Transform* targetTransform, Vector3 direction){
    if (isParticleWorldSpace(particles, targetTransform))
        return targetTransform->worldRotation * direction;

    return direction;
}

Quaternion ActionSystem::getParticleSimulationRotation(ParticlesComponent& particles, Transform* targetTransform, Quaternion rotation){
    if (isParticleWorldSpace(particles, targetTransform))
        return targetTransform->worldRotation * rotation;

    return rotation;
}

Vector3 ActionSystem::getParticleDisplayPosition(ParticlesComponent& particles, Transform* targetTransform, Vector3 position){
    if (isParticleWorldSpace(particles, targetTransform))
        return particles.cachedTargetModelInv * position;

    return position;
}

Quaternion ActionSystem::getParticleDisplayRotation(ParticlesComponent& particles, Transform* targetTransform, Quaternion rotation){
    if (isParticleWorldSpace(particles, targetTransform))
        return particles.cachedTargetWorldRotInv * rotation;

    return rotation;
}

Vector3 ActionSystem::getParticleDisplayScale(ParticlesComponent& particles, Transform* targetTransform, Vector3 scale){
    if (isParticleWorldSpace(particles, targetTransform))
        return Vector3(
            scale.x * particles.cachedTargetInvScale.x,
            scale.y * particles.cachedTargetInvScale.y,
            scale.z * particles.cachedTargetInvScale.z);

    return scale;
}

void ActionSystem::updateParticleTargetCache(ParticlesComponent& particles, Transform* targetTransform){
    if (!isParticleWorldSpace(particles, targetTransform))
        return;

    updateParticleTargetTransform(*targetTransform);

    particles.cachedTargetModelInv = targetTransform->modelMatrix.inverse();
    particles.cachedTargetWorldRotInv = targetTransform->worldRotation.inverse();
    particles.cachedTargetInvScale = Vector3(
        getParticleInverseScale(targetTransform->worldScale.x),
        getParticleInverseScale(targetTransform->worldScale.y),
        getParticleInverseScale(targetTransform->worldScale.z));
}

Vector3 ActionSystem::samplePositionInitializer(ParticlePositionInitializer& init){
    auto frand = [](){ return (float)rand() / (float)RAND_MAX; };
    const float twoPi = 6.28318530717958647692f;
    const float degToRad = 0.01745329251994329577f;
    float outerRadius = std::max(0.0f, init.radius);
    float innerRadius = std::min(std::max(0.0f, init.innerRadius), outerRadius);

    auto sampleVolumeRadius = [&](){
        float inner3 = innerRadius * innerRadius * innerRadius;
        float outer3 = outerRadius * outerRadius * outerRadius;
        return std::pow(inner3 + frand() * (outer3 - inner3), 1.0f / 3.0f);
    };

    auto sampleDiscRadius = [&](){
        float inner2 = innerRadius * innerRadius;
        float outer2 = outerRadius * outerRadius;
        return std::sqrt(inner2 + frand() * (outer2 - inner2));
    };

    switch (init.shape){
        case ParticleEmitterShape::Sphere:{
            float u = frand() * 2.0f - 1.0f;
            float theta = frand() * twoPi;
            float r = sampleVolumeRadius();
            float s = std::sqrt(std::max(0.0f, 1.0f - u*u));
            return Vector3(r * s * std::cos(theta), r * u, r * s * std::sin(theta));
        }
        case ParticleEmitterShape::Hemisphere:{
            float u = frand();
            float theta = frand() * twoPi;
            float r = sampleVolumeRadius();
            float s = std::sqrt(std::max(0.0f, 1.0f - u*u));
            return Vector3(r * s * std::cos(theta), r * u, r * s * std::sin(theta));
        }
        case ParticleEmitterShape::Circle:{
            float theta = frand() * twoPi;
            float r = sampleDiscRadius();
            return Vector3(r * std::cos(theta), 0.0f, r * std::sin(theta));
        }
        case ParticleEmitterShape::Cone:{
            float coneHeight = std::max(0.0f, init.coneHeight);
            float coneAngle = std::min(std::max(0.0f, init.coneAngle), 89.0f);
            float h = coneHeight * std::pow(frand(), 1.0f / 3.0f);
            float angleRad = coneAngle * degToRad;
            float maxR = h * std::tan(angleRad);
            float theta = frand() * twoPi;
            float r = maxR * std::sqrt(frand());
            return Vector3(r * std::cos(theta), h, r * std::sin(theta));
        }
        case ParticleEmitterShape::Box:
        default:
            return getVector3InitializerValue(init.minPosition, init.maxPosition, false);
    }
}

int ActionSystem::sampleBurstCount(ParticleBurst& burst){
    int minCount = std::max(0, burst.minCount);
    int maxCount = std::max(minCount, burst.maxCount);
    if (maxCount <= minCount)
        return minCount;
    int span = maxCount - minCount + 1;
    return minCount + (int)((float)span * (float)rand() / (float)(RAND_MAX + 1.0));
}

void ActionSystem::sortParticleBursts(ParticlesComponent& particles){
    std::sort(particles.bursts.begin(), particles.bursts.end(), [](const ParticleBurst& a, const ParticleBurst& b){
        return a.time < b.time;
    });
}

void ActionSystem::sortParticleColorGradient(ParticlesComponent& particles){
    particles.colorGradient.normalize();
}

static Vector3 sampleParticleColorGradient(const ParticleColorGradient& gradient, float time, float life){
    const std::vector<ParticleColorGradientStop>& stops = gradient.stops;
    if (stops.empty()){
        return Vector3(1,1,1);
    }

    float normalizedTime = (life > 0.0f) ? (time / life) : 0.0f;
    if (normalizedTime < 0.0f) normalizedTime = 0.0f;
    if (normalizedTime > 1.0f) normalizedTime = 1.0f;

    const ParticleColorGradientStop* previousStop = nullptr;
    const ParticleColorGradientStop* nextStop = nullptr;
    float previousTime = 0.0f;
    float nextTime = 0.0f;

    for (const ParticleColorGradientStop& stop : stops){
        float stopTime = stop.time;
        if (stopTime < 0.0f) stopTime = 0.0f;
        if (stopTime > 1.0f) stopTime = 1.0f;

        if (stopTime <= normalizedTime && (!previousStop || stopTime >= previousTime)){
            previousStop = &stop;
            previousTime = stopTime;
        }
        if (stopTime >= normalizedTime && (!nextStop || stopTime <= nextTime)){
            nextStop = &stop;
            nextTime = stopTime;
        }
    }

    Vector3 color;
    if (!previousStop){
        color = nextStop ? nextStop->color : stops.front().color;
    } else if (!nextStop){
        color = previousStop->color;
    } else {
        float span = nextTime - previousTime;
        float value = (span > 0.0f) ? (normalizedTime - previousTime) / span : 0.0f;
        color = previousStop->color + (nextStop->color - previousStop->color) * value;
    }
    if (gradient.useSRGB) color = Color::sRGBToLinear(color);
    return color;
}

static float pointRoll(float weight, const Quaternion& from, const Quaternion& to, bool shortestPath,
                       const std::optional<Vector2>& angles){
    if (angles && !shortestPath)
        return angles->x + (angles->y - angles->x) * weight;
    return Angle::defaultToRad(Quaternion::slerp(weight, from, to, shortestPath).getRoll());
}

void ActionSystem::applyPointAppearance(const PointAppearance& style, const PointMotion& motion, Vector4& color, float& size, float& rotation, Rect& rect){
    const auto& weights = motion.weights;
    if (weights.x >= 0){
        if (!style.gradient.stops.empty()){
            color = sampleParticleColorGradient(style.gradient, weights.x, 1.0f);
        }else{
            color = style.fromColor + (style.toColor - style.fromColor) * weights.x;
            if (style.srgb) color = Color::sRGBToLinear(color);
        }
    }
    if (weights.y >= 0) color.w = style.alphaSize.x + (style.alphaSize.y - style.alphaSize.x) * weights.y;
    if (weights.z >= 0) size = style.alphaSize.z + (style.alphaSize.w - style.alphaSize.z) * weights.z;
    if (weights.w >= 0){
        rotation = pointRoll(weights.w, style.fromRotation, style.toRotation, false, style.pointAngles);
    }
    if (motion.spriteWeight >= 0){
        const size_t count = style.frames.size();
        rect = count ? Rect(style.frames[std::min(size_t(count * motion.spriteWeight), count - 1)]) : Rect(0,0,1,1);
    }
}

static Rect pointFrame(PointsComponent& points, int id){
    if (points.framesRect.validIndex(id) && (unsigned int)id < points.numFramesRect)
        return points.framesRect[id].rect;
    return Rect(0,0,1,1);
}

static void updatePointAppearance(PointsComponent& points, const ParticlesComponent& particles, bool useMotion){
    auto& style = points.appearance;
    const auto& gradient = particles.colorGradient;
    const auto& color = particles.colorModifier;
    const auto& alpha = particles.alphaModifier;
    const auto& size = particles.sizeModifier;
    const auto& rotation = particles.rotationModifier;
    const auto& sprite = particles.spriteModifier;
    const bool animate = sprite.fromTime != sprite.toTime;
    const bool enabled = useMotion && (!gradient.stops.empty() || color.fromTime != color.toTime ||
        alpha.fromTime != alpha.toTime || size.fromTime != size.toTime || animate || rotation.fromTime != rotation.toTime);
    if (!style.enabled && !enabled) return;

    // Resolve the shortest path once per emitter, as in Quaternion::slerp.
    const auto angles = rotation.shortestPath ? std::nullopt : rotation.pointAngles;
    Quaternion toRotation = rotation.toRotation;
    if (rotation.shortestPath && rotation.fromRotation.dot(toRotation) < 0)
        toRotation = -toRotation;
    const size_t frameCount = animate ? sprite.frames.size() : 0;
    bool sameFrames = style.frames.size() == frameCount;
    for (size_t i = 0; sameFrames && i < frameCount; ++i)
        sameFrames = style.frames[i] == pointFrame(points, sprite.frames[i]).getVector();
    const Vector4 ranges(alpha.fromAlpha, alpha.toAlpha, size.fromSize, size.toSize);
    if (style.enabled && enabled && sameFrames && style.fromRotation == rotation.fromRotation &&
        style.toRotation == toRotation && style.pointAngles == angles && style.fromColor == color.fromColor &&
        style.toColor == color.toColor && style.srgb == color.useSRGB &&
        style.alphaSize == ranges && style.gradient == gradient) return;

    if (style.enabled){
        for (size_t i = 0; i < points.motions.size(); ++i){
            auto& motion = points.motions[i];
            auto& point = points.points[i];
            ActionSystem::applyPointAppearance(style, motion, point.color, point.size, point.rotation, point.textureRect);
            motion.weights = Vector4(-1.0f);
            motion.spriteWeight = -1.0f;
            motion.dirty = true;
        }
    }
    style.enabled = enabled;
    if (enabled){
        style.gradient = gradient;
        style.fromColor = color.fromColor;
        style.toColor = color.toColor;
        style.srgb = color.useSRGB;
        style.alphaSize = ranges;
        style.fromRotation = rotation.fromRotation;
        style.toRotation = toRotation;
        style.pointAngles = angles;
        if (!sameFrames){
            style.frames.resize(frameCount);
            for (size_t i = 0; i < frameCount; ++i)
                style.frames[i] = pointFrame(points, sprite.frames[i]).getVector();
        }
    }
}

float ActionSystem::getParticleCycleDuration(ParticlesComponent& particles){
    float cycleDuration = 0.0f;
    if (particles.rate > 0){
        cycleDuration = std::max(cycleDuration, (float)particles.maxParticles / (float)particles.rate);
    }
    for (ParticleBurst& burst : particles.bursts){
        cycleDuration = std::max(cycleDuration, burst.time);
    }
    if (cycleDuration <= 0.0f && !particles.bursts.empty()){
        cycleDuration = std::max(0.0001f, particles.lifeInitializer.maxLife);
    }
    return cycleDuration;
}

void ActionSystem::syncParticleInstance(size_t idx, ParticlesComponent& particles, InstancedMeshComponent& instmesh, Transform* targetTransform){
    ParticleData& particle = particles.particles[idx];
    InstanceData& instance = instmesh.instances[idx];

    instance.position = getParticleDisplayPosition(particles, targetTransform, particle.position);
    instance.rotation = getParticleDisplayRotation(particles, targetTransform, particle.rotation);
    instance.scale = getParticleDisplayScale(particles, targetTransform, particle.scale);
}

void ActionSystem::syncParticlePoint(size_t idx, ParticlesComponent& particles, PointsComponent& points, Transform* targetTransform){
    points.points[idx].position = getParticleDisplayPosition(particles, targetTransform, particles.particles[idx].position);
}


ActionSystem::ActionSystem(Scene* scene): SubSystem(scene){
    signature.set(scene->getComponentId<ActionComponent>());
}

void ActionSystem::actionStart(Entity entity, bool newRun){
    ActionComponent& action = scene->getComponent<ActionComponent>(entity);
    Signature signature = scene->getSignature(entity);

    // started again before the stop of its end, it keeps running
    endedAnimations.erase(std::remove(endedAnimations.begin(), endedAnimations.end(), entity), endedAnimations.end());

    // a paused action resumes where it was
    float startTime = 0;
    if (action.state == ActionState::Stopped && newRun){
        // editor previews start at the beginning
        action.phase = 0;
        if (!previewing){
            action.phase = action.randomStart ? getDuration(entity) * (float)(rand() / (RAND_MAX + 1.0)) : action.startOffset;
        }
        action.timecount = action.phase;
        action.ended = false;
        startTime = action.phase;

        if (AnimationComponent* animcomp = scene->findComponent<AnimationComponent>(entity)){
            for (ActionFrame& frame : animcomp->actions){
                frame.started = false;
            }
        }

        KeyframeTracksComponent* keyframe = scene->findComponent<KeyframeTracksComponent>(entity);
        if (keyframe && keyframe->relative){
            keyframe->hasBase = getRelativeTrackPose(action.target, keyframe->basePosition, keyframe->baseRotation, keyframe->baseScale);
        }
    }

    // a cycle begins, unless it only holds its end
    AnimationComponent* starting = scene->findComponent<AnimationComponent>(entity);
    if (starting && action.state == ActionState::Stopped && !action.ended){
        for (ActionFrame& frame : starting->actions){
            frame.time = -1;
        }
    }

    const bool resume = action.state == ActionState::Paused;

    // on its own it runs at its speed, an owning animation sets this after the start
    if (action.state == ActionState::Stopped){
        action.parentSpeed = 1;
    }

    // Reset blend weight to full when an animation starts without a pending fade
    // (a fade-in sets weight/fadeSpeed before triggering start, so preserve those).
    if (signature.test(scene->getComponentId<AnimationComponent>())){
        AnimationComponent& animcomp = scene->getComponent<AnimationComponent>(entity);
        // a resume keeps its weight, and onStart can still set one
        if (!resume && (animcomp.fadeSpeed <= 0.0f || animcomp.stopOnFadeOut) && !animcomp.keepWeight){
            animcomp.weight = 1.0f;
            animcomp.fadeTarget = 1.0f;
            animcomp.fadeSpeed = 0.0f;
            animcomp.stopOnFadeOut = false;
        }
        animcomp.keepWeight = false;
    }

    actionComponentStart(action);

    // onStart may destroy the entity, add components that move this one, or
    // stop or pause it, which the setup below would undo
    ActionComponent* started = findAction(entity);
    if (!started || started->state != ActionState::Running){
        return;
    }
    const Entity target = started->target;
    signature = scene->getSignature(entity);

    if (target != NULL_ENTITY && scene->isEntityCreated(target)){
        Signature targetSignature = scene->getSignature(target);

        if (signature.test(scene->getComponentId<SpriteAnimationComponent>())){
            SpriteAnimationComponent& spriteanim = scene->getComponent<SpriteAnimationComponent>(entity);
            if (hasFrames(targetSignature)){
                // frames changed while paused start over
                if (resume && (unsigned int)spriteanim.frameIndex < spriteanim.framesSize &&
                        (unsigned int)spriteanim.frameTimeIndex < spriteanim.framesTimeSize){
                    // shown again, another animation may have changed the frame meanwhile
                    setTargetFrame(target, spriteanim);
                }else if (newRun){
                    spriteActionStart(target, spriteanim);
                    // the first update skips the frames before the start time
                    spriteanim.spriteFrameCount = startTime * 1000;
                }
            }
        }

        // a paused emitter keeps its particles and the bursts to come
        if (!resume && signature.test(scene->getComponentId<ParticlesComponent>())){
            ParticlesComponent& particles = scene->getComponent<ParticlesComponent>(entity);
            if (targetSignature.test(scene->getComponentId<MeshComponent>())) {
                MeshComponent& mesh = scene->getComponent<MeshComponent>(target);

                scene->getSystem<MeshSystem>()->createInstancedMesh(target);
                targetSignature = scene->getSignature(target);

                InstancedMeshComponent& instmesh = scene->getComponent<InstancedMeshComponent>(target);

                particleActionStart(particles, instmesh, mesh);
            }
            if (targetSignature.test(scene->getComponentId<PointsComponent>()) ){
                PointsComponent& points = scene->getComponent<PointsComponent>(target);

                particleActionStart(particles, points);

            }
            restartEmitter(particles, startTime);
        }
    }
}

void ActionSystem::actionComponentStart(ActionComponent& action){
    action.state = ActionState::Running;
    action.startTrigger = false;

    if (!action.ended){
        action.onStart.call();
    }
}

void ActionSystem::actionStop(Entity entity, bool ended){
    if (entity == NULL_ENTITY || !scene->isEntityCreated(entity)){
        return;
    }

    ActionComponent* action = scene->findComponent<ActionComponent>(entity);
    if (!action){
        return;
    }

    // Snapshot everything needed after onStop before invoking user code. A callback
    // may clear animation frames, remove components, or destroy this entity.
    std::vector<Entity> animationChildren;
    if (AnimationComponent* animcomp = scene->findComponent<AnimationComponent>(entity)){
        animationChildren = animationChildEntities(*animcomp);

        // Reset runtime fade state before callbacks. A callback may deliberately
        // start/fade the animation again, in which case its newer state is kept.
        // One that ended while it faded out goes on with its last pose.
        if (!animcomp->stopOnFadeOut || !animationEnded(entity)){
            animcomp->fadeSpeed = 0.0f;
            animcomp->stopOnFadeOut = false;
            // a weight set for the next start stays
            if (!animcomp->keepWeight){
                animcomp->weight = 0.0f;
                animcomp->fadeTarget = 0.0f;
            }
        }
    }

    // Also before callbacks, so a restart from onStop keeps its start offset
    if (SpriteAnimationComponent* spriteanim = scene->findComponent<SpriteAnimationComponent>(entity)){
        spriteActionStop(*spriteanim);
    }

    actionComponentStop(*action, ended);
    animationStopChildren(animationChildren, ended);

    if (!scene->isEntityCreated(entity)){
        return;
    }

    if (TimedActionComponent* timedaction = scene->findComponent<TimedActionComponent>(entity)){
        timedActionStop(*timedaction);
    }
}

void ActionSystem::actionComponentStop(ActionComponent& action, bool ended){
    action.state = ActionState::Stopped;
    action.stopTrigger = false;
    action.timecount = 0;

    if (!std::exchange(action.ended, ended)){
        action.onStop.call();
    }
}

void ActionSystem::actionPause(Entity entity){
    if (entity == NULL_ENTITY || !scene->isEntityCreated(entity)){
        return;
    }

    ActionComponent* action = scene->findComponent<ActionComponent>(entity);
    if (!action){
        return;
    }

    // Snapshot child tracks before onPause callbacks, mirroring actionStop.
    std::vector<Entity> animationChildren;
    if (AnimationComponent* animcomp = scene->findComponent<AnimationComponent>(entity)){
        animationChildren = animationChildEntities(*animcomp);
    }

    actionComponentPause(*action);
    animationPauseChildren(animationChildren);
}

void ActionSystem::actionComponentPause(ActionComponent& action){
    action.state = ActionState::Paused;
    action.pauseTrigger = false;

    action.onPause.call();
}

void ActionSystem::actionUpdate(double dt, ActionComponent& action){
    action.timecount += dt * action.speed * action.parentSpeed;

    action.onStep.call();
}

void ActionSystem::animationUpdate(double dt, Entity entity, ActionComponent& actionRef, AnimationComponent& animRef){
    // pointers, so they can be looked up again after a child's onStart
    ActionComponent* action = &actionRef;
    AnimationComponent* animcomp = &animRef;

    // a stop cancelled by a start leaves no weight for a later one
    if (!action->stopTrigger){
        animcomp->keepWeight = false;
    }

    animcomp->fadingOut = animcomp->stopOnFadeOut;

    int totalActionsPassed = 0;
    float actionsEnd = 0; // last frame end, used to wrap a loop
    const bool backwards = action->speed * action->parentSpeed < 0;

    // Advance the blend weight toward its fade target. Child actions inherit this
    // weight so their sampled poses are combined by flushPoseBlend() into a smooth
    // weighted average, producing crossfades between overlapping animations.
    if (animcomp->fadeSpeed > 0.0f){
        float step = (float)(animcomp->fadeSpeed * dt);
        if (animcomp->weight < animcomp->fadeTarget){
            animcomp->weight = std::min(animcomp->fadeTarget, animcomp->weight + step);
        }else if (animcomp->weight > animcomp->fadeTarget){
            animcomp->weight = std::max(animcomp->fadeTarget, animcomp->weight - step);
        }

        if (animcomp->weight == animcomp->fadeTarget){
            animcomp->fadeSpeed = 0.0f; // fade finished
        }

        if (animcomp->weight <= 0.0f && animcomp->stopOnFadeOut){
            actionStop(entity);
            return;
        }
    }

    // an animation cut by its duration gives its children that time, not the overshoot
    if (!animcomp->loop && animcomp->duration >= 0 && action->timecount > animcomp->duration){
        action->timecount = animcomp->duration;
    }

    for (int i = 0; i < animcomp->actions.size(); i++){

        float timeDiff = action->timecount - animcomp->actions[i].startTime;

        // one whose entity is gone counts as passed, without an error each frame
        if (!scene->isEntityCreated(animcomp->actions[i].action)){
            totalActionsPassed++;
            continue;
        }

        Signature isignature = scene->getSignature(animcomp->actions[i].action);

        if (isignature.test(scene->getComponentId<ActionComponent>())){

            const float lastTime = std::exchange(animcomp->actions[i].time, timeDiff);
            if (timeDiff >= 0) {
                const Entity child = animcomp->actions[i].action;
                ActionComponent* iaction = &scene->getComponent<ActionComponent>(child);
                // an action that ended starts again every frame to hold its last value,
                // and again on each loop, only its first start is a new run (also when
                // it was already running, it keeps the start it had)
                bool newRun = !animcomp->actions[i].started;
                animcomp->actions[i].started = true;
                // the animation came to it, or went round
                const bool newCycle = lastTime < 0 || (timeDiff < lastTime && !backwards);
                // its end of the cycle before is told in this update, it starts in the next
                if (newCycle && animationEnded(child)){
                    animcomp->actions[i].time = -1;
                }
                const bool restart = newCycle && std::exchange(iaction->ended, false);
                // an emitter has no last value to hold
                const bool isEmitter = isignature.test(scene->getComponentId<ParticlesComponent>());
                if (restart || (iaction->state != ActionState::Running && !(isEmitter && iaction->ended))) {
                    actionStart(child, newRun);

                    // its onStart may destroy entities, add components that move
                    // this animation, its action or the child's, stop or pause
                    // either of them, or change the frames
                    action = findAction(entity);
                    animcomp = action ? scene->findComponent<AnimationComponent>(entity) : nullptr;
                    if (!animcomp || action->state != ActionState::Running){
                        return;
                    }
                    iaction = findAction(child);
                    if (!iaction || iaction->state != ActionState::Running ||
                            i >= (int)animcomp->actions.size() || animcomp->actions[i].action != child){
                        continue;
                    }
                }

                float time = iaction->phase + timeDiff * iaction->speed;
                if (ParticlesComponent* emitter = isEmitter ? scene->findComponent<ParticlesComponent>(child) : nullptr){
                    // one that loops goes round by itself, and only starts over with the
                    // animation if it is at another point of its cycle
                    const float cycle = emitter->loop ? getParticleCycleDuration(*emitter) : 0;
                    const bool inStep = cycle > 0 && emitter->emitter && !restart &&
                        std::abs(std::remainder(time - iaction->timecount, cycle)) < 0.001f;
                    if (newCycle && !inStep){
                        restartEmitter(*emitter, iaction->phase);
                    }else if (cycle > 0){
                        time = iaction->timecount;
                    }
                }
                iaction->timecount = time;
                iaction->nextTime = 0;
                iaction->weight = animcomp->weight;
                iaction->parentSpeed = action->speed * action->parentSpeed;

                const float duration = getFrameDuration(animcomp->actions[i]);
                if (isignature.test(scene->getComponentId<AnimationComponent>())){
                    setNestedTime(child, *iaction, newCycle ? time : iaction->phase + lastTime * iaction->speed, duration);
                }else if (isignature.test(scene->getComponentId<SpriteAnimationComponent>())){
                    // its onStart may have removed it
                    if (SpriteAnimationComponent* spriteanim = scene->findComponent<SpriteAnimationComponent>(child)){
                        spriteanim->timeSet = true;
                    }
                }

                float frameDuration = duration / iaction->speed;
                actionsEnd = std::max(actionsEnd, animcomp->actions[i].startTime + frameDuration);

                if (timeDiff > frameDuration) {
                    totalActionsPassed++;
                }
            }

        }

    }

    bool actionsPassed = totalActionsPassed == animcomp->actions.size();
    // timecount already runs at the action's speed
    bool durationPassed = animcomp->duration >= 0 && action->timecount >= animcomp->duration;
    // goes round with the animation it is in
    float nextTime = std::exchange(action->nextTime, 0.0f);

    if (actionsPassed || durationPassed) {
        if (!animcomp->loop) {
            endedAnimations.push_back(entity);
            //onFinish.call(object);
        }else{
            float loopDuration = durationPassed ? animcomp->duration : actionsEnd;

            // keep the overshoot, or the cycle gets longer at lower frame rates
            if (loopDuration > 0 && action->timecount >= loopDuration){
                action->timecount = std::fmod(action->timecount, loopDuration);
                if (nextTime <= 0) nextTime = action->timecount;
            }else{
                action->timecount = 0;
            }
        }
    }

    // its actions end now but show the next cycle, or the last pose would show twice.
    // One that starts later in it would mix its last pose with the new ones
    if (nextTime > 0 && std::all_of(animcomp->actions.begin(), animcomp->actions.end(),
            [nextTime](const ActionFrame& frame){ return nextTime > frame.startTime; })){
        for (const ActionFrame& frame : animcomp->actions){
            if (ActionComponent* iaction = findAction(frame.action)){
                const float time = iaction->phase + (nextTime - frame.startTime) * iaction->speed;
                iaction->nextTime = getNestedTime(frame.action, *iaction, time, getFrameDuration(frame));
            }
        }
    }
}

void ActionSystem::setNestedTime(Entity entity, ActionComponent& action, float lastTime, float duration){
    AnimationComponent* animcomp = scene->findComponent<AnimationComponent>(entity);
    if (!animcomp){
        return;
    }

    if (!previewing && animcomp->nestedUpdate != updateCount){
        animcomp->nestedUpdate = updateCount;
        nestedAnimations.push_back(entity);
    }

    const float time = getNestedTime(entity, action, action.timecount, duration);
    // it went round between two updates: as a loop of its own, it passes its end and shows the next cycle
    if (action.timecount > lastTime && time < getNestedTime(entity, action, lastTime, duration)){
        action.nextTime = time;
        action.timecount = time + getDuration(entity);
    }else{
        action.timecount = time;
    }
}

float ActionSystem::getNestedTime(Entity entity, const ActionComponent& action, float time, float duration){
    AnimationComponent* animcomp = scene->findComponent<AnimationComponent>(entity);
    if (!animcomp || !animcomp->loop || action.speed < 0){
        return time;
    }

    float cycle = getDuration(entity);
    if (cycle <= 0){
        return time;
    }

    // a loop repeats inside its frame, at least once, and holds where the frame ends
    time = std::min(time, std::max(action.phase + duration, cycle));
    if (time > cycle){
        time = std::fmod(time, cycle);
        // whole cycles end on the last pose
        if (time < 0.0001f){
            time = cycle;
        }
    }
    return time;
}

void ActionSystem::animationRestart(Entity entity){
    ActionComponent* action = findAction(entity);
    AnimationComponent* animcomp = action ? scene->findComponent<AnimationComponent>(entity) : nullptr;
    if (!animcomp){
        return;
    }

    // before the stop of its end, it keeps running
    endedAnimations.erase(std::remove(endedAnimations.begin(), endedAnimations.end(), entity), endedAnimations.end());

    action->timecount = action->phase;
    for (ActionFrame& frame : animcomp->actions){
        frame.time = -1;
    }

    // a snapshot, onStop may change the frames
    for (Entity child : animationChildEntities(*animcomp)){
        ActionComponent* iaction = findAction(child);
        if (!iaction || iaction->state == ActionState::Stopped){
            continue;
        }
        if (ParticlesComponent* particles = scene->findComponent<ParticlesComponent>(child)){
            // the ones already born live on
            particles->emitter = false;
        }else if (scene->findComponent<AnimationComponent>(child)){
            actionComponentStop(*iaction, false);
            animationRestart(child);
        }else{
            actionStop(child);
        }
    }
}

void ActionSystem::processAnimation(double dt, Entity entity){
    ActionComponent* action = findAction(entity);
    if (action){
        action = actionStateChange(entity, *action);
    }

    // the callbacks may have moved the animation too
    AnimationComponent* animcomp = action ? scene->findComponent<AnimationComponent>(entity) : nullptr;
    if (animcomp && action->state == ActionState::Running){
        animationUpdate(dt, entity, *action, *animcomp);
    }else if (animcomp && action->state == ActionState::Stopped){
        fadeLastPose(dt, *action, *animcomp);
    }
}

void ActionSystem::fadeLastPose(double dt, const ActionComponent& action, AnimationComponent& animcomp){
    if (!animcomp.stopOnFadeOut){
        return;
    }
    animcomp.weight -= animcomp.fadeSpeed * dt;
    if (animcomp.weight <= 0.0f || action.stopTrigger){
        animcomp.weight = 0.0f;
        animcomp.fadeSpeed = 0.0f;
        animcomp.stopOnFadeOut = false;
        return;
    }

    for (const ActionFrame& frame : animcomp.actions){
        ActionComponent* action = frame.started ? findAction(frame.action) : nullptr;
        KeyframeTracksComponent* keyframe = action ? scene->findComponent<KeyframeTracksComponent>(frame.action) : nullptr;
        if (keyframe && scene->isEntityCreated(action->target)){
            tracksUpdate(frame.action, scene->getSignature(frame.action), scene->getSignature(action->target), *keyframe, action->target, animcomp.weight);
        }
    }
}

void ActionSystem::updateAnimations(double dt){
    updateCount++;
    lastNestedAnimations.swap(nestedAnimations);
    nestedAnimations.clear();

    // grows while it runs, an animation always after the one it is in
    size_t next = 0;
    auto processNested = [&](){
        while (next < nestedAnimations.size()){
            processAnimation(dt, nestedAnimations[next++]);
        }
    };

    auto animations = scene->getComponentArray<AnimationComponent>();
    for (int i = 0; i < animations->size(); i++){
        const unsigned int nestedUpdate = animations->getComponentFromIndex(i).nestedUpdate;
        if (nestedUpdate != updateCount && nestedUpdate != updateCount - 1){
            processAnimation(dt, animations->getEntity(i));
        }
    }
    processNested();

    // the ones no animation set this time run on their own again
    for (Entity entity : lastNestedAnimations){
        AnimationComponent* animcomp = scene->isEntityCreated(entity) ? scene->findComponent<AnimationComponent>(entity) : nullptr;
        if (animcomp && animcomp->nestedUpdate == updateCount - 1){
            processAnimation(dt, entity);
            processNested();
        }
    }
}

std::vector<Entity> ActionSystem::animationChildEntities(const AnimationComponent& animcomp){
    std::vector<Entity> children;
    children.reserve(animcomp.actions.size());
    for (const ActionFrame& frame : animcomp.actions){
        children.push_back(frame.action);
    }
    return children;
}

void ActionSystem::stopEndedAnimations(){
    // taken one at a time: an onStop may start one that is still listed
    while (!endedAnimations.empty()){
        Entity entity = endedAnimations.front();

        ActionComponent* action = findAction(entity);
        if (action && action->state == ActionState::Running){
            actionStop(entity, true);
        }
        endedAnimations.erase(std::remove(endedAnimations.begin(), endedAnimations.end(), entity), endedAnimations.end());
    }
}

bool ActionSystem::animationEnded(Entity entity) const{
    return std::find(endedAnimations.begin(), endedAnimations.end(), entity) != endedAnimations.end();
}

void ActionSystem::animationStopChildren(const std::vector<Entity>& children, bool ended){
    // Child tracks are regular actions and are also visited by the system's
    // all-actions pass. The entity list is a pre-callback snapshot, so callbacks
    // may safely mutate or clear the parent's action frames while children stop.
    for (Entity child : children){
        if (child == NULL_ENTITY || !scene->isEntityCreated(child)){
            continue;
        }

        ActionComponent* childAction = scene->findComponent<ActionComponent>(child);
        if (!childAction){
            continue;
        }

        if (childAction->state == ActionState::Running || childAction->state == ActionState::Paused){
            actionStop(child, ended);
        }
    }
}

void ActionSystem::animationPauseChildren(const std::vector<Entity>& children){
    // Child tracks advance on their own in the all-actions pass, so a paused clip
    // would keep animating unless its children pause with it. animationUpdate
    // restarts them when the parent resumes.
    for (Entity child : children){
        if (child == NULL_ENTITY || !scene->isEntityCreated(child)){
            continue;
        }

        ActionComponent* childAction = scene->findComponent<ActionComponent>(child);
        if (!childAction){
            continue;
        }

        if (childAction->state == ActionState::Running){
            actionPause(child);
        }
    }
}

// a sprite or a UI image
bool ActionSystem::hasFrames(Signature signature) const{
    return signature.test(scene->getComponentId<ImageComponent>()) ||
        (signature.test(scene->getComponentId<SpriteComponent>()) && signature.test(scene->getComponentId<MeshComponent>()));
}

void ActionSystem::setTargetFrame(Entity target, SpriteAnimationComponent& spriteanim){
    // entries past framesSize are stale or unset
    if (!spriteanim.frames.validIndex(spriteanim.frameIndex) || (unsigned int)spriteanim.frameIndex >= spriteanim.framesSize) {
        return;
    }

    int frameId = spriteanim.frames[spriteanim.frameIndex];
    if (ImageComponent* img = scene->findComponent<ImageComponent>(target)) {
        // one without a rect has left its sheet
        if (frameId >= 0 && (size_t)frameId < img->frames.size() && !img->frames[frameId].rect.isZero() && img->frame != img->frames[frameId]) {
            img->frame = img->frames[frameId];
            img->needUpdatePatches = true;
        }
        return;
    }

    SpriteComponent& sprite = scene->getComponent<SpriteComponent>(target);
    MeshComponent& mesh = scene->getComponent<MeshComponent>(target);
    if (mesh.numSubmeshes <= 0 || frameId < 0 || (unsigned int)frameId >= sprite.numFramesRect) {
        return;
    }

    MeshSystem::setSpriteFrame(mesh, sprite, sprite.framesRect[frameId]);
}

void ActionSystem::spriteActionStart(Entity target, SpriteAnimationComponent& spriteanim){
    spriteanim.frameIndex = 0;
    spriteanim.frameTimeIndex = 0;
    spriteanim.spriteFrameCount = 0;

    setTargetFrame(target, spriteanim);
}

// The sprite keeps the frame it shows. Writing it again would overwrite the first
// frame of another animation started on the same sprite in this update.
void ActionSystem::spriteActionStop(SpriteAnimationComponent& spriteanim){
    spriteanim.frameTimeIndex = 0;
    spriteanim.spriteFrameCount = 0;
}

bool ActionSystem::spriteActionUpdate(double dt, Entity entity, ActionComponent& action, SpriteAnimationComponent& spriteanim, float nextTime){
    if (spriteanim.timeSet){
        spriteanim.timeSet = false;
        const bool finished = spriteActionSeek(action, spriteanim);
        if (nextTime > 0){
            action.timecount = nextTime;
            spriteActionSeek(action, spriteanim);
        }
        setTargetFrame(action.target, spriteanim);

        if (finished){
            actionStop(entity, true);
        }
        return finished;
    }

    // a negative speed holds the frame, zero time frames included
    double step = dt * action.speed * action.parentSpeed;
    if (step <= 0){
        return false;
    }

    spriteanim.spriteFrameCount += step * 1000;
    while (spriteanim.spriteFrameCount >= spriteanim.framesTime[spriteanim.frameTimeIndex]) {

        int frameTime = spriteanim.framesTime[spriteanim.frameTimeIndex];
        // a negative time would add to the count, it is a zero time frame
        if (frameTime > 0)
            spriteanim.spriteFrameCount -= frameTime;

        spriteanim.frameIndex++;
        spriteanim.frameTimeIndex++;

        if (spriteanim.frameIndex >= spriteanim.framesSize){
            spriteanim.frameIndex = 0;
            spriteanim.frameTimeIndex = 0;
            if (spriteanim.loop){
                action.timecount = 0;
            }
        }
        
        if (spriteanim.frameTimeIndex >= spriteanim.framesTimeSize)
            spriteanim.frameTimeIndex = 0;

        setTargetFrame(action.target, spriteanim);

        // checked after the wrap so a single frame animation also stops
        if (!spriteanim.loop && spriteanim.frameIndex == spriteanim.framesSize - 1) {
            actionStop(entity, true);
            return true;
        }

        // zero time frames advance once per update
        if (frameTime <= 0)
            break;
    }

    return false;
}

// the frame of the action's time, which an animation can hold or take back
bool ActionSystem::spriteActionSeek(const ActionComponent& action, SpriteAnimationComponent& spriteanim){
    if (spriteanim.framesSize == 0 || spriteanim.framesTimeSize == 0){
        return false;
    }

    auto frameTime = [&](unsigned int frame){
        return std::max(0, spriteanim.framesTime[frame % spriteanim.framesTimeSize]);
    };

    double time = std::max(0.0, action.timecount * 1000.0);
    if (spriteanim.loop){
        double total = 0;
        for (unsigned int i = 0; i < spriteanim.framesSize; i++){
            total += frameTime(i);
        }
        time = (total > 0) ? std::fmod(time, total) : 0;
    }

    unsigned int frame = 0;
    while (frame + 1 < spriteanim.framesSize && time >= frameTime(frame)){
        time -= frameTime(frame++);
    }

    spriteanim.frameIndex = frame;
    spriteanim.frameTimeIndex = frame % spriteanim.framesTimeSize;
    spriteanim.spriteFrameCount = (float)time;

    return !spriteanim.loop && frame == spriteanim.framesSize - 1;
}

void ActionSystem::timedActionStop(TimedActionComponent& timedaction){
    timedaction.time = 0;
    timedaction.value = 0;
}

bool ActionSystem::timedActionTime(ActionComponent& action, TimedActionComponent& timedaction){
    // timecount already runs at the action's speed
    float duration = timedaction.duration;
    // ping-pong comes back to time 0 in twice the duration
    float period = timedaction.pingPong ? duration * 2 : duration;
    bool finished = false;

    if (duration > 0) {

        if (action.timecount >= period){
            if (!timedaction.loop){
                action.timecount = period;
                finished = true;
            }else{
                // a step can be longer than a period
                action.timecount = std::fmod(action.timecount, period);
            }
        }else if (action.timecount < 0){
            // a negative speed plays it back to the start
            action.timecount = 0;
        }

        timedaction.time = action.timecount / duration;
        if (timedaction.pingPong && timedaction.time > 1){
            timedaction.time = 2 - timedaction.time;
        }
    } else {
        timedaction.time = timedaction.pingPong ? 0 : 1;
        finished = !timedaction.loop;
    }

    return finished;
}

void ActionSystem::positionActionUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, PositionActionComponent& posaction, Transform& transform){
    Vector3 position = (posaction.endPosition - posaction.startPosition) * timedaction.value;
    transform.position = posaction.startPosition + position;
    transform.needUpdate = true;
}

void ActionSystem::rotationActionUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, RotationActionComponent& rotaction, Transform& transform){
    if (rotaction.spin){
        // a slerp between two rotations never turns more than half a turn
        Vector3 axis = rotaction.axis;
        if (axis.length() > 0){
            axis.normalize();
            transform.rotation = rotaction.startRotation * Quaternion(Angle::degToDefault(rotaction.angle * timedaction.value), axis);
        }
    }else{
        transform.rotation = Quaternion::slerp(timedaction.value, rotaction.startRotation, rotaction.endRotation, rotaction.shortestPath);
    }
    transform.needUpdate = true;
}

void ActionSystem::scaleActionUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, ScaleActionComponent& scaleaction, Transform& transform){
    Vector3 scale = (scaleaction.endScale - scaleaction.startScale) * timedaction.value;
    transform.scale = scaleaction.startScale + scale;
    transform.needUpdate = true;
}

void ActionSystem::colorActionMeshUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, ColorActionComponent& coloraction, MeshComponent& mesh){
    Vector3 color = (coloraction.endColor - coloraction.startColor) * timedaction.value;
    if (coloraction.useSRGB){
        mesh.submeshes[0].material.baseColorFactor = Color::sRGBToLinear(coloraction.startColor + color);
    }else{
        mesh.submeshes[0].material.baseColorFactor = coloraction.startColor + color;
    }
}

void ActionSystem::colorActionUIUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, ColorActionComponent& coloraction, UIComponent& ui){
    Vector3 color = (coloraction.endColor - coloraction.startColor) * timedaction.value;
    if (coloraction.useSRGB){
        ui.color = Color::sRGBToLinear(coloraction.startColor + color);
    }else{
        ui.color = coloraction.startColor + color;
    }
}

void ActionSystem::alphaActionMeshUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, AlphaActionComponent& alphaaction, MeshComponent& mesh){
    float alpha = (alphaaction.endAlpha - alphaaction.startAlpha) * timedaction.value;

    mesh.submeshes[0].material.baseColorFactor.w = alphaaction.startAlpha + alpha;
}

void ActionSystem::alphaActionUIUpdate(double dt, ActionComponent& action, TimedActionComponent& timedaction, AlphaActionComponent& alphaaction, UIComponent& ui){
    float alpha = (alphaaction.endAlpha - alphaaction.startAlpha) * timedaction.value;

    ui.color.w = alphaaction.startAlpha + alpha;
}

int ActionSystem::findUnusedParticle(ParticlesComponent& particles){

    for (int i=particles.lastUsedParticle; i<particles.particles.size(); i++){
        if (particles.particles[i].life <= particles.particles[i].time){
            particles.lastUsedParticle = i;
            return i;
        }
    }

    if (particles.loop){
        for (int i=0; i<particles.lastUsedParticle; i++){
            if (particles.particles[i].life <= particles.particles[i].time){
                particles.lastUsedParticle = i;
                return i;
            }
        }
    }

    return -1;
}

float ActionSystem::getFloatInitializerValue(float& min, float& max){
    if (min != max) {
        return min + ((max - min) * (float) rand() / (float) RAND_MAX);
    }
    return max;
}

Vector3 ActionSystem::getVector3InitializerValue(Vector3& min, Vector3& max, bool linearSort){
    if (min != max) {
        if (!linearSort){
            return Vector3( min.x + ((max.x - min.x) * (float) rand() / (float) RAND_MAX),
                            min.y + ((max.y - min.y) * (float) rand() / (float) RAND_MAX),
                            min.z + ((max.z - min.z) * (float) rand() / (float) RAND_MAX));
        }else{
            float factor = (float) rand() / (float) RAND_MAX;

            return Vector3( min.x + ((max.x - min.x) * factor),
                            min.y + ((max.y - min.y) * factor),
                            min.z + ((max.z - min.z) * factor));
        }
    }
    return max;
}

Quaternion ActionSystem::getQuaternionInitializerValue(Quaternion& min, Quaternion& max, bool shortestPath){
    if (min != max) {
        return Quaternion::slerp((float) rand() / (float) RAND_MAX, min, max, shortestPath);
    }
    return max;
}

Rect ActionSystem::getSpriteInitializerValue(std::vector<int>& frames, SpriteComponent& sprite){
    if (frames.size() > 0){
        int id = frames[int(frames.size()*rand()/(RAND_MAX + 1.0))];

        if (sprite.framesRect.validIndex(id) && (unsigned int)id < sprite.numFramesRect){
            return sprite.framesRect[id].rect;
        }
    }

    return Rect(0,0,1,1);
}

Rect ActionSystem::getSpriteInitializerValue(std::vector<int>& frames, PointsComponent& points){
    if (frames.size() > 0){
        int id = frames[int(frames.size()*rand()/(RAND_MAX + 1.0))];

        if (points.framesRect.validIndex(id) && (unsigned int)id < points.numFramesRect){
            return points.framesRect[id].rect;
        }
    }

    return Rect(0,0,1,1);
}

void ActionSystem::applyParticleInitializers(size_t idx, ParticlesComponent& particles, InstancedMeshComponent& instmesh, SpriteComponent* sprite, Transform* targetTransform){
    ParticleLifeInitializer& lifeInit = particles.lifeInitializer;
    particles.particles[idx].life = getFloatInitializerValue(lifeInit.minLife, lifeInit.maxLife);

    ParticlePositionInitializer& posInit = particles.positionInitializer;
    Vector3 position = samplePositionInitializer(posInit);
    particles.particles[idx].position = getParticleSimulationPosition(particles, targetTransform, position);

    ParticleVelocityInitializer& velInit = particles.velocityInitializer;
    Vector3 velocity = getVector3InitializerValue(velInit.minVelocity, velInit.maxVelocity, false);
    particles.particles[idx].velocity = getParticleSimulationDirection(particles, targetTransform, velocity);

    ParticleAccelerationInitializer& accInit = particles.accelerationInitializer;
    Vector3 acceleration = getVector3InitializerValue(accInit.minAcceleration, accInit.maxAcceleration, false);
    particles.particles[idx].acceleration = getParticleSimulationDirection(particles, targetTransform, acceleration);

    ParticleColorInitializer& colInit = particles.colorInitializer;
    instmesh.instances[idx].color = getVector3InitializerValue(colInit.minColor, colInit.maxColor, false);
    if (colInit.useSRGB){
        instmesh.instances[idx].color = Color::sRGBToLinear(instmesh.instances[idx].color);
    }

    ParticleAlphaInitializer& alpInit = particles.alphaInitializer;
    instmesh.instances[idx].color.w = getFloatInitializerValue(alpInit.minAlpha, alpInit.maxAlpha);

    // size initializer is not applicable to instanced meshes

    if (sprite){
        ParticleSpriteInitializer& spriteInit = particles.spriteInitializer;
        instmesh.instances[idx].textureRect = getSpriteInitializerValue(spriteInit.frames, *sprite);
    }

    ParticleRotationInitializer& rotInit = particles.rotationInitializer;
    Quaternion rotation = getQuaternionInitializerValue(rotInit.minRotation, rotInit.maxRotation, rotInit.shortestPath);
    particles.particles[idx].rotation = getParticleSimulationRotation(particles, targetTransform, rotation);

    ParticleScaleInitializer& scaInit = particles.scaleInitializer;
    particles.particles[idx].scale = getVector3InitializerValue(scaInit.minScale, scaInit.maxScale, scaInit.linearSort);

    syncParticleInstance(idx, particles, instmesh, targetTransform);

}

void ActionSystem::applyParticleInitializers(size_t idx, ParticlesComponent& particles, PointsComponent& points, Transform* targetTransform){
    ParticleLifeInitializer& lifeInit = particles.lifeInitializer;
    particles.particles[idx].life = getFloatInitializerValue(lifeInit.minLife, lifeInit.maxLife);

    ParticlePositionInitializer& posInit = particles.positionInitializer;
    Vector3 position = samplePositionInitializer(posInit);
    particles.particles[idx].position = getParticleSimulationPosition(particles, targetTransform, position);

    ParticleVelocityInitializer& velInit = particles.velocityInitializer;
    Vector3 velocity = getVector3InitializerValue(velInit.minVelocity, velInit.maxVelocity, false);
    particles.particles[idx].velocity = getParticleSimulationDirection(particles, targetTransform, velocity);

    ParticleAccelerationInitializer& accInit = particles.accelerationInitializer;
    Vector3 acceleration = getVector3InitializerValue(accInit.minAcceleration, accInit.maxAcceleration, false);
    particles.particles[idx].acceleration = getParticleSimulationDirection(particles, targetTransform, acceleration);

    ParticleColorInitializer& colInit = particles.colorInitializer;
    points.points[idx].color = getVector3InitializerValue(colInit.minColor, colInit.maxColor, false);
    if (colInit.useSRGB){
        points.points[idx].color = Color::sRGBToLinear(points.points[idx].color);
    }

    ParticleAlphaInitializer& alpInit = particles.alphaInitializer;
    points.points[idx].color.w = getFloatInitializerValue(alpInit.minAlpha, alpInit.maxAlpha);

    ParticleSizeInitializer& sizeInit = particles.sizeInitializer;
    points.points[idx].size = getFloatInitializerValue(sizeInit.minSize, sizeInit.maxSize);

    ParticleSpriteInitializer& spriteInit = particles.spriteInitializer;
    points.points[idx].textureRect = getSpriteInitializerValue(spriteInit.frames, points);

    ParticleRotationInitializer& rotInit = particles.rotationInitializer;
    points.points[idx].rotation = Angle::defaultToRad(getQuaternionInitializerValue(rotInit.minRotation, rotInit.maxRotation, rotInit.shortestPath).getRoll());

    if (!points.motions.empty()){
        const auto& particle = particles.particles[idx];
        points.motions[idx] = {particle.position, particle.velocity, particle.acceleration};
    }
    syncParticlePoint(idx, particles, points, targetTransform);

    // scale initializer is not applicable to points
}

float ActionSystem::getTimeFromParticleTime(float time, float dt, float fromTime, float toTime){
    if (fromTime < toTime && time <= toTime){
        // the step that leaves the interval takes its end
        if (time + dt > toTime){
            return 1;
        }
        if (time >= fromTime){
            return (time - fromTime) / (toTime - fromTime);
        }
    }

    return -1;
}

bool ActionSystem::getParticleModifierValue(float particleTime, float dt, float fromTime, float toTime, Ease& function, float& value){
    float time = getTimeFromParticleTime(particleTime, dt, fromTime, toTime);
    if (time < 0 || time > 1){
        return false;
    }

    value = function.call(time);
    return value >= 0 && value <= 1;
}

float ActionSystem::getFloatModifierValue(float& value, float& fromValue, float& toValue){
    return fromValue + ((toValue - fromValue) * value);
}

Vector3 ActionSystem::getVector3ModifierValue(float& value, Vector3& fromValue, Vector3& toValue){
    return fromValue + ((toValue - fromValue) * value);
}

Quaternion ActionSystem::getQuaternionModifierValue(float& value, Quaternion& fromValue, Quaternion& toValue, bool shortestPath){
    return Quaternion::slerp(value, fromValue, toValue, shortestPath);
}

Rect ActionSystem::getSpriteModifierValue(float& value, std::vector<int>& frames, SpriteComponent& sprite){
    if (frames.size() > 0){
        size_t frameIndex = std::min(static_cast<size_t>(frames.size() * value), frames.size() - 1);
        int id = frames[frameIndex];

        if (sprite.framesRect.validIndex(id) && (unsigned int)id < sprite.numFramesRect){
            return sprite.framesRect[id].rect;
        }
    }

    return Rect(0,0,1,1);
}

Rect ActionSystem::getSpriteModifierValue(float& value, std::vector<int>& frames, PointsComponent& points){
    if (frames.size() > 0){
        size_t frameIndex = std::min(static_cast<size_t>(frames.size() * value), frames.size() - 1);
        int id = frames[frameIndex];

        return pointFrame(points, id);
    }

    return Rect(0,0,1,1);
}

void ActionSystem::applyParticleModifiers(size_t idx, float dt, ParticlesComponent& particles, InstancedMeshComponent& instmesh, SpriteComponent* sprite, Transform* targetTransform){
    float particleTime = particles.particles[idx].time;
    float value;

    ParticlePositionModifier& posMod = particles.positionModifier;
    if (getParticleModifierValue(particleTime, dt, posMod.fromTime, posMod.toTime, posMod.function, value)){
        particles.particles[idx].position = getParticleSimulationPosition(particles, targetTransform, getVector3ModifierValue(value, posMod.fromPosition, posMod.toPosition));
    }

    ParticleVelocityModifier& velMod = particles.velocityModifier;
    if (getParticleModifierValue(particleTime, dt, velMod.fromTime, velMod.toTime, velMod.function, value)){
        particles.particles[idx].velocity = getParticleSimulationDirection(particles, targetTransform, getVector3ModifierValue(value, velMod.fromVelocity, velMod.toVelocity));
    }

    ParticleAccelerationModifier& accMod = particles.accelerationModifier;
    if (getParticleModifierValue(particleTime, dt, accMod.fromTime, accMod.toTime, accMod.function, value)){
        particles.particles[idx].acceleration = getParticleSimulationDirection(particles, targetTransform, getVector3ModifierValue(value, accMod.fromAcceleration, accMod.toAcceleration));
    }

    if (!particles.colorGradient.stops.empty()){
        instmesh.instances[idx].color = sampleParticleColorGradient(particles.colorGradient, particleTime, particles.particles[idx].life);
    } else {
        ParticleColorModifier& colMod = particles.colorModifier;
        if (getParticleModifierValue(particleTime, dt, colMod.fromTime, colMod.toTime, colMod.function, value)){
            instmesh.instances[idx].color = getVector3ModifierValue(value, colMod.fromColor, colMod.toColor);
            if (colMod.useSRGB){
                instmesh.instances[idx].color = Color::sRGBToLinear(instmesh.instances[idx].color);
            }
        }
    }

    ParticleAlphaModifier& alpMod = particles.alphaModifier;
    if (getParticleModifierValue(particleTime, dt, alpMod.fromTime, alpMod.toTime, alpMod.function, value)){
        instmesh.instances[idx].color.w = getFloatModifierValue(value, alpMod.fromAlpha, alpMod.toAlpha);
    }

    // size modifier is not applicable to instanced meshes

    if (sprite){
        ParticleSpriteModifier& spriteMod = particles.spriteModifier;
        if (getParticleModifierValue(particleTime, dt, spriteMod.fromTime, spriteMod.toTime, spriteMod.function, value)){
            instmesh.instances[idx].textureRect = getSpriteModifierValue(value, spriteMod.frames, *sprite);
        }
    }

    ParticleRotationModifier& rotMod = particles.rotationModifier;
    if (getParticleModifierValue(particleTime, dt, rotMod.fromTime, rotMod.toTime, rotMod.function, value)){
        particles.particles[idx].rotation = getParticleSimulationRotation(particles, targetTransform, getQuaternionModifierValue(value, rotMod.fromRotation, rotMod.toRotation, rotMod.shortestPath));
    }

    ParticleScaleModifier& scaMod = particles.scaleModifier;
    if (getParticleModifierValue(particleTime, dt, scaMod.fromTime, scaMod.toTime, scaMod.function, value)){
        particles.particles[idx].scale = getVector3ModifierValue(value, scaMod.fromScale, scaMod.toScale);
    }

}

void ActionSystem::applyParticleModifiers(size_t idx, float dt, ParticlesComponent& particles, PointsComponent& points, Transform* targetTransform){
    float particleTime = particles.particles[idx].time;
    float value;

    ParticlePositionModifier& posMod = particles.positionModifier;
    if (getParticleModifierValue(particleTime, dt, posMod.fromTime, posMod.toTime, posMod.function, value)){
        particles.particles[idx].position = getParticleSimulationPosition(particles, targetTransform, getVector3ModifierValue(value, posMod.fromPosition, posMod.toPosition));
    }

    ParticleVelocityModifier& velMod = particles.velocityModifier;
    if (getParticleModifierValue(particleTime, dt, velMod.fromTime, velMod.toTime, velMod.function, value)){
        particles.particles[idx].velocity = getParticleSimulationDirection(particles, targetTransform, getVector3ModifierValue(value, velMod.fromVelocity, velMod.toVelocity));
    }

    ParticleAccelerationModifier& accMod = particles.accelerationModifier;
    if (getParticleModifierValue(particleTime, dt, accMod.fromTime, accMod.toTime, accMod.function, value)){
        particles.particles[idx].acceleration = getParticleSimulationDirection(particles, targetTransform, getVector3ModifierValue(value, accMod.fromAcceleration, accMod.toAcceleration));
    }

    if (!particles.colorGradient.stops.empty()){
        points.points[idx].color = sampleParticleColorGradient(particles.colorGradient, particleTime, particles.particles[idx].life);
    } else {
        ParticleColorModifier& colMod = particles.colorModifier;
        if (getParticleModifierValue(particleTime, dt, colMod.fromTime, colMod.toTime, colMod.function, value)){
            points.points[idx].color = getVector3ModifierValue(value, colMod.fromColor, colMod.toColor);
            if (colMod.useSRGB){
                points.points[idx].color = Color::sRGBToLinear(points.points[idx].color);
            }
        }
    }

    ParticleAlphaModifier& alpMod = particles.alphaModifier;
    if (getParticleModifierValue(particleTime, dt, alpMod.fromTime, alpMod.toTime, alpMod.function, value)){
        points.points[idx].color.w = getFloatModifierValue(value, alpMod.fromAlpha, alpMod.toAlpha);
    }

    ParticleSizeModifier& sizeMod = particles.sizeModifier;
    if (getParticleModifierValue(particleTime, dt, sizeMod.fromTime, sizeMod.toTime, sizeMod.function, value)){
        points.points[idx].size = getFloatModifierValue(value, sizeMod.fromSize, sizeMod.toSize);
    }

    ParticleSpriteModifier& spriteMod = particles.spriteModifier;
    if (getParticleModifierValue(particleTime, dt, spriteMod.fromTime, spriteMod.toTime, spriteMod.function, value)){
        points.points[idx].textureRect = getSpriteModifierValue(value, spriteMod.frames, points);
    }

    ParticleRotationModifier& rotMod = particles.rotationModifier;
    if (getParticleModifierValue(particleTime, dt, rotMod.fromTime, rotMod.toTime, rotMod.function, value)){
        points.points[idx].rotation = pointRoll(value, rotMod.fromRotation, rotMod.toRotation, rotMod.shortestPath, rotMod.pointAngles);
    }

    // scale modifier is not applicable to points
}

void ActionSystem::advanceParticle(size_t idx, float dt, ParticlesComponent& particles, InstancedMeshComponent& instmesh, SpriteComponent* sprite, Transform* targetTransform){
    float life = particles.particles[idx].life;
    float time = particles.particles[idx].time;

    if (life <= time){
        instmesh.instances[idx].visible = false;
        return;
    }

    applyParticleModifiers(idx, dt, particles, instmesh, sprite, targetTransform);

    Vector3 velocity = particles.particles[idx].velocity;
    Vector3 position = particles.particles[idx].position;
    Vector3 acceleration = particles.particles[idx].acceleration;

    velocity += acceleration * dt * 0.5f;
    position += velocity * dt;
    velocity += acceleration * dt * 0.5f;
    time += dt;

    particles.particles[idx].time = time;
    particles.particles[idx].velocity = velocity;
    particles.particles[idx].position = position;

    syncParticleInstance(idx, particles, instmesh, targetTransform);

    instmesh.instances[idx].visible = true;
    instmesh.needUpdateInstances = true;
}

void ActionSystem::advanceParticle(size_t idx, float dt, ParticlesComponent& particles, PointsComponent& points, Transform* targetTransform){
    float life = particles.particles[idx].life;
    float time = particles.particles[idx].time;

    if (life <= time){
        points.points[idx].visible = false;
        return;
    }

    if (!points.motions.empty()){
        // Sample before advancing, just like applyParticleModifiers. Keep the
        // last accepted weight outside the window and across skipped draws.
        auto& motion = points.motions[idx];
        if (points.appearance.enabled){
            auto sample = [&](auto& modifier, float& weight){
                float value;
                if (getParticleModifierValue(time, dt, modifier.fromTime, modifier.toTime, modifier.function, value))
                    weight = value;
            };
            if (points.appearance.gradient.stops.empty())
                sample(particles.colorModifier, motion.weights.x);
            else
                motion.weights.x = std::clamp(time / life, 0.0f, 1.0f);
            sample(particles.alphaModifier, motion.weights.y);
            sample(particles.sizeModifier, motion.weights.z);
            sample(particles.spriteModifier, motion.spriteWeight);
            sample(particles.rotationModifier, motion.weights.w);
        }
        motion.elapsed += dt;
        particles.particles[idx].time += dt;
        points.points[idx].visible = true;
        points.needUpdate = true;
        return;
    }

    applyParticleModifiers(idx, dt, particles, points, targetTransform);

    Vector3 velocity = particles.particles[idx].velocity;
    Vector3 position = particles.particles[idx].position;
    Vector3 acceleration = particles.particles[idx].acceleration;

    velocity += acceleration * dt * 0.5f;
    position += velocity * dt;
    velocity += acceleration * dt * 0.5f;
    time += dt;

    particles.particles[idx].time = time;
    particles.particles[idx].velocity = velocity;
    particles.particles[idx].position = position;

    syncParticlePoint(idx, particles, points, targetTransform);

    points.points[idx].visible = true;
    points.needUpdate = true;
}

void ActionSystem::particleActionStart(ParticlesComponent& particles, InstancedMeshComponent& instmesh, MeshComponent& mesh){
    // Creating particles
    particles.particles.clear();
    instmesh.instances.clear();
    instmesh.numVisible = 0;
    instmesh.motionOwner = NULL_ENTITY;
    instmesh.motionFailed = false;
    instmesh.gpuInstanceSource = NULL_ENTITY;
    for (int i = 0; i < particles.maxParticles; i++){
        particles.particles.push_back({});
        particles.particles.back().life = 0;
        particles.particles.back().time = 0;

        instmesh.instances.push_back({});
        instmesh.instances.back().visible = false;

        instmesh.needUpdateInstances = true;
    }

    if (instmesh.maxInstances != particles.maxParticles){
        instmesh.maxInstances = particles.maxParticles;
        if (mesh.loaded)
            mesh.needReload = true;
    }

    particles.emitter = true;
    particles.newParticlesCount = 0;
    particles.lastUsedParticle = 0;
    sortParticleBursts(particles);
    sortParticleColorGradient(particles);
    particles.currentBurst = 0;
}

void ActionSystem::particleActionStart(ParticlesComponent& particles, PointsComponent& points){
    if (particles.sizeInitializer.minSize == 0 && particles.sizeInitializer.maxSize == 0){
        float size = std::max(points.texture.getWidth(), points.texture.getHeight());
        particles.sizeInitializer.minSize = size;
        particles.sizeInitializer.maxSize = size;
    }

    // Creating particles
    particles.particles.clear();
    points.points.clear();
    points.numVisible = 0;
    points.motions.clear();
    points.motionOwner = NULL_ENTITY;
    points.gpuMotionActive = false;
    points.motionFailed = false;
    for (int i = 0; i < particles.maxParticles; i++){
        particles.particles.push_back({});
        particles.particles.back().life = 0;
        particles.particles.back().time = 0;

        points.points.push_back({});
        points.points.back().visible = false;

        points.needUpdate = true;
    }

    if (points.maxPoints != particles.maxParticles){
        points.maxPoints = particles.maxParticles;

        points.needReload = true;
    }

    particles.emitter = true;
    particles.newParticlesCount = 0;
    particles.lastUsedParticle = 0;
    sortParticleBursts(particles);
    sortParticleColorGradient(particles);
    particles.currentBurst = 0;
}

void ActionSystem::restartEmitter(ParticlesComponent& particles, float startTime){
    particles.emitter = true;
    particles.lastUsedParticle = 0;
    particles.currentBurst = 0;
    // bursts before the start time are already past
    while (particles.currentBurst < (int)particles.bursts.size() && particles.bursts[particles.currentBurst].time < startTime){
        particles.currentBurst++;
    }
}

void ActionSystem::particleActionReset(Entity entity){
    ActionComponent* action = scene->findComponent<ActionComponent>(entity);
    ParticlesComponent* particles = scene->findComponent<ParticlesComponent>(entity);
    if (!action || !particles) {
        return;
    }

    action->state = ActionState::Stopped;
    action->timecount = 0.0f;
    action->startTrigger = false;
    action->stopTrigger = false;
    action->pauseTrigger = false;

    particles->particles.clear();
    particles->newParticlesCount = 0.0f;
    particles->lastUsedParticle = 0;
    particles->currentBurst = 0;
    particles->emitter = false;

    if (action->target == NULL_ENTITY) {
        return;
    }

    if (PointsComponent* points = scene->findComponent<PointsComponent>(action->target)) {
        points->points.clear();
        points->motions.clear();
        points->motionOwner = NULL_ENTITY;
        points->gpuMotionActive = false;
        points->renderPoints.clear();
        points->numVisible = 0;
        points->needUpdate = true;
        points->needUpdateBuffer = true;
    }

    if (InstancedMeshComponent* instmesh = scene->findComponent<InstancedMeshComponent>(action->target)) {
        for (InstanceData& instance : instmesh->instances) {
            instance.visible = false;
        }
        instmesh->motionOwner = NULL_ENTITY;
        instmesh->gpuInstanceSource = NULL_ENTITY;
        instmesh->renderInstances.clear();
        instmesh->numVisible = 0;
        instmesh->needUpdateInstances = true;
    }
}

// The last render list counts live particles without scanning the pool again.
static bool useParticleCompute(const ParticlesComponent& particles, unsigned int visible,
                               unsigned int threshold, bool running){
    if (!particles.gpuEnabled || particles.particles.size() > 1000000) return false;
    if (particles.gpuMinParticles >= 0)
        return visible >= static_cast<unsigned int>(particles.gpuMinParticles);
    // Keep automatic emitters on compute through small changes in population.
    return visible >= (running ? threshold * 3 / 4 : threshold);
}

bool ActionSystem::particlesActionUpdate(double dt, Entity entity, Entity target, ActionComponent& action, ParticlesComponent& particles, InstancedMeshComponent& instmesh){
    // bursts follow timecount, which already runs at this speed
    dt = std::max(0.0, dt * action.speed * action.parentSpeed);
    // a negative speed takes it back to the start at most, as in timed actions
    if (action.timecount < 0){
        action.timecount = 0;
    }

    SpriteComponent* sprite = scene->findComponent<SpriteComponent>(target);
    Transform* targetTransform = scene->findComponent<Transform>(target);
    updateParticleTargetCache(particles, targetTransform);

    const bool useCompute = !instmesh.motionFailed &&
        useParticleCompute(particles, instmesh.numVisible, 10000, instmesh.motionOwner == entity);
    const Entity owner = useCompute ? entity : NULL_ENTITY;
    if (instmesh.motionOwner != owner){
        instmesh.motionOwner = owner;
        instmesh.needUpdateInstances = true;
    }

    bool existParticles = false;
    for(int i=0; i<particles.particles.size(); i++){
        if (particles.particles[i].life > particles.particles[i].time){
            advanceParticle(i, dt, particles, instmesh, sprite, targetTransform);
            existParticles = true;
        }else if (instmesh.instances[i].visible){
            // the last particles to die would otherwise stay drawn
            instmesh.instances[i].visible = false;
            instmesh.needUpdateInstances = true;
        }
    }

    // nothing is born while time stands still
    if (particles.emitter && dt > 0){
        // Bursts (process all bursts whose scheduled time has been reached)
        while (particles.currentBurst < (int)particles.bursts.size() &&
               particles.bursts[particles.currentBurst].time <= action.timecount){
            int count = sampleBurstCount(particles.bursts[particles.currentBurst]);
            for (int b = 0; b < count; b++){
                int particleIndex = findUnusedParticle(particles);
                if (particleIndex < 0) break;
                particles.particles[particleIndex].time = 0;
                applyParticleInitializers(particleIndex, particles, instmesh, sprite, targetTransform);
                existParticles = true;
            }
            particles.currentBurst++;
        }

        particles.newParticlesCount += dt * particles.rate;

        int newparticles = (int)particles.newParticlesCount;
        particles.newParticlesCount -= newparticles;
        if (newparticles > particles.maxPerUpdate)
            newparticles = particles.maxPerUpdate;

        for(int i=0; i<newparticles; i++){
            int particleIndex = findUnusedParticle(particles);

            if (particleIndex >= 0){
                particles.particles[particleIndex].time = 0;
                applyParticleInitializers(particleIndex, particles, instmesh, sprite, targetTransform);

                float spawnDt = (float)dt * (float)(newparticles - i) / (float)(newparticles + 1);
                if (spawnDt > 0.0f){
                    advanceParticle(particleIndex, spawnDt, particles, instmesh, sprite, targetTransform);
                }

                existParticles = true;
            }else{
                if (!particles.loop)
                    particles.emitter = false;
                break;
            }
        }

        // only bursts, and the last one is out
        if (!particles.loop && particles.rate <= 0 && !particles.bursts.empty() && particles.currentBurst >= (int)particles.bursts.size())
            particles.emitter = false;
    }

    if (!existParticles && !particles.emitter){
        actionStop(entity, true);
        //onFinish.call(object);
        return true;
    } else if (particles.loop) {
        float cycleDuration = getParticleCycleDuration(particles);
        if (cycleDuration > 0.0f){
            while (action.timecount >= cycleDuration) {
                action.timecount -= cycleDuration;
                particles.currentBurst = 0;
            }
        }
    }

    return false;
}

bool ActionSystem::particlesActionUpdate(double dt, Entity entity, Entity target, ActionComponent& action, ParticlesComponent& particles, PointsComponent& points){
    // bursts follow timecount, which already runs at this speed
    dt = std::max(0.0, dt * action.speed * action.parentSpeed);
    // a negative speed takes it back to the start at most, as in timed actions
    if (action.timecount < 0){
        action.timecount = 0;
    }

    Transform* targetTransform = scene->findComponent<Transform>(target);
    updateParticleTargetCache(particles, targetTransform);

    // A direct component edit can replace the quaternions after a scalar
    // setter. Check once per emitter, allowing for serialized float rounding.
    auto& rotation = particles.rotationModifier;
    if (rotation.pointAngles){
        auto matches = [](const Quaternion& q, float angle){
            return q.x == 0 && q.y == 0 && std::abs(q.z - std::sin(angle * 0.5f)) < 1e-5f &&
                std::abs(q.w - std::cos(angle * 0.5f)) < 1e-5f;
        };
        if (!matches(rotation.fromRotation, rotation.pointAngles->x) || !matches(rotation.toRotation, rotation.pointAngles->y))
            rotation.pointAngles.reset();
    }

    // Motion is ballistic. Visual modifiers can use CPU easing callbacks
    // without changing the trajectory.
    auto inactive = [](const auto& modifier){ return modifier.fromTime == modifier.toTime; };
    // Opaque Vulkan points only showed a consistent gain at the larger batch size.
    const unsigned int threshold = !points.transparent && Engine::getGraphicBackend() == GraphicBackend::VULKAN ? 10000u : 4096u;
    const bool useMotion = useParticleCompute(particles, points.numVisible, threshold, !points.motions.empty()) &&
        (!isParticleWorldSpace(particles, targetTransform) || particles.cachedTargetModelInv.isValid()) &&
        !points.motionFailed && particles.colorGradient.stops.size() <= PointAppearance::maxStops &&
        inactive(particles.positionModifier) && inactive(particles.velocityModifier) &&
        inactive(particles.accelerationModifier) &&
        (inactive(particles.spriteModifier) || particles.spriteModifier.frames.size() <= 1000000);
    updatePointAppearance(points, particles, useMotion);
    if (useMotion){
        // Match syncParticlePoint even if the emitter moves between update and draw.
        points.motionToLocal = isParticleWorldSpace(particles, targetTransform) ? particles.cachedTargetModelInv : Matrix4();
    }
    if (useMotion && points.motions.empty()){
        points.motionOwner = entity;
        points.motions.resize(particles.particles.size());
        for (size_t i = 0; i < points.motions.size(); ++i){
            auto& particle = particles.particles[i];
            points.motions[i] = {particle.position, particle.velocity, particle.acceleration};
        }
        points.needUpdate = true;
    }else if (!useMotion && !points.motions.empty()){
        // Resume from the same trajectory without reading back the GPU buffer.
        for (size_t i = 0; i < points.motions.size(); ++i){
            const auto& motion = points.motions[i];
            auto& particle = particles.particles[i];
            particle.position += pointDisplacement(motion);
            particle.velocity += motion.acceleration * motion.elapsed;
            syncParticlePoint(i, particles, points, targetTransform);
        }
        points.motions.clear();
        points.motionOwner = NULL_ENTITY;
        points.gpuMotionActive = false;
        points.needUpdate = true;
    }

    bool existParticles = false;
    for(int i=0; i<particles.particles.size(); i++){
        if (particles.particles[i].life > particles.particles[i].time){
            advanceParticle(i, dt, particles, points, targetTransform);
            existParticles = true;
        }else if (points.points[i].visible){
            // the last particles to die would otherwise stay drawn
            points.points[i].visible = false;
            points.needUpdate = true;
        }
    }

    // nothing is born while time stands still
    if (particles.emitter && dt > 0){
        // Bursts (process all bursts whose scheduled time has been reached)
        while (particles.currentBurst < (int)particles.bursts.size() &&
               particles.bursts[particles.currentBurst].time <= action.timecount){
            int count = sampleBurstCount(particles.bursts[particles.currentBurst]);
            for (int b = 0; b < count; b++){
                int particleIndex = findUnusedParticle(particles);
                if (particleIndex < 0) break;
                particles.particles[particleIndex].time = 0;
                applyParticleInitializers(particleIndex, particles, points, targetTransform);
                existParticles = true;
            }
            particles.currentBurst++;
        }

        particles.newParticlesCount += dt * particles.rate;

        int newparticles = (int)particles.newParticlesCount;
        particles.newParticlesCount -= newparticles;
        if (newparticles > particles.maxPerUpdate)
            newparticles = particles.maxPerUpdate;

        for(int i=0; i<newparticles; i++){
            int particleIndex = findUnusedParticle(particles);

            if (particleIndex >= 0){
                particles.particles[particleIndex].time = 0;
                applyParticleInitializers(particleIndex, particles, points, targetTransform);

                float spawnDt = (float)dt * (float)(newparticles - i) / (float)(newparticles + 1);
                if (spawnDt > 0.0f){
                    advanceParticle(particleIndex, spawnDt, particles, points, targetTransform);
                }

                existParticles = true;
            }else{
                if (!particles.loop)
                    particles.emitter = false;
                break;
            }
        }

        // only bursts, and the last one is out
        if (!particles.loop && particles.rate <= 0 && !particles.bursts.empty() && particles.currentBurst >= (int)particles.bursts.size())
            particles.emitter = false;
    }

    if (!existParticles && !particles.emitter){
        actionStop(entity, true);
        //onFinish.call(object);
        return true;
    } else if (particles.loop) {
        float cycleDuration = getParticleCycleDuration(particles);
        if (cycleDuration > 0.0f){
            while (action.timecount >= cycleDuration) {
                action.timecount -= cycleDuration;
                particles.currentBurst = 0;
            }
        }
    }

    return false;
}

bool ActionSystem::keyframeTime(ActionComponent& action, const KeyframeTracksComponent& keyframe){
    if (keyframe.times.empty()){
        return false;
    }

    // a looping track starts over, keeping the overshoot
    const float end = keyframe.times.back();
    if (keyframe.loop && end > 0 && action.timecount >= end){
        action.timecount = std::fmod(action.timecount, end);
    }

    return action.timecount >= end;
}

void ActionSystem::keyframeUpdate(double dt, ActionComponent& action, KeyframeTracksComponent& keyframe){
    if (keyframe.times.size() == 0)
        return;

    float currentTime = action.timecount;

    keyframe.interpolation = 0;

    keyframe.index = 0;
    while (keyframe.index < (keyframe.times.size()-1) && keyframe.times[keyframe.index] < currentTime){
        keyframe.index++;
    }

    float previousTime = 0;
    float nextTime = keyframe.times[keyframe.index];

    if (keyframe.index > 0){
        previousTime = keyframe.times[keyframe.index-1];
    }

    if (nextTime > previousTime){
        keyframe.interpolation = (currentTime - previousTime) / (nextTime - previousTime);
    }

    if (keyframe.interpolation > 1){
        keyframe.interpolation = 1;
    }

    // Per-segment easing: easings[i] shapes the segment from key i to key i+1.
    // Empty easings (e.g. GLTF LINEAR clips) keep pure linear interpolation;
    // GLTF STEP clips use EaseType::STEP here.
    if (keyframe.index > 0){
        size_t segment = (size_t)keyframe.index - 1;
        if (segment < keyframe.easings.size() && keyframe.easings[segment] != EaseType::LINEAR){
            keyframe.interpolation = Ease::getFunction(keyframe.easings[segment])(keyframe.interpolation);
        }
    }
}

// Tangent presence is what marks a track as GLTF CUBICSPLINE; editor-authored
// and GLTF LINEAR/STEP tracks keep the tangent vectors empty.
template<typename T>
static bool hasCubicSplineTangents(const KeyframeTracksComponent& keyframe, const std::vector<T>& values, const std::vector<T>& inTangents, const std::vector<T>& outTangents){
    return keyframe.index > 0 && values.size() > 0 &&
           inTangents.size() == values.size() && outTangents.size() == values.size();
}

// keyframe.index comes from the times array, which the editor can edit out of
// sync with a track's values; a track with fewer values than times must freeze
// instead of reading out of bounds.
template<typename TracksComp>
static bool trackIndexValid(const KeyframeTracksComponent& keyframe, const TracksComp& tracks){
    return !tracks.values.empty() && (size_t)keyframe.index < tracks.values.size();
}

// Sample a vector track at the current playhead: cubic Hermite when tangents
// are present, lerp otherwise.
template<typename TracksComp>
static Vector3 sampleVectorTrack(const KeyframeTracksComponent& keyframe, const TracksComp& tracks){
    Vector3 previous = tracks.values[(keyframe.index > 0) ? keyframe.index - 1 : 0];

    if (hasCubicSplineTangents(keyframe, tracks.values, tracks.inTangents, tracks.outTangents)){
        float td = keyframe.times[keyframe.index] - keyframe.times[keyframe.index-1];
        return Interpolation::cubicSpline(keyframe.interpolation, td,
                previous, tracks.outTangents[keyframe.index-1],
                tracks.values[keyframe.index], tracks.inTangents[keyframe.index]);
    }

    return previous + keyframe.interpolation * (tracks.values[keyframe.index] - previous);
}

void ActionSystem::translateTracksUpdate(KeyframeTracksComponent& keyframe, TranslateTracksComponent& translatetracks, Entity target, float weight){
    if (weight <= 0.0f || !trackIndexValid(keyframe, translatetracks))
        return;

    Vector3 value = sampleVectorTrack(keyframe, translatetracks);
    if (keyframe.relative){
        value = getRelativeTrackMatrix(target, keyframe.basePosition) * value;
    }

    TransformBlendAccum& accum = transformBlend[target];
    accum.positionSum = accum.positionSum + value * weight;
    accum.positionWeight += weight;
}

void ActionSystem::scaleTracksUpdate(KeyframeTracksComponent& keyframe, ScaleTracksComponent& scaletracks, Entity target, float weight){
    if (weight <= 0.0f || !trackIndexValid(keyframe, scaletracks))
        return;

    Vector3 value = sampleVectorTrack(keyframe, scaletracks);
    if (keyframe.relative){
        value = keyframe.baseScale * value;
    }

    TransformBlendAccum& accum = transformBlend[target];
    accum.scaleSum = accum.scaleSum + value * weight;
    accum.scaleWeight += weight;
}

void ActionSystem::rotateTracksUpdate(KeyframeTracksComponent& keyframe, RotateTracksComponent& rotatetracks, Entity target, float weight){
    if (weight <= 0.0f || !trackIndexValid(keyframe, rotatetracks))
        return;

    Quaternion previousRotation = rotatetracks.values[(keyframe.index > 0) ? keyframe.index - 1 : 0];

    Quaternion value;
    if (hasCubicSplineTangents(keyframe, rotatetracks.values, rotatetracks.inTangents, rotatetracks.outTangents)){
        float td = keyframe.times[keyframe.index] - keyframe.times[keyframe.index-1];
        value = Interpolation::cubicSpline(keyframe.interpolation, td,
                previousRotation, rotatetracks.outTangents[keyframe.index-1],
                rotatetracks.values[keyframe.index], rotatetracks.inTangents[keyframe.index]);
        // spec: the interpolated quaternion MUST be normalized before applying.
        // Guard the all-zero result the spec warns exporters about (v_k == -v_k+1):
        // normalizing it would spread NaN through the pose blend.
        if (value.norm() > FLT_EPSILON){
            value.normalize();
        }else{
            value = (keyframe.interpolation < 0.5f) ? previousRotation : rotatetracks.values[keyframe.index];
        }
    }else{
        value = Quaternion::slerp(keyframe.interpolation, previousRotation, rotatetracks.values[keyframe.index]);
    }
    if (keyframe.relative){
        value = keyframe.baseRotation * value;
    }

    TransformBlendAccum& accum = transformBlend[target];
    // Weighted quaternion average (nlerp-style): align each sample to the first
    // sample's hemisphere so the shortest arc is taken, sum, then normalize on flush.
    if (!accum.hasRotationRef){
        accum.rotationRef = value;
        accum.hasRotationRef = true;
    } else if (accum.rotationRef.dot(value) < 0.0f){
        value = -value;
    }
    accum.rotationSum = accum.rotationSum + value * weight;
    accum.rotationWeight += weight;
}

void ActionSystem::morphTracksUpdate(KeyframeTracksComponent& keyframe, MorphTracksComponent& morpthtracks, Entity target, float weight){
    if (weight <= 0.0f || !trackIndexValid(keyframe, morpthtracks))
        return;

    std::vector<float> previousMorph = morpthtracks.values[(keyframe.index > 0) ? keyframe.index - 1 : 0];

    if ((keyframe.index == 0) || (morpthtracks.values[keyframe.index].size() == morpthtracks.values[keyframe.index-1].size())) {
        bool cubic = hasCubicSplineTangents(keyframe, morpthtracks.values, morpthtracks.inTangents, morpthtracks.outTangents) &&
                     morpthtracks.outTangents[keyframe.index-1].size() == previousMorph.size() &&
                     morpthtracks.inTangents[keyframe.index].size() == morpthtracks.values[keyframe.index].size();
        float td = cubic ? keyframe.times[keyframe.index] - keyframe.times[keyframe.index-1] : 0;
        MorphBlendAccum& accum = morphBlend[target];
        for (int morphIndex = 0; morphIndex < morpthtracks.values[keyframe.index].size() && morphIndex < MAX_MORPHTARGETS; morphIndex++) {
            float value;
            if (cubic){
                value = Interpolation::cubicSpline(keyframe.interpolation, td,
                        previousMorph[morphIndex], morpthtracks.outTangents[keyframe.index-1][morphIndex],
                        morpthtracks.values[keyframe.index][morphIndex], morpthtracks.inTangents[keyframe.index][morphIndex]);
            }else{
                value = previousMorph[morphIndex] + keyframe.interpolation * (morpthtracks.values[keyframe.index][morphIndex] - previousMorph[morphIndex]);
            }
            accum.sums[morphIndex] += value * weight;
            accum.weights[morphIndex] += weight;
        }
    }else{
        Log::error("MorphTrack of index %i is different size than index %i", keyframe.index, keyframe.index-1);
    }
}

void ActionSystem::clearPoseBlend(){
    transformBlend.clear();
    morphBlend.clear();
}

void ActionSystem::flushPoseBlend(){
    for (auto& entry : transformBlend){
        Entity target = entry.first;
        TransformBlendAccum& accum = entry.second;

        if (!scene->isEntityCreated(target))
            continue;

        Transform* transform = scene->findComponent<Transform>(target);
        if (!transform)
            continue;

        bool changed = false;
        if (accum.positionWeight > 0.0f){
            Vector3 position = accum.positionSum * (1.0f / accum.positionWeight);
            // the layout places an anchored element from its offset every frame
            UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(target);
            if (layout && layout->usingAnchors){
                UISystem* uisystem = scene->getSystem<UISystem>().get();
                layout->positionOffset += uisystem->parentToLayoutSpace(target, Vector2(position.x, position.y)) -
                                          uisystem->parentToLayoutSpace(target, Vector2(transform->position.x, transform->position.y));
            }
            transform->position = position;
            changed = true;
        }
        if (accum.scaleWeight > 0.0f){
            transform->scale = accum.scaleSum * (1.0f / accum.scaleWeight);
            changed = true;
        }
        if (accum.rotationWeight > 0.0f){
            transform->rotation = accum.rotationSum.normalized();
            changed = true;
        }
        if (changed){
            transform->needUpdate = true;
        }
    }

    for (auto& entry : morphBlend){
        Entity target = entry.first;
        MorphBlendAccum& accum = entry.second;

        if (!scene->isEntityCreated(target))
            continue;

        MeshComponent* mesh = scene->findComponent<MeshComponent>(target);
        if (!mesh)
            continue;

        for (int i = 0; i < MAX_MORPHTARGETS; i++){
            if (accum.weights[i] > 0.0f){
                mesh->morphWeights[i] = accum.sums[i] / accum.weights[i];
            }
        }
    }

    clearPoseBlend();
}

float ActionSystem::getDuration(Entity entity) {
    return getDuration(entity, 0);
}

Matrix4 ActionSystem::getRelativeTrackMatrix(Entity target, const Vector3& base){
    Transform* transform = scene->findComponent<Transform>(target);
    UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(target);
    if (!transform || !layout || !layout->usingAnchors){
        return Matrix4::translateMatrix(base);
    }

    // an anchored element moves by its layout offset, mapped to its parent's space
    UISystem* uisystem = scene->getSystem<UISystem>().get();
    Vector2 anchor = uisystem->parentToLayoutSpace(target, Vector2(transform->position.x, transform->position.y)) - layout->positionOffset;
    Vector2 origin = uisystem->layoutToParentSpace(target, anchor + Vector2(base.x, base.y));
    Vector2 axisX = uisystem->layoutToParentSpace(target, anchor + Vector2(base.x + 1, base.y)) - origin;
    Vector2 axisY = uisystem->layoutToParentSpace(target, anchor + Vector2(base.x, base.y + 1)) - origin;

    Matrix4 matrix;
    matrix.setColumn(0, Vector4(axisX.x, axisX.y, 0, 0));
    matrix.setColumn(1, Vector4(axisY.x, axisY.y, 0, 0));
    matrix.setColumn(3, Vector4(origin.x, origin.y, base.z, 1));
    return matrix;
}

bool ActionSystem::getRelativeTrackPose(Entity target, Vector3& position, Quaternion& rotation, Vector3& scale){
    Transform* transform = (target != NULL_ENTITY) ? scene->findComponent<Transform>(target) : nullptr;
    if (!transform){
        return false;
    }

    position = transform->position;
    rotation = transform->rotation;
    scale = transform->scale;

    // the layout places an anchored element from its offset every frame
    UILayoutComponent* layout = scene->findComponent<UILayoutComponent>(target);
    if (layout && layout->usingAnchors){
        position = Vector3(layout->positionOffset.x, layout->positionOffset.y, transform->position.z);
    }

    return true;
}

float ActionSystem::getFrameDuration(const ActionFrame& frame) {
    if (frame.duration > 0) {
        return frame.duration;
    }
    return getDuration(frame.action, 0);
}

bool ActionSystem::isAnimationReachable(Entity from, Entity target) {
    std::unordered_set<Entity> visited;
    return isAnimationReachable(from, target, visited);
}

bool ActionSystem::isAnimationReachable(Entity from, Entity target, std::unordered_set<Entity>& visited) {
    if (from == NULL_ENTITY) {
        return false;
    }
    if (from == target) {
        return true;
    }
    if (!visited.insert(from).second) {
        return false; // already walked (protects against pre-existing cycles)
    }

    AnimationComponent* anim = scene->findComponent<AnimationComponent>(from);
    if (!anim) {
        return false;
    }
    for (const ActionFrame& frame : anim->actions) {
        if (isAnimationReachable(frame.action, target, visited)) {
            return true;
        }
    }
    return false;
}

float ActionSystem::getDuration(Entity entity, int depth) {
    // Animations can nest other animations as frames; cap recursion so a cycle
    // of auto-duration frames cannot hang the engine.
    if (entity == NULL_ENTITY || depth > 8) {
        return 0;
    }

    float duration = 0;
    if (TimedActionComponent* timed = scene->findComponent<TimedActionComponent>(entity)) {
        duration = timed->pingPong ? timed->duration * 2 : timed->duration;
    } else if (AnimationComponent* anim = scene->findComponent<AnimationComponent>(entity)) {
        if (anim->duration >= 0) {
            duration = anim->duration;
        } else {
            for (const ActionFrame& frame : anim->actions) {
                float frameDuration = (frame.duration > 0) ? frame.duration : getDuration(frame.action, depth + 1);
                const ActionComponent* action = findAction(frame.action);
                if (action && action->speed > 0) {
                    frameDuration /= action->speed;
                }
                duration = std::max(duration, frame.startTime + frameDuration);
            }
        }
    } else if (KeyframeTracksComponent* kf = scene->findComponent<KeyframeTracksComponent>(entity)) {
        if (!kf->times.empty()) {
            duration = kf->times.back();
        }
    } else if (SpriteAnimationComponent* spriteanim = scene->findComponent<SpriteAnimationComponent>(entity)) {
        float totalMs = 0;
        // fewer times than frames repeat, as when it plays
        for (unsigned int i = 0; i < spriteanim->framesSize && spriteanim->framesTimeSize > 0; i++) {
            totalMs += std::max(0, spriteanim->framesTime[i % spriteanim->framesTimeSize]);
        }
        duration = totalMs / 1000.0f;
    } else if (ParticlesComponent* parts = scene->findComponent<ParticlesComponent>(entity)) {
        float emitDuration = getParticleCycleDuration(*parts);
        if (emitDuration > 0.0f) {
            if (parts->loop) {
                // One emission cycle: used for timeline wrapping
                duration = emitDuration;
            } else {
                // Full system lifetime: emit phase + last particle dies
                duration = emitDuration + parts->lifeInitializer.maxLife;
            }
        }
    }
    return duration;
}

void ActionSystem::load(){

}

void ActionSystem::resetRunningActions(){
    // Reset actions serialized in Running/Paused state so actionStart fires on the first update tick.
    auto actions = scene->getComponentArray<ActionComponent>();
    for (int i = 0; i < actions->size(); i++) {
        ActionComponent& action = actions->getComponentFromIndex(i);

        if (action.state == ActionState::Running || action.state == ActionState::Paused) {
            action.state = ActionState::Stopped;
            action.timecount = 0;
            action.startTrigger = true;
            action.stopTrigger = false;
            action.pauseTrigger = false;
        }
    }
}

void ActionSystem::destroy(){
    endedAnimations.clear();

    auto actions = scene->getComponentArray<ActionComponent>();
    for (int i = 0; i < actions->size(); i++) {
        ActionComponent &action = actions->getComponentFromIndex(i);
        Entity entity = actions->getEntity(i);
        Signature signature = scene->getSignature(entity);

        action.state = ActionState::Stopped;
        action.timecount = 0;
        action.startTrigger = false;
        action.stopTrigger = false;
        action.pauseTrigger = false;

        if (signature.test(scene->getComponentId<TimedActionComponent>())) {
            TimedActionComponent &timedaction = scene->getComponent<TimedActionComponent>(entity);
            timedaction.time = 0;
            timedaction.value = 0;
        }
    }
}

void ActionSystem::draw(){

}

ActionComponent* ActionSystem::findAction(Entity entity){
    return scene->isEntityCreated(entity) ? scene->findComponent<ActionComponent>(entity) : nullptr;
}

ActionComponent* ActionSystem::actionStateChange(Entity entity, ActionComponent& action){
    ActionComponent* current = &action;

    // Action stop, before the start so both together restart it
    if (current->stopTrigger == true && (current->state == ActionState::Running || current->state == ActionState::Paused)){
        actionStop(entity, current->ended);

        // onStop may destroy the entity or move its components
        current = findAction(entity);
        if (!current){
            return nullptr;
        }
    }

    // Action start
    if (current->startTrigger == true && (current->state == ActionState::Stopped || current->state == ActionState::Paused)){
        actionStart(entity);

        // onStart too, creating another action is enough to move this one
        current = findAction(entity);
        if (!current){
            return nullptr;
        }
    }

    // Action pause
    if (current->pauseTrigger == true && current->state == ActionState::Running){
        actionPause(entity);

        current = findAction(entity);
    }

    return current;
}

void ActionSystem::tracksUpdate(Entity entity, const Signature& signature, const Signature& targetSignature, KeyframeTracksComponent& keyframe, Entity target, float weight){
    if (targetSignature.test(scene->getComponentId<Transform>())){
        if (signature.test(scene->getComponentId<TranslateTracksComponent>())){
            translateTracksUpdate(keyframe, scene->getComponent<TranslateTracksComponent>(entity), target, weight);
        }
        if (signature.test(scene->getComponentId<RotateTracksComponent>())){
            rotateTracksUpdate(keyframe, scene->getComponent<RotateTracksComponent>(entity), target, weight);
        }
        if (signature.test(scene->getComponentId<ScaleTracksComponent>())){
            scaleTracksUpdate(keyframe, scene->getComponent<ScaleTracksComponent>(entity), target, weight);
        }
    }
    if (signature.test(scene->getComponentId<MorphTracksComponent>()) && targetSignature.test(scene->getComponentId<MeshComponent>())){
        morphTracksUpdate(keyframe, scene->getComponent<MorphTracksComponent>(entity), target, weight);
    }
}

void ActionSystem::processRunningAction(double dt, Entity entity, ActionComponent& action){
    const float nextTime = std::exchange(action.nextTime, 0.0f);
    Signature signature = scene->getSignature(entity);
    Signature targetSignature;
    // a destroyed target leaves an empty signature, without an error each frame
    if (action.target != NULL_ENTITY && scene->isEntityCreated(action.target)){
        targetSignature = scene->getSignature(action.target);
    }

    //Sprite animation
    if (signature.test(scene->getComponentId<SpriteAnimationComponent>())){
        SpriteAnimationComponent& spriteanim = scene->getComponent<SpriteAnimationComponent>(entity);
        if (hasFrames(targetSignature)){
            // a stop ran onStop, which may have moved, destroyed or restarted
            // this action: none of these references can be used after it
            if (spriteActionUpdate(dt, entity, action, spriteanim, nextTime)) return;
        }
    }

    //Particles
    if (signature.test(scene->getComponentId<ParticlesComponent>())){
        ParticlesComponent& particles = scene->getComponent<ParticlesComponent>(entity);

        if (targetSignature.test(scene->getComponentId<InstancedMeshComponent>())){
            InstancedMeshComponent& instmesh = scene->getComponent<InstancedMeshComponent>(action.target);

            if (particlesActionUpdate(dt, entity, action.target, action, particles, instmesh)) return;
        }
        if (targetSignature.test(scene->getComponentId<PointsComponent>())){
            PointsComponent& points = scene->getComponent<PointsComponent>(action.target);

            if (particlesActionUpdate(dt, entity, action.target, action, particles, points)) return;
        }
    }

    //keyframe animation
    if (signature.test(scene->getComponentId<KeyframeTracksComponent>())){
        KeyframeTracksComponent& keyframe = scene->getComponent<KeyframeTracksComponent>(entity);

        const bool finished = keyframeTime(action, keyframe);
        if (nextTime > 0) {
            action.timecount = nextTime;
            keyframeTime(action, keyframe);
        }

        keyframeUpdate(dt, action, keyframe);
        if (action.state != ActionState::Running) return;

        // Stop when past the last keyframe time
        if (!keyframe.times.empty() && action.timecount >= keyframe.times.back()) {
            keyframe.interpolation = 1;
            keyframe.index = keyframe.times.size() - 1;
        }

        tracksUpdate(entity, signature, targetSignature, keyframe, action.target, action.weight);

        // Stop after applying final values
        if (finished) {
            actionStop(entity, true);
            return;
        }
    }


    if (signature.test(scene->getComponentId<TimedActionComponent>())){
        TimedActionComponent& timedaction = scene->getComponent<TimedActionComponent>(entity);

        const bool finished = timedActionTime(action, timedaction);
        if (nextTime > 0) {
            action.timecount = nextTime;
            timedActionTime(action, timedaction);
        }
        timedaction.value = timedaction.function.call(timedaction.time);
        if (action.state != ActionState::Running) return;

        //Transform animation
        if (targetSignature.test(scene->getComponentId<Transform>())){
            Transform& transform = scene->getComponent<Transform>(action.target);

            if (signature.test(scene->getComponentId<PositionActionComponent>())){
                PositionActionComponent& posaction = scene->getComponent<PositionActionComponent>(entity);

                positionActionUpdate(dt, action, timedaction, posaction, transform);
            }

            if (signature.test(scene->getComponentId<RotationActionComponent>())){
                RotationActionComponent& rotaction = scene->getComponent<RotationActionComponent>(entity);

                rotationActionUpdate(dt, action, timedaction, rotaction, transform);
            }

            if (signature.test(scene->getComponentId<ScaleActionComponent>())){
                ScaleActionComponent& scaleaction = scene->getComponent<ScaleActionComponent>(entity);

                scaleActionUpdate(dt, action, timedaction, scaleaction, transform);
            }
        }

        //Color animation
        if (signature.test(scene->getComponentId<ColorActionComponent>())){
            ColorActionComponent& coloraction = scene->getComponent<ColorActionComponent>(entity);

            if (targetSignature.test(scene->getComponentId<MeshComponent>())){
                MeshComponent& mesh = scene->getComponent<MeshComponent>(action.target);

                colorActionMeshUpdate(dt, action, timedaction, coloraction, mesh);
                if (targetSignature.test(scene->getComponentId<SpriteComponent>())){
                    scene->getComponent<SpriteComponent>(action.target).needUpdateBatch = true;
                }
            }
            if (targetSignature.test(scene->getComponentId<UIComponent>())){
                UIComponent& ui = scene->getComponent<UIComponent>(action.target);

                colorActionUIUpdate(dt, action, timedaction, coloraction, ui);
            }
        }

        //Alpha animation
        if (signature.test(scene->getComponentId<AlphaActionComponent>())){
            AlphaActionComponent& alphaaction = scene->getComponent<AlphaActionComponent>(entity);

            if (targetSignature.test(scene->getComponentId<MeshComponent>())){
                MeshComponent& mesh = scene->getComponent<MeshComponent>(action.target);

                alphaActionMeshUpdate(dt, action, timedaction, alphaaction, mesh);
                if (targetSignature.test(scene->getComponentId<SpriteComponent>())){
                    scene->getComponent<SpriteComponent>(action.target).needUpdateBatch = true;
                }
            }
            if (targetSignature.test(scene->getComponentId<UIComponent>())){
                UIComponent& ui = scene->getComponent<UIComponent>(action.target);

                alphaActionUIUpdate(dt, action, timedaction, alphaaction, ui);
            }
        }

        // Stop after applying final values
        if (finished){
            actionStop(entity, true);
            //onFinish.call(object);
            return;
        }
    }

    // an animation that ended takes no more steps until its stop, like any other action
    if (animationEnded(entity)){
        return;
    }

    actionUpdate(dt, action);
}

void ActionSystem::updateAnimationPreview(double dt, Entity entity){
    std::vector<Entity> entities;
    entities.push_back(entity);
    updateAnimationPreview(dt, entities);
}

void ActionSystem::updateAnimationPreview(double dt, const std::vector<Entity>& entities){
    // Drives one or more top-level animations into a single pose-blend scope so
    // concurrently running clips crossfade (used by the editor transition preview).
    clearPoseBlend();
    endedAnimations.clear();
    previewing = true;

    std::unordered_set<Entity> visitedAnimations;

    std::function<void(Entity)> previewAnimation = [&](Entity animationEntity) {
        Signature signature = scene->getSignature(animationEntity);
        if (!signature.test(scene->getComponentId<AnimationComponent>()) ||
            !signature.test(scene->getComponentId<ActionComponent>()) ||
            !visitedAnimations.insert(animationEntity).second) {
            return;
        }

        ActionComponent* action = actionStateChange(animationEntity, scene->getComponent<ActionComponent>(animationEntity));
        AnimationComponent* animcomp = action ? scene->findComponent<AnimationComponent>(animationEntity) : nullptr;
        if (!animcomp){
            return;
        }
        if (action->state == ActionState::Stopped){
            fadeLastPose(dt, *action, *animcomp);
        }else if (action->state == ActionState::Running){
            animationUpdate(dt, animationEntity, *action, *animcomp);

            // children's callbacks may have moved these
            action = findAction(animationEntity);
            animcomp = action ? scene->findComponent<AnimationComponent>(animationEntity) : nullptr;
            if (!animcomp){
                return;
            }
        }

        // a snapshot: callbacks may change the frames while children run
        for (Entity childEntity : animationChildEntities(*animcomp)){
            if (childEntity == NULL_ENTITY || !scene->isEntityCreated(childEntity)) {
                continue;
            }

            ActionComponent* childAction = findAction(childEntity);
            if (!childAction) {
                continue;
            }

            childAction = actionStateChange(childEntity, *childAction);

            if (!childAction || childAction->state != ActionState::Running) {
                continue;
            }

            // read after the callbacks, which may add or remove it
            if (scene->findComponent<AnimationComponent>(childEntity)) {
                previewAnimation(childEntity);
            } else {
                processRunningAction(dt, childEntity, *childAction);
            }
        }

        action = findAction(animationEntity);
        if (action && action->state == ActionState::Running && !animationEnded(animationEntity)){
            actionUpdate(dt, *action);
        }
    };

    for (Entity entity : entities){
        if (entity != NULL_ENTITY && scene->isEntityCreated(entity)){
            previewAnimation(entity);
        }
    }

    // onStop sees the last pose, and what it writes is not overwritten
    flushPoseBlend();
    stopEndedAnimations();
    previewing = false;
}

void ActionSystem::updateActionPreview(double dt, Entity entity){
    if (!scene->isEntityCreated(entity)) return;

    Signature signature = scene->getSignature(entity);
    if (!signature.test(scene->getComponentId<ActionComponent>())) return;

    // Animation entities need the full animation preview path
    if (signature.test(scene->getComponentId<AnimationComponent>())) {
        updateAnimationPreview(dt, entity);
        return;
    }

    previewing = true;
    ActionComponent* action = actionStateChange(entity, scene->getComponent<ActionComponent>(entity));
    previewing = false;

    if (action && action->state == ActionState::Running){
        clearPoseBlend();
        processRunningAction(dt, entity, *action);
        flushPoseBlend();
    }
}

void ActionSystem::setTimeScale(float timeScale){
    // an infinite scale would never finish a sprite's frames
    this->timeScale = std::isfinite(timeScale) ? std::max(0.0f, timeScale) : 0.0f;
}

float ActionSystem::getTimeScale() const{
    return timeScale;
}

void ActionSystem::update(double dt){
    if (paused) {
        return;
    }

    dt *= timeScale;

    // bones back to the pose under what wrote over them, last writer first
#ifdef DORIAX_PHYSICS_2D
    scene->getSystem<PhysicsSystem>()->restoreRagdolls2D();
#endif
#ifdef DORIAX_PHYSICS_3D
    scene->getSystem<PhysicsSystem>()->restoreRagdolls3D();
#endif
    scene->getSystem<RenderSystem>()->restoreIK();

    // rest poses before the animation moves the bones
    scene->getSystem<RenderSystem>()->updateBones2D();

    clearPoseBlend();
    endedAnimations.clear();

    //Animations actions
    updateAnimations(dt);

    //All actions
    auto actions = scene->getComponentArray<ActionComponent>();
    for (int i = 0; i < actions->size(); i++){
        Entity entity = actions->getEntity(i);
        ActionComponent* action = actionStateChange(entity, actions->getComponentFromIndex(i));

        // Action update
        if (action && action->state == ActionState::Running){
            processRunningAction(dt, entity, *action);
        }
	}

    // Write the blended (weighted-average) pose to each animated target.
    flushPoseBlend();

    // onStop sees the last pose, and what it writes is not overwritten
    stopEndedAnimations();

    // scripts pose bones and place IK targets over the clips
    if (onPostAnimation.isEnabled() && !onPostAnimation.empty()){
        scene->getSystem<RenderSystem>()->updateTransforms();
        onPostAnimation.call();
    }

    // bone chains reach their targets from the animated pose
    scene->getSystem<RenderSystem>()->updateIK2D();
    scene->getSystem<RenderSystem>()->updateIK3D();

#ifdef DORIAX_PHYSICS_2D
    // ragdolls draw their bodies over the animated pose
    scene->getSystem<PhysicsSystem>()->updateRagdolls2D();
#endif

#ifdef DORIAX_PHYSICS_3D
    // ragdolls draw their bodies over the animated pose
    scene->getSystem<PhysicsSystem>()->updateRagdolls3D();
#endif
}

void ActionSystem::onComponentAdded(Entity entity, ComponentId componentId) {

}

void ActionSystem::onComponentRemoved(Entity entity, ComponentId componentId) {
	if (componentId == scene->getComponentId<ActionComponent>()) {
		ActionComponent& action = scene->getComponent<ActionComponent>(entity);

		// Snapshot before stopping children: their onStop callbacks are user code
		// that may add/remove components and invalidate this reference.
		const bool wasPlaying = action.state == ActionState::Running || action.state == ActionState::Paused;
		const bool ownedTarget = action.ownedTarget;
		const Entity target = action.target;

		// A playing animation that loses its ActionComponent can no longer drive or
		// stop its child tracks; stop them now so they don't run on orphaned.
		// A Stopped parent's running children are standalone user-driven actions
		// and are deliberately left alone.
		if (wasPlaying) {
			if (AnimationComponent* animation = scene->findComponent<AnimationComponent>(entity)) {
				animationStopChildren(animationChildEntities(*animation));
			}
		}

		if (ownedTarget && target != NULL_ENTITY && scene->isEntityCreated(target)) {
			scene->destroyEntity(target);
		}
	} else if (componentId == scene->getComponentId<AnimationComponent>()) {
		AnimationComponent& animation = scene->getComponent<AnimationComponent>(entity);

		// Snapshot before callbacks, same reason as above.
		const bool ownedActions = animation.ownedActions;
		const std::vector<Entity> children = animationChildEntities(animation);

		// The clip being removed can no longer drive or stop anything: stop the
		// whole action (children included) so the remaining bare ActionComponent
		// doesn't keep running through the all-actions pass.
		if (ActionComponent* action = scene->findComponent<ActionComponent>(entity)) {
			if (action->state == ActionState::Running || action->state == ActionState::Paused) {
				actionStop(entity);
			}
		}

		if (ownedActions) {
			for (Entity child : children) {
				if (child != NULL_ENTITY && scene->isEntityCreated(child)) {
					scene->destroyEntity(child);
				}
			}
		}
	}
}

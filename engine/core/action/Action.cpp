// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Action.h"

using namespace doriax;

Action::Action(Scene* scene): EntityHandle(scene){
    addComponent<ActionComponent>();
}

Action::Action(Scene* scene, Entity entity): EntityHandle(scene, entity){
}

Action::~Action(){
}

void Action::start(){
    ActionComponent& action = getComponent<ActionComponent>();

    // a stop cancelled here keeps no weight for a later start
    if (action.stopTrigger && action.state != ActionState::Stopped){
        if (AnimationComponent* animation = scene->findComponent<AnimationComponent>(entity)){
            animation->keepWeight = false;
        }
    }

    // start() means "ensure running". Repeated calls while already running are
    // idempotent and must not leave a trigger that can resurrect the action after
    // a later stop. setTarget() sets stop/start directly when a restart is needed.
    action.startTrigger = action.state != ActionState::Running;
    action.stopTrigger = false;
    action.pauseTrigger = false;
}

void Action::pause(){
    ActionComponent& action = getComponent<ActionComponent>();

    action.pauseTrigger = true;
}

void Action::stop(){
    ActionComponent& action = getComponent<ActionComponent>();

    action.startTrigger = false;
    action.stopTrigger = true;
    action.pauseTrigger = false;
}

void Action::restart(){
    ActionComponent& action = getComponent<ActionComponent>();

    // the stop runs before the start in the same update
    action.startTrigger = true;
    action.stopTrigger = action.state != ActionState::Stopped;
    action.pauseTrigger = false;
}

void Action::setOwnedTarget(bool ownedTarget){
    ActionComponent& action = getComponent<ActionComponent>();

    action.ownedTarget = ownedTarget;
}

bool Action::getOwnedTarget() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return action.ownedTarget;
}

void Action::setTarget(Object* target){
    setTarget(target->getEntity());
}

void Action::setTarget(Entity target){
    ActionComponent& action = getComponent<ActionComponent>();

    // restart
    if (action.state == ActionState::Running){
        action.stopTrigger = true;
        action.startTrigger = true;
    }

    action.target = target;
}

Entity Action::getTarget() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return action.target;
}

void Action::setSpeed(float speed){
    ActionComponent& action = getComponent<ActionComponent>();

    action.speed = speed;
}

float Action::getSpeed() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return action.speed;
}

void Action::setWeight(float weight){
    ActionComponent& action = getComponent<ActionComponent>();

    action.weight = weight;
}

float Action::getWeight() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return action.weight;
}

void Action::setStartOffset(float startOffset){
    ActionComponent& action = getComponent<ActionComponent>();

    action.startOffset = startOffset;
}

float Action::getStartOffset() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return action.startOffset;
}

void Action::setRandomStart(bool randomStart){
    ActionComponent& action = getComponent<ActionComponent>();

    action.randomStart = randomStart;
}

bool Action::isRandomStart() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return action.randomStart;
}

bool Action::isRunning() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return (action.state == ActionState::Running);
}

bool Action::isStopped() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return (action.state == ActionState::Stopped);
}

bool Action::isPaused() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return (action.state == ActionState::Paused);
}

float Action::getTimeCount() const{
    ActionComponent& action = getComponent<ActionComponent>();

    return action.timecount;
}

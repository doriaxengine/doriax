// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef ACTION_COMPONENT_H
#define ACTION_COMPONENT_H

#include "Engine.h"

namespace doriax{

    enum class ActionState{
        Running,
        Paused,
        Stopped
    };

    struct DORIAX_API ActionComponent{
        ActionState state = ActionState::Stopped;
        float timecount = 0;

        bool startTrigger = false;
        bool stopTrigger = false;
        bool pauseTrigger = false;

        bool ownedTarget = false;

        Entity target = NULL_ENTITY;

        float speed = 1;

        // seconds into the action it starts at, or a random time of its duration
        float startOffset = 0;
        bool randomStart = false;
        float phase = 0; // where the current run started, from the two above

        // Blend weight (0..1) this action contributes when its output is combined
        // with other actions on the same target. Propagated from the owning
        // AnimationComponent during crossfades. Runtime-only (not serialized).
        float weight = 1;

        // Speed of the animations that own this action, multiplied down nested ones.
        // Set by the owning AnimationComponent each update. Runtime-only (not serialized).
        float parentSpeed = 1;

        // Time to show when the owning animation goes round in this update: the action
        // ends its cycle and shows the next one already. 0 is none.
        // Runtime-only (not serialized).
        float nextTime = 0;

        // It came to its end. An owning animation holds its last value until it goes round,
        // without events. Runtime-only (not serialized).
        bool ended = false;

        FunctionSubscribe<void()> onStart;
        FunctionSubscribe<void()> onPause;
        FunctionSubscribe<void()> onStop;

        FunctionSubscribe<void()> onStep;
    };

    
}

#endif //ACTION_COMPONENT_H
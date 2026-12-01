// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef IK2D_H
#define IK2D_H

#include "EntityHandle.h"
#include "component/IK2DComponent.h"

namespace doriax{

    // the IK of a 2D bone chain, on its last bone
    class DORIAX_API IK2D: public EntityHandle{
    public:
        IK2D(Scene* scene, Entity entity);
        virtual ~IK2D();

        IK2D(const IK2D& rhs);
        IK2D& operator=(const IK2D& rhs);

        void setTarget(Entity target);
        Entity getTarget() const;

        void setChainLength(unsigned int chainLength);
        unsigned int getChainLength() const;

        void setFlip(bool flip);
        bool isFlip() const;

        // 1 reaches the target, 0 keeps the animated pose
        void setWeight(float weight);
        float getWeight() const;

        void setIterations(unsigned int iterations);
        unsigned int getIterations() const;
    };

}

#endif //IK2D_H

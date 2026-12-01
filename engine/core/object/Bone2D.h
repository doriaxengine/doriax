// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef BONE2D_H
#define BONE2D_H

#include "Object.h"
#include "IK2D.h"

namespace doriax{

    class DORIAX_API Bone2D: public Object{
    public:
        Bone2D(Scene* scene);
        Bone2D(Scene* scene, Entity entity);
        virtual ~Bone2D();

        void setLength(float length);
        float getLength() const;

        // the bind pose: the current one, or a given one
        void setRest();
        void setRest(Vector3 position, Quaternion rotation, Vector3 scale);
        void resetToRest();

        Vector3 getRestPosition() const;
        Quaternion getRestRotation() const;
        Vector3 getRestScale() const;

        // end of the bone, in world space
        Vector3 getWorldTip() const;

        // the IK of the chain this bone ends
        IK2D getIK2D();
        void removeIK2D();
    };

}

#endif //BONE2D_H

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef OBJECT_H
#define OBJECT_H

#include "EntityHandle.h"
#include "IK3D.h"
#ifdef DORIAX_PHYSICS_2D
#include "Body2D.h"
#include "Character2D.h"
#include "Ragdoll2D.h"
#endif
#ifdef DORIAX_PHYSICS_3D
#include "Body3D.h"
#include "Character3D.h"
#include "Ragdoll3D.h"
#include "SoftBody3D.h"
#include "Vehicle3D.h"
#endif
#include "math/Ray.h"

namespace doriax{

    class DORIAX_API Object: public EntityHandle{
    public:
        Object(Scene* scene);
        Object(Scene* scene, Entity entity);
        virtual ~Object();

        void addChild(Object* child);
        void addChild(Entity child);

        void removeChild(Object* child);
        void removeChild(Entity child);

        void removeParent();

        void moveToTop();
        void moveUp();
        void moveDown();
        void moveToBottom();

        void setPosition(Vector3 position);
        void setPosition(const float x, const float y, const float z);
        void setPosition(const float x, const float y);
        Vector3 getPosition() const;
        Vector3 getWorldPosition() const;

        void setRotation(Quaternion rotation);
        void setRotation(const float xAngle, const float yAngle, const float zAngle);
        Quaternion getRotation() const;
        Quaternion getWorldRotation() const;

        void setScale(const float factor);
        void setScale(Vector3 scale);
        Vector3 getScale() const;
        Vector3 getWorldScale() const;

        void setVisible(bool visible);
        bool isVisible() const;
        // as of the last render update
        bool isVisibleInHierarchy() const;

        // 0 follows the parent
        void setLayers(uint32_t layers);
        uint32_t getLayers() const;
        // as of the last render update
        uint32_t getLayersInHierarchy() const;

        void setBillboard(bool billboard, bool fake, bool cylindrical);

        void setBillboard(bool billboard);
        bool isBillboard() const;

        void setBillboardRotation(Quaternion rotation);
        void setBillboardRotation(const float xAngle, const float yAngle, const float zAngle);
        Quaternion getBillboardRotation() const;

        void setFakeBillboard(bool fakeBillboard);
        bool isFakeBillboard() const;

        void setCylindricalBillboard(bool cylindricalBillboard);
        bool isCylindricalBillboard() const;

        void setLocalMatrix(Matrix4 localMatrix);
        Matrix4 getLocalMatrix() const;

        Matrix4 getModelMatrix() const;
        Matrix4 getNormalMatrix() const;

        void updateTransform();

        // IK chains of the bones under it
        IK3D getIK3D();
        void removeIK3D();

#ifdef DORIAX_PHYSICS_2D
        Body2D getBody2D();
        void removeBody2D();
        // not on an entity with a Body2D
        Character2D getCharacter2D();
        void removeCharacter2D();

        Ragdoll2D getRagdoll2D();
        void removeRagdoll2D();
#endif
#ifdef DORIAX_PHYSICS_3D
        Body3D getBody3D();
        void removeBody3D();
        Character3D getCharacter3D();
        void removeCharacter3D();

        SoftBody3D getSoftBody3D();
        void removeSoftBody3D();

        Vehicle3D getVehicle3D();
        void removeVehicle3D();

        Ragdoll3D getRagdoll3D();
        void removeRagdoll3D();
#endif

        Ray getRay(Vector3 direction);
    };

}

#endif //OBJECT_H

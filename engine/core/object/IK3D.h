// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef IK3D_H
#define IK3D_H

#include "EntityHandle.h"
#include "component/IK3DComponent.h"

namespace doriax{

    // the IK chains of the bones under an entity, often a model
    class DORIAX_API IK3D: public EntityHandle{
    protected:
        IK3DChain& getChain(size_t chain) const;

    public:
        IK3D(Scene* scene, Entity entity);
        virtual ~IK3D();

        IK3D(const IK3D& rhs);
        IK3D& operator=(const IK3D& rhs);

        // a chain ending at this bone, returns its index
        size_t addChain(const std::string& bone, Entity target);
        size_t addChain(const std::string& bone, Entity target, unsigned int chainLength);
        // the bone turns its axis to the target
        size_t addLookAt(const std::string& bone, Entity target);
        void removeChain(size_t chain);
        size_t getNumChains() const;
        // the first chain ending at this bone, or -1
        int findChain(const std::string& bone) const;

        void setBone(size_t chain, const std::string& bone);
        std::string getBone(size_t chain) const;

        void setType(size_t chain, IK3DType type);
        IK3DType getType(size_t chain) const;

        void setTarget(size_t chain, Entity target);
        Entity getTarget(size_t chain) const;

        void setPole(size_t chain, Entity pole);
        Entity getPole(size_t chain) const;

        void setChainLength(size_t chain, unsigned int chainLength);
        unsigned int getChainLength(size_t chain) const;

        // 1 reaches the target, 0 keeps the animated pose
        void setWeight(size_t chain, float weight);
        float getWeight(size_t chain) const;

        void setMatchRotation(size_t chain, bool matchRotation);
        bool isMatchRotation(size_t chain) const;

        void setAxis(size_t chain, Vector3 axis);
        Vector3 getAxis(size_t chain) const;

        void setIterations(size_t chain, unsigned int iterations);
        unsigned int getIterations(size_t chain) const;
    };

}

#endif //IK3D_H

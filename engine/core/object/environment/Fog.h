// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef FOG_H
#define FOG_H

#include "object/EntityHandle.h"
#include "component/FogComponent.h"

namespace doriax{

    class DORIAX_API Fog: public EntityHandle {

    public:
        Fog(Scene* scene);
        Fog(Scene* scene, Entity entity);
        virtual ~Fog();

        FogType getType() const;
        Vector3 getColor() const;
        float getDensity() const;
        float getLinearStart() const;
        float getLinearEnd() const;
        float getSkyBlend() const;
        bool getHeightEnabled() const;
        float getBaseHeight() const;
        float getHeightFalloff() const;
        bool getVolumetricEnabled() const;
        bool getVolumetricTemporal() const;
        float getVolumetricDistance() const;
        float getVolumetricAnisotropy() const;
        FogQuality getVolumetricQuality() const;

        void setType(FogType type);
        void setColor(Vector3 color);
        void setColor(float red, float green, float blue);
        void setDensity(float density);
        void setLinearStart(float start);
        void setLinearEnd(float end);
        void setLinearStartEnd(float start, float end);
        void setSkyBlend(float skyBlend);
        void setHeightEnabled(bool heightEnabled);
        void setBaseHeight(float baseHeight);
        void setHeightFalloff(float heightFalloff);
        void setVolumetricEnabled(bool volumetricEnabled);
        void setVolumetricTemporal(bool volumetricTemporal);
        void setVolumetricDistance(float volumetricDistance);
        void setVolumetricAnisotropy(float volumetricAnisotropy);
        void setVolumetricQuality(FogQuality volumetricQuality);
    };
}

#endif //FOG_H
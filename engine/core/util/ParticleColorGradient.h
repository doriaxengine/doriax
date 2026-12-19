// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef PARTICLECOLORGRADIENT_H
#define PARTICLECOLORGRADIENT_H

#include "math/Vector3.h"
#include <algorithm>
#include <vector>

namespace doriax{

    struct ParticleColorGradientStop{
        float time = 0.0f; // normalized [0,1] over particle lifetime
        Vector3 color = Vector3(1,1,1);

        bool operator==(const ParticleColorGradientStop& other) const{
            return time == other.time && color == other.color;
        }
    };

    struct ParticleColorGradient{
        std::vector<ParticleColorGradientStop> stops;
        bool useSRGB = true;

        void normalize(){
            for (ParticleColorGradientStop& stop : stops){
                if (stop.time < 0.0f) stop.time = 0.0f;
                if (stop.time > 1.0f) stop.time = 1.0f;
            }
            std::stable_sort(stops.begin(), stops.end(), [](const ParticleColorGradientStop& first, const ParticleColorGradientStop& second){
                return first.time < second.time;
            });
        }

        bool operator==(const ParticleColorGradient& other) const{
            return useSRGB == other.useSRGB && stops == other.stops;
        }
    };

}

#endif //PARTICLECOLORGRADIENT_H

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef MESHPOLYGON_H
#define MESHPOLYGON_H

#include "Mesh.h"

namespace doriax{
    class DORIAX_API MeshPolygon: public Mesh{

    public:
        MeshPolygon(Scene* scene);
        MeshPolygon(Scene* scene, Entity entity);
        virtual ~MeshPolygon();

        bool createPolygon();

        void addVertex(Vector3 vertex);
        void addVertex(float x, float y);

        void clearVertices();

        unsigned int getWidth();
        unsigned int getHeight();

        void setFlipY(bool flipY);
        bool isFlipY() const;

        // bends it with the 2D bones under skeleton, by nearness
        void bindSkin2D(Entity skeleton);
        void removeSkin2D();
    };
}

#endif //MESHPOLYGON_H
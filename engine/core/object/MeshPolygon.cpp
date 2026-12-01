// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT


#include "MeshPolygon.h"

#include "Engine.h"
#include "component/MeshPolygonComponent.h"
#include "component/Skin2DComponent.h"
#include "component/SkinComponent.h"
#include "subsystem/MeshSystem.h"

using namespace doriax;

MeshPolygon::MeshPolygon(Scene* scene): Mesh(scene){
    addComponent<MeshPolygonComponent>();

    MeshComponent& mesh = getComponent<MeshComponent>();
    mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLE_STRIP;
    // its image spans it once, repeat would bleed the opposite edge
    mesh.submeshes[0].material.baseColorTexture.setWrapU(TextureWrap::CLAMP_TO_EDGE);
    mesh.submeshes[0].material.baseColorTexture.setWrapV(TextureWrap::CLAMP_TO_EDGE);
}

MeshPolygon::MeshPolygon(Scene* scene, Entity entity): Mesh(scene, entity){
}

MeshPolygon::~MeshPolygon(){
}

bool MeshPolygon::createPolygon(){
    MeshPolygonComponent& pcomp = getComponent<MeshPolygonComponent>();
    MeshComponent& mesh = getComponent<MeshComponent>();

    // built as MeshSystem does, with its bone weights
    Skin2DComponent* skin2d = scene->findComponent<Skin2DComponent>(entity);
    SkinComponent* palette = skin2d ? scene->findComponent<SkinComponent>(entity) : NULL;
    return scene->getSystem<MeshSystem>()->createOrUpdateMeshPolygon(pcomp, mesh, skin2d, palette);
}

void MeshPolygon::addVertex(Vector3 vertex){
    MeshPolygonComponent& pcomp = getComponent<MeshPolygonComponent>();

    pcomp.points.push_back({vertex, Vector4(1.0f, 1.0f, 1.0f, 1.0f)});

    pcomp.needUpdatePolygon = true;
}

void MeshPolygon::addVertex(float x, float y){
   addVertex(Vector3(x, y, 0));
}

void MeshPolygon::clearVertices(){
    MeshPolygonComponent& pcomp = getComponent<MeshPolygonComponent>();

    pcomp.points.clear();

    pcomp.needUpdatePolygon = true;
}

void MeshPolygon::bindSkin2D(Entity skeleton){
    if (!scene->findComponent<Skin2DComponent>(entity)){
        scene->addComponent<Skin2DComponent>(entity, {});
    }
    Skin2DComponent& skin = getComponent<Skin2DComponent>();

    skin.skeleton = skeleton;
    skin.bones = MeshSystem::generateSkin2DBones(scene, entity, skeleton);
    skin.needUpdateSkin = true;
}

void MeshPolygon::removeSkin2D(){
    if (scene->findComponent<Skin2DComponent>(entity)){
        scene->removeComponent<Skin2DComponent>(entity);
    }
    // drawn again without the bone weights
    getComponent<MeshPolygonComponent>().needUpdatePolygon = true;
}

unsigned int MeshPolygon::getWidth(){
    MeshPolygonComponent& pcomp = getComponent<MeshPolygonComponent>();

    return pcomp.width;
}

unsigned int MeshPolygon::getHeight(){
    MeshPolygonComponent& pcomp = getComponent<MeshPolygonComponent>();

    return pcomp.height;
}

void MeshPolygon::setFlipY(bool flipY){
    MeshPolygonComponent& pcomp = getComponent<MeshPolygonComponent>();

    pcomp.automaticFlipY = false;
    if (pcomp.flipY != flipY){
        pcomp.flipY = flipY;

        pcomp.needUpdatePolygon = true;
    }
}

bool MeshPolygon::isFlipY() const{
    MeshPolygonComponent& pcomp = getComponent<MeshPolygonComponent>();

    return pcomp.flipY;
}
// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "CreateEntityCmd.h"

#include "editor/Out.h"
#include "util/ShapeParameters.h"
#include "util/ProjectUtils.h"
#include "subsystem/PhysicsSystem.h"
#include "util/ScopedRedoEntityIds.h"
#include "Stream.h"
#include "command/type/DeleteEntityCmd.h"

using namespace doriax;

editor::CreateEntityCmd::CreateEntityCmd(Project* project, uint32_t sceneId, std::string entityName, bool addToBundle){
    this->project = project;
    this->sceneId = sceneId;
    this->entityName = entityName;
    this->entity = NULL_ENTITY;
    this->parent = NULL_ENTITY;
    this->type = EntityCreationType::EMPTY;
    this->addToBundle = addToBundle;
    this->wasModified = project->getScene(sceneId)->isModified;
    this->wasMainCamera = false;
    this->updateFlags = 0;
}

editor::CreateEntityCmd::CreateEntityCmd(Project* project, uint32_t sceneId, std::string entityName, EntityCreationType type, bool addToBundle){
    this->project = project;
    this->sceneId = sceneId;
    this->entityName = entityName;
    this->entity = NULL_ENTITY;
    this->parent = NULL_ENTITY;
    this->type = type;
    this->addToBundle = addToBundle;
    this->wasModified = project->getScene(sceneId)->isModified;
    this->wasMainCamera = false;
    this->updateFlags = 0;
}

editor::CreateEntityCmd::CreateEntityCmd(Project* project, uint32_t sceneId, std::string entityName, EntityCreationType type, Entity parent, bool addToBundle){
    this->project = project;
    this->sceneId = sceneId;
    this->entityName = entityName;
    this->entity = NULL_ENTITY;
    this->parent = parent;
    this->type = type;
    this->addToBundle = addToBundle;
    this->wasModified = project->getScene(sceneId)->isModified;
    this->wasMainCamera = false;
    this->updateFlags = 0;
}

bool editor::CreateEntityCmd::execute(){
    SceneProject* sceneProject = project->getScene(sceneId);

    if (!sceneProject){
        return false;
    }

    Scene* scene = sceneProject->scene;
    oldLayouts = Catalog::getLayouts(scene);
    ScopedRedoEntityIds redoIds(*scene, firstRunIds);
    childEntities.clear();

    auto registerChildEntity = [this](Entity childEntity, Entity childParent){
        childEntities.push_back({childEntity, childParent});
    };

    if (entity == NULL_ENTITY){
        entity = scene->createUserEntity();
    }else{
        if (!scene->recreateEntity(entity)){
            entity = scene->createUserEntity();
        }
    }

    if (type == EntityCreationType::OBJECT){

        scene->addComponent<Transform>(entity, {});

    }else if (type == EntityCreationType::BOX){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});

        ShapeParameters shapeDefs;
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        scene->getSystem<MeshSystem>()->createBox(mesh, shapeDefs.boxWidth, shapeDefs.boxHeight, shapeDefs.boxDepth);

    }else if (type == EntityCreationType::PLANE){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});

        ShapeParameters shapeDefs;
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        scene->getSystem<MeshSystem>()->createPlane(mesh, shapeDefs.planeWidth, shapeDefs.planeDepth);

    }else if (type == EntityCreationType::WALL){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});

        ShapeParameters shapeDefs;
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        scene->getSystem<MeshSystem>()->createWall(mesh, shapeDefs.wallWidth, shapeDefs.wallHeight);

    }else if (type == EntityCreationType::MIRROR){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});
        scene->addComponent<MirrorComponent>(entity, {}); // default normal +Z matches the wall
        updateFlags |= Catalog::getComponentStructuralUpdateFlags(ComponentType::MirrorComponent);

        ShapeParameters shapeDefs;
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        scene->getSystem<MeshSystem>()->createWall(mesh, shapeDefs.wallWidth, shapeDefs.wallHeight);

    }else if (type == EntityCreationType::SPHERE){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});

        ShapeParameters shapeDefs;
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        scene->getSystem<MeshSystem>()->createSphere(mesh, shapeDefs.sphereRadius, shapeDefs.sphereSlices, shapeDefs.sphereStacks);

    }else if (type == EntityCreationType::CYLINDER){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});

        ShapeParameters shapeDefs;
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        scene->getSystem<MeshSystem>()->createCylinder(mesh, shapeDefs.cylinderBaseRadius, shapeDefs.cylinderTopRadius, shapeDefs.cylinderHeight, shapeDefs.cylinderSlices, shapeDefs.cylinderStacks);

    }else if (type == EntityCreationType::CAPSULE){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});

        ShapeParameters shapeDefs;
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        scene->getSystem<MeshSystem>()->createCapsule(mesh, shapeDefs.capsuleBaseRadius, shapeDefs.capsuleTopRadius, shapeDefs.capsuleHeight, shapeDefs.capsuleSlices, shapeDefs.capsuleStacks);

    }else if (type == EntityCreationType::TORUS){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});

        ShapeParameters shapeDefs;
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        scene->getSystem<MeshSystem>()->createTorus(mesh, shapeDefs.torusRadius, shapeDefs.torusRingRadius, shapeDefs.torusSides, shapeDefs.torusRings);

    }else if (type == EntityCreationType::IMAGE){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIComponent>(entity, {});
        scene->addComponent<ImageComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 100;
        layout.height = 100;

    }else if (type == EntityCreationType::TEXT){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIComponent>(entity, {});
        scene->addComponent<TextComponent>(entity, {});

        TextComponent& textComp = scene->getComponent<TextComponent>(entity);
        textComp.text = "Text";
        textComp.needUpdateText = true;

    }else if (type == EntityCreationType::BUTTON){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIComponent>(entity, {});
        scene->addComponent<ButtonComponent>(entity, {});
        scene->addComponent<ImageComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 150;
        layout.height = 50;

        ButtonComponent& buttonComp = scene->getComponent<ButtonComponent>(entity);
        scene->getSystem<UISystem>()->createButtonObjects(entity, buttonComp);

        registerChildEntity(buttonComp.label, entity);

        scene->setEntityName(buttonComp.label, "Label");

        TextComponent& textComp = scene->getComponent<TextComponent>(buttonComp.label);
        textComp.text = "Button";
        textComp.needUpdateText = true;

    }else if (type == EntityCreationType::SCROLLBAR){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIComponent>(entity, {});
        scene->addComponent<ScrollbarComponent>(entity, {});
        scene->addComponent<ImageComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 16;
        layout.height = 200;

        ScrollbarComponent& scrollbarComp = scene->getComponent<ScrollbarComponent>(entity);
        scene->getSystem<UISystem>()->createScrollbarObjects(entity, scrollbarComp);

        registerChildEntity(scrollbarComp.bar, entity);

        scene->setEntityName(scrollbarComp.bar, "Bar");

        UIComponent& barUi = scene->getComponent<UIComponent>(scrollbarComp.bar);
        barUi.color = Vector4(0.45f, 0.45f, 0.5f, 1.0f);

    }else if (type == EntityCreationType::SCROLLVIEW){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIComponent>(entity, {});
        scene->addComponent<ScrollViewComponent>(entity, {});
        scene->addComponent<ImageComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 250;
        layout.height = 200;

        scene->getComponent<UIComponent>(entity).color = Vector4(0.0f, 0.0f, 0.0f, 0.4f);

        // under the bars in the drawing order
        Entity content = scene->createUserEntity();
        scene->addComponent<Transform>(content, {});
        scene->addComponent<UILayoutComponent>(content, {});
        scene->addComponent<UIContainerComponent>(content, {});
        scene->addEntityChild(entity, content, false);

        UILayoutComponent& contentLayout = scene->getComponent<UILayoutComponent>(content);
        contentLayout.anchorPreset = AnchorPreset::TOP_WIDE;
        contentLayout.usingAnchors = true;

        ScrollViewComponent& viewComp = scene->getComponent<ScrollViewComponent>(entity);
        scene->getSystem<UISystem>()->createScrollViewObjects(entity, viewComp);

        scene->setEntityName(content, "Content");
        scene->setEntityName(viewComp.verticalBar, "VerticalBar");
        scene->setEntityName(viewComp.horizontalBar, "HorizontalBar");

        registerChildEntity(content, entity);
        for (Entity bar : {viewComp.verticalBar, viewComp.horizontalBar}){
            Entity handle = scene->getComponent<ScrollbarComponent>(bar).bar;
            scene->setEntityName(handle, "Bar");

            registerChildEntity(bar, entity);
            registerChildEntity(handle, bar);
        }

    }else if (type == EntityCreationType::PROGRESSBAR){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIComponent>(entity, {});
        scene->addComponent<ProgressbarComponent>(entity, {});
        scene->addComponent<ImageComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 200;
        layout.height = 16;

        ProgressbarComponent& progressbarComp = scene->getComponent<ProgressbarComponent>(entity);
        scene->getSystem<UISystem>()->createProgressbarObjects(entity, progressbarComp);

        registerChildEntity(progressbarComp.fill, entity);

        scene->setEntityName(progressbarComp.fill, "Fill");

        UIComponent& fillUi = scene->getComponent<UIComponent>(progressbarComp.fill);
        fillUi.color = Vector4(0.3f, 0.7f, 0.4f, 1.0f);

        progressbarComp.value = 0.5f;
        progressbarComp.needUpdateProgressbar = true;

    }else if (type == EntityCreationType::TEXTEDIT){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIComponent>(entity, {});
        scene->addComponent<TextEditComponent>(entity, {});
        scene->addComponent<ImageComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 200;
        layout.height = 32;

        TextEditComponent& textEditComp = scene->getComponent<TextEditComponent>(entity);
        scene->getSystem<UISystem>()->createTextEditObjects(entity, textEditComp);

        scene->setEntityName(textEditComp.text, "Text");
        scene->setEntityName(textEditComp.selection, "Selection");
        scene->setEntityName(textEditComp.cursor, "Cursor");

        registerChildEntity(textEditComp.text, entity);
        registerChildEntity(textEditComp.selection, entity);
        registerChildEntity(textEditComp.cursor, entity);

        TextComponent& textComp = scene->getComponent<TextComponent>(textEditComp.text);
        textComp.text = "";
        textComp.multiline = false;
        textComp.needUpdateText = true;

        textEditComp.placeholder = "Enter text...";
        textEditComp.needUpdateTextEdit = true;

    }else if (type == EntityCreationType::PANEL){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIComponent>(entity, {});
        scene->addComponent<PanelComponent>(entity, {});
        scene->addComponent<ImageComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 250;
        layout.height = 150;

        ImageComponent& imgComp = scene->getComponent<ImageComponent>(entity);
        imgComp.patchMarginTop = 32;

        PanelComponent& panelComp = scene->getComponent<PanelComponent>(entity);
        scene->getSystem<UISystem>()->createPanelObjects(entity, panelComp);

        scene->setEntityName(panelComp.headerimage, "HeaderImage");
        scene->setEntityName(panelComp.headercontainer, "HeaderContainer");
        scene->setEntityName(panelComp.headertext, "HeaderText");

        registerChildEntity(panelComp.headerimage, entity);
        registerChildEntity(panelComp.headercontainer, panelComp.headerimage);
        registerChildEntity(panelComp.headertext, panelComp.headercontainer);

        TextComponent& titleComp = scene->getComponent<TextComponent>(panelComp.headertext);
        titleComp.text = "Panel";
        titleComp.needUpdateText = true;

        panelComp.needUpdatePanel = true;

    }else if (type == EntityCreationType::POLYGON){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIComponent>(entity, {});
        scene->addComponent<PolygonComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 100;
        layout.height = 100;

        PolygonComponent& polygonComp = scene->getComponent<PolygonComponent>(entity);
        polygonComp.points.push_back({Vector3(0, 0, 0), Vector4(1.0f, 1.0f, 1.0f, 1.0f)});
        polygonComp.points.push_back({Vector3(100, 0, 0), Vector4(1.0f, 1.0f, 1.0f, 1.0f)});
        polygonComp.points.push_back({Vector3(0, 100, 0), Vector4(1.0f, 1.0f, 1.0f, 1.0f)});
        polygonComp.points.push_back({Vector3(100, 100, 0), Vector4(1.0f, 1.0f, 1.0f, 1.0f)});
        polygonComp.needUpdatePolygon = true;

    }else if (type == EntityCreationType::CONTAINER){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});
        scene->addComponent<UIContainerComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 100;
        layout.height = 100;

    }else if (type == EntityCreationType::SPACER){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<UILayoutComponent>(entity, {});

        UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
        layout.width = 20;
        layout.height = 20;

    }else if (type == EntityCreationType::SPRITE){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});
        scene->addComponent<SpriteComponent>(entity, {});

        SpriteComponent& sprite = scene->getComponent<SpriteComponent>(entity);
        sprite.width = 100;
        sprite.height = 100;

        // counted now: a save can come before the first draw
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        mesh.numSubmeshes = 1;
        // as Sprite does, repeat would bleed the opposite edge
        Texture& texture = mesh.submeshes[0].material.baseColorTexture;
        texture.setWrapU(TextureWrap::CLAMP_TO_EDGE);
        texture.setWrapV(TextureWrap::CLAMP_TO_EDGE);

    }else if (type == EntityCreationType::TILEMAP){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});
        scene->addComponent<TilemapComponent>(entity, {});

        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        mesh.numSubmeshes = 1;
        // as Tilemap does, atlas tiles would bleed the opposite edge
        mesh.submeshes[0].material.baseColorTexture.setWrapU(TextureWrap::CLAMP_TO_EDGE);
        mesh.submeshes[0].material.baseColorTexture.setWrapV(TextureWrap::CLAMP_TO_EDGE);

        TilemapComponent& tilemap = scene->getComponent<TilemapComponent>(entity);
        tilemap.width = 100;
        tilemap.height = 100;

    }else if (type == EntityCreationType::DIRECTIONAL_LIGHT){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<LightComponent>(entity, {});
        updateFlags |= Catalog::getComponentStructuralUpdateFlags(ComponentType::LightComponent);

        LightComponent& light = scene->getComponent<LightComponent>(entity);
        light.type = LightType::DIRECTIONAL;
        light.direction = Vector3(0.0f, -1.0f, 0.0f);
        light.intensity = 4.0f;

    }else if (type == EntityCreationType::POINT_LIGHT){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<LightComponent>(entity, {});
        updateFlags |= Catalog::getComponentStructuralUpdateFlags(ComponentType::LightComponent);

        LightComponent& light = scene->getComponent<LightComponent>(entity);
        light.type = LightType::POINT;
        light.range = 10.0f;
        light.intensity = 30.0f;

    }else if (type == EntityCreationType::SPOT_LIGHT){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<LightComponent>(entity, {});
        updateFlags |= Catalog::getComponentStructuralUpdateFlags(ComponentType::LightComponent);

        LightComponent& light = scene->getComponent<LightComponent>(entity);
        light.type = LightType::SPOT;
        light.direction = Vector3(0.0f, -1.0f, 0.0f);
        light.range = 10.0f;
        light.intensity = 30.0f;

    }else if (type == EntityCreationType::POINT_LIGHT_2D){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<Light2DComponent>(entity, {});
        updateFlags |= Catalog::getComponentStructuralUpdateFlags(ComponentType::Light2DComponent);

        Light2DComponent& light = scene->getComponent<Light2DComponent>(entity);
        light.range = 200.0f;
        light.intensity = 1.0f;

    }else if (type == EntityCreationType::BONE_2D){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<Bone2DComponent>(entity, {});

        // a bone made under another starts at its end, as the next of a chain
        if (Bone2DComponent* parentBone = scene->findComponent<Bone2DComponent>(parent)){
            scene->getComponent<Transform>(entity).position = Vector3(parentBone->length, 0.0f, 0.0f);
        }

    }else if (type == EntityCreationType::OCCLUDER_2D){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<Occluder2DComponent>(entity, {});
        updateFlags |= Catalog::getComponentStructuralUpdateFlags(ComponentType::Occluder2DComponent);

        // a standalone occluder entity has no sibling mesh for AUTO_QUAD to derive
        // an outline from, so start as an editable polygon with a default square
        Occluder2DComponent& occluder = scene->getComponent<Occluder2DComponent>(entity);
        occluder.shape = Occluder2DShape::POLYGON;
        occluder.points.push_back(Vector2(-50.0f, -50.0f));
        occluder.points.push_back(Vector2(50.0f, -50.0f));
        occluder.points.push_back(Vector2(50.0f, 50.0f));
        occluder.points.push_back(Vector2(-50.0f, 50.0f));

    }else if (type == EntityCreationType::JOINT2D){

        scene->addComponent<Joint2DComponent>(entity, {});

    }else if (type == EntityCreationType::JOINT3D){

        scene->addComponent<Joint3DComponent>(entity, {});

    }else if (type == EntityCreationType::BODY2D){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<Body2DComponent>(entity, {});

    }else if (type == EntityCreationType::BODY3D){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<Body3DComponent>(entity, {});

    }else if (type == EntityCreationType::CHARACTER3D){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<Character3DComponent>(entity, {});

    }else if (type == EntityCreationType::CHARACTER2D){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<Character2DComponent>(entity, {});

    }else if (type == EntityCreationType::CLOTH3D){

        // a 2 m sheet seen from both sides, hanging from one edge
        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});

        const unsigned int segments = 20;
        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        scene->getSystem<MeshSystem>()->createPlane(mesh, 2.0f, 2.0f, 1, segments);
        mesh.submeshes[0].faceCulling = false;

        SoftBody3DComponent softBody;
        for (uint32_t i = 0; i <= segments; i++){
            softBody.pinnedVertices.push_back(i);
        }
        scene->addComponent<SoftBody3DComponent>(entity, softBody);

    }else if (type == EntityCreationType::VEHICLE3D){

        scene->addComponent<Transform>(entity, {});

        auto addPart = [&](const char* name, const Vector3& position, const Vector4& color) -> MeshComponent& {
            Entity part = scene->createUserEntity();
            scene->setEntityName(part, name);
            scene->addComponent<Transform>(part, {});
            scene->addComponent<MeshComponent>(part, {});
            scene->getComponent<Transform>(part).position = position;
            scene->addEntityChild(entity, part, false);
            registerChildEntity(part, entity);

            MeshComponent& mesh = scene->getComponent<MeshComponent>(part);
            mesh.submeshes[0].material.baseColorFactor = color;
            return mesh;
        };
        auto meshes = scene->getSystem<MeshSystem>();
        const Vector4 dark(0.03f, 0.03f, 0.03f, 1.0f);

        // standing on the ground, faces +Z
        meshes->createBox(addPart("Chassis", Vector3(0.0f, 0.65f, 0.0f), Vector4(0.6f, 0.05f, 0.03f, 1.0f)), 1.7f, 0.5f, 4.2f);
        meshes->createBox(addPart("Cabin", Vector3(0.0f, 1.15f, -0.4f), dark), 1.5f, 0.5f, 2.0f);
        for (const char* name : {"WheelFrontLeft", "WheelFrontRight", "WheelBackLeft", "WheelBackRight"}){
            const std::string wheel = name;
            const Vector3 position(wheel.find("Left") != std::string::npos ? 0.8f : -0.8f, 0.35f, wheel.find("Front") != std::string::npos ? 1.3f : -1.3f);
            meshes->createCylinder(addPart(name, position, dark), 0.35f, 0.35f, 0.25f);
            scene->getComponent<Transform>(childEntities.back().entity).rotation = Quaternion(90.0f, Vector3::UNIT_Z);
        }

        Vehicle3DComponent vehicle;
        vehicle.axles = PhysicsSystem::findVehicle3DAxles(scene, entity);

        Body3DComponent body;
        body.type = BodyType::DYNAMIC;
        body.shapes[0] = PhysicsSystem::fitVehicle3DBody(scene, entity, vehicle.axles);
        body.numShapes = 1;

        scene->addComponent<Body3DComponent>(entity, body);
        scene->addComponent<Vehicle3DComponent>(entity, vehicle);

    }else if (type == EntityCreationType::SKY){

        scene->addComponent<SkyComponent>(entity, {});

    }else if (type == EntityCreationType::FOG){

        scene->addComponent<FogComponent>(entity, {});
        updateFlags |= Catalog::getComponentStructuralUpdateFlags(ComponentType::FogComponent);

    }else if (type == EntityCreationType::REFLECTION_PROBE){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<ReflectionProbeComponent>(entity, {});
        updateFlags |= Catalog::getComponentStructuralUpdateFlags(ComponentType::ReflectionProbeComponent);

    }else if (type == EntityCreationType::ANIMATION){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<AnimationComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::SPRITE_ANIMATION){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<SpriteAnimationComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::POSITION_ACTION){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<TimedActionComponent>(entity, {});
        scene->addComponent<PositionActionComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::ROTATION_ACTION){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<TimedActionComponent>(entity, {});
        scene->addComponent<RotationActionComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::SCALE_ACTION){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<TimedActionComponent>(entity, {});
        scene->addComponent<ScaleActionComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::COLOR_ACTION){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<TimedActionComponent>(entity, {});
        scene->addComponent<ColorActionComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::ALPHA_ACTION){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<TimedActionComponent>(entity, {});
        scene->addComponent<AlphaActionComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::TRANSLATE_TRACKS){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<KeyframeTracksComponent>(entity, {});
        scene->addComponent<TranslateTracksComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::ROTATE_TRACKS){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<KeyframeTracksComponent>(entity, {});
        scene->addComponent<RotateTracksComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::SCALE_TRACKS){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<KeyframeTracksComponent>(entity, {});
        scene->addComponent<ScaleTracksComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::MORPH_TRACKS){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<KeyframeTracksComponent>(entity, {});
        scene->addComponent<MorphTracksComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::CAMERA){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<CameraComponent>(entity, {});

        CameraComponent& camera = scene->getComponent<CameraComponent>(entity);
        camera.useTarget = false;

        float width = static_cast<float>(Engine::getCanvasWidth());
        float height = static_cast<float>(Engine::getCanvasHeight());
        if (width <= 0) width = 800;
        if (height <= 0) height = 600;

        if (sceneProject->sceneType == SceneType::SCENE_2D || sceneProject->sceneType == SceneType::SCENE_UI){
            camera.type = CameraType::CAMERA_ORTHO;

            camera.leftClip = 0;
            camera.rightClip = width;
            camera.bottomClip = 0;
            camera.topClip = height;
            camera.nearClip = DEFAULT_ORTHO_NEAR;
            camera.farClip = DEFAULT_ORTHO_FAR;
            camera.transparentSort = false;
            camera.depthTest = false;

            Transform& cameratransform = scene->getComponent<Transform>(entity);
            cameratransform.position = Vector3(0.0f, 0.0f, 1.0f);
        }else{
            camera.type = CameraType::CAMERA_PERSPECTIVE;
            camera.yfov = 0.75f;

            if (Engine::getCanvasWidth() != 0 && Engine::getCanvasHeight() != 0) {
                camera.aspect = (float) Engine::getCanvasWidth() / (float) Engine::getCanvasHeight();
            }else{
                camera.aspect = 1.0;
            }

            camera.nearClip = DEFAULT_PERSPECTIVE_NEAR;
            camera.farClip = DEFAULT_PERSPECTIVE_FAR;

            // centered like other 3D engines, used when switched to orthographic
            camera.leftClip = -width / 2.0f;
            camera.rightClip = width / 2.0f;
            camera.bottomClip = -height / 2.0f;
            camera.topClip = height / 2.0f;
        }

        if (sceneProject->mainCamera == NULL_ENTITY){
            sceneProject->mainCamera = entity;
            wasMainCamera = true;
        }

    }else if (type == EntityCreationType::SOUND){

        scene->addComponent<SoundComponent>(entity, {});

    }else if (type == EntityCreationType::SOUND_3D){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<SoundComponent>(entity, {});

    }else if (type == EntityCreationType::MODEL){

        // the load adds a mesh when the geometry is not on node children
        scene->addComponent<Transform>(entity, {});
        scene->addComponent<ModelComponent>(entity, {});

    }else if (type == EntityCreationType::PARTICLES){

        scene->addComponent<ActionComponent>(entity, {});
        scene->addComponent<ParticlesComponent>(entity, {});
        if (parent != NULL_ENTITY){
            scene->getComponent<ActionComponent>(entity).target = parent;
        }

    }else if (type == EntityCreationType::POINTS){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<PointsComponent>(entity, {});

    }else if (type == EntityCreationType::LINES){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<LinesComponent>(entity, {});

    }else if (type == EntityCreationType::MESH_POLYGON){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});
        scene->addComponent<MeshPolygonComponent>(entity, {});

        MeshComponent& mesh = scene->getComponent<MeshComponent>(entity);
        mesh.submeshes[0].primitiveType = PrimitiveType::TRIANGLE_STRIP;
        // as MeshPolygon does, its image spans it once
        mesh.submeshes[0].material.baseColorTexture.setWrapU(TextureWrap::CLAMP_TO_EDGE);
        mesh.submeshes[0].material.baseColorTexture.setWrapV(TextureWrap::CLAMP_TO_EDGE);

        MeshPolygonComponent& polygonComp = scene->getComponent<MeshPolygonComponent>(entity);
        polygonComp.points.push_back({Vector3(0, 0, 0), Vector4(1.0f, 1.0f, 1.0f, 1.0f)});
        polygonComp.points.push_back({Vector3(100, 0, 0), Vector4(1.0f, 1.0f, 1.0f, 1.0f)});
        polygonComp.points.push_back({Vector3(0, 100, 0), Vector4(1.0f, 1.0f, 1.0f, 1.0f)});
        polygonComp.points.push_back({Vector3(100, 100, 0), Vector4(1.0f, 1.0f, 1.0f, 1.0f)});
        polygonComp.needUpdatePolygon = true;

    }else if (type == EntityCreationType::TERRAIN){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<MeshComponent>(entity, {});
        scene->addComponent<TerrainComponent>(entity, {});

    }else if (type == EntityCreationType::WATER){

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<WaterComponent>(entity, {});

    }else if (type == EntityCreationType::WATER_EXCLUSION){

        // a hull needs meshes, which a new entity has none of
        WaterExclusionComponent exclusion;
        exclusion.shape = WaterExclusionShape::BOX;

        scene->addComponent<Transform>(entity, {});
        scene->addComponent<WaterExclusionComponent>(entity, exclusion);

    }

    if (parent != NULL_ENTITY){
        scene->addEntityChild(parent, entity, false);
    }

    // named where it went; an action's parent is only its target
    Transform* placed = scene->findComponent<Transform>(entity);
    entityName = ProjectUtils::makeUniqueEntityName(scene, sceneProject->entities, placed ? placed->parent : NULL_ENTITY,
                                                    entityName, {entity}, type == EntityCreationType::BONE_2D);
    scene->setEntityName(entity, entityName);

    // Apply all property setters
    for (const auto& [componentType, properties] : propertySetters) {
        for (const auto& [propertyName, propertySetter] : properties) {
            propertySetter(entity);
        }
    }

    Catalog::updateEntity(scene, entity, updateFlags);

    sceneProject->entities.push_back(entity);
    for (const auto& child : childEntities){
        // a position given to the entity is not its parts'
        Catalog::updateEntity(scene, child.entity, updateFlags & ~UpdateFlags_Layout_Anchors);
        sceneProject->entities.push_back(child.entity);
    }
    // one put last among the transforms is in its place already
    auto transforms = scene->getComponentArray<Transform>();
    const bool last = childEntities.empty() && scene->findComponent<Transform>(entity)
        && transforms->getIndex(entity) + 1 == transforms->size();
    if (!last){
        ProjectUtils::sortEntitiesByTransformOrder(scene, sceneProject->entities);
    }

    if (!quiet){
        lastSelected = project->getSelectedEntities(sceneId);
        project->setSelectedEntity(sceneId, entity);
    }

    sceneProject->isModified = true;

    addToBundle = addToBundle && !project->isScenePlaying(sceneId);
    if (addToBundle){
        project->addEntityToBundle(sceneId, std::vector<Entity>{entity}, parent, false);
    }

    if (!quiet){
        editor::Out::info("Created entity '%s' at scene '%s'", entityName.c_str(), sceneProject->name.c_str());
    }

    return true;
}

void editor::CreateEntityCmd::undo(){
    SceneProject* sceneProject = project->getScene(sceneId);

    if (sceneProject){
        if (addToBundle){
            project->removeEntityFromBundle(sceneId, entity, false);
        }

        if (wasMainCamera && sceneProject->mainCamera == entity){
            sceneProject->mainCamera = NULL_ENTITY;
        }

        std::vector<Entity> entitiesToDestroy;
        entitiesToDestroy.reserve(childEntities.size() + 1);
        for (auto it = childEntities.rbegin(); it != childEntities.rend(); ++it) {
            entitiesToDestroy.push_back(it->entity);
        }
        entitiesToDestroy.push_back(entity);
        DeleteEntityCmd::destroyEntities(sceneProject->scene, entitiesToDestroy,
            sceneProject->entities, project, sceneId);
        Catalog::setLayouts(sceneProject->scene, oldLayouts);

        sceneProject->isModified = wasModified;
    }
}

bool editor::CreateEntityCmd::mergeWith(editor::Command* otherCommand){
    return false;
}

Entity editor::CreateEntityCmd::getEntity(){
    return entity;
}

void editor::CreateEntityCmd::setQuiet(bool quiet){
    this->quiet = quiet;
}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SceneRender2D.h"

#include "Project.h"
#include "LineDrawUtils.h"
#include "command/CommandHandle.h"
#include "command/type/PropertyCmd.h"
#include "subsystem/MeshSystem.h"
#include "subsystem/PhysicsSystem.h"
#include "imgui.h"

#include <algorithm>
#include <cmath>


using namespace doriax;

editor::SceneRender2D::SceneRender2D(Scene* scene, unsigned int width, unsigned int height, bool isUI): SceneRender(scene, true, false, 40, 2){
    this->isUI = isUI;

    if (isUI){
        camera->setType(CameraType::CAMERA_UI);
    }else{
        camera->setType(CameraType::CAMERA_ORTHO);
    }
    camera->setNearClip(-10000.0f);
    camera->setFarClip(10000.0f);
    camera->setTransparentSort(false);
    camera->setDepthTest(false);

    camera->slide(-50);
    camera->slideUp(-50);

    scene->setDefaultEntityPool(EntityPool::System);
    lines = new Lines(scene);
    lines->setLayers(EDITOR_LAYER);
    gridLines = new Lines(scene);
    gridLines->setLayers(EDITOR_LAYER);
    gridLines->addLine(Vector3::ZERO, Vector3::ZERO, Vector4::ZERO);
    gridLines->setVisible(false);
    tileLines = new Lines(scene);
    tileLines->setLayers(EDITOR_LAYER);
    tileLines->addLine(Vector3::ZERO, Vector3::ZERO, Vector4::ZERO);
    tileLines->setVisible(false);
    scene->setDefaultEntityPool(EntityPool::User);

    // above the skin they bend
    boneLines = new Lines(toolslayer.getScene());
    boneLines->addLine(Vector3::ZERO, Vector3::ZERO, Vector4::ZERO);
    boneLines->setVisible(false);

    createLines(width, height);

    viewportWidth = width;
    viewportHeight = height;
    applyZoomProjection();
}

editor::SceneRender2D::~SceneRender2D(){
    clearEntityOverlays();

    delete lines;
    delete selLines;
    delete childSelLines;
    delete gridLines;
    delete tileLines;
    delete boneLines;
}

void editor::SceneRender2D::clearEntityOverlays(){
    for (auto& pair : containerLines) {
        delete pair.second;
    }
    containerLines.clear();

    for (auto& pair : bodyLines) {
        delete pair.second;
    }
    bodyLines.clear();

    for (auto& pair : characterLines) {
        delete pair.second;
    }
    characterLines.clear();

    for (auto& pair : jointLines) {
        delete pair.second;
    }
    jointLines.clear();

    for (auto& pair : light2DLines) {
        delete pair.second;
    }
    light2DLines.clear();

    for (auto& pair : occluder2DLines) {
        delete pair.second;
    }
    occluder2DLines.clear();

    for (auto& pair : linePointLines) {
        delete pair.second;
    }
    linePointLines.clear();

    for (auto& pair : polygonPointLines) {
        delete pair.second;
    }
    polygonPointLines.clear();

    for (auto& pair : trackLines) {
        delete pair.second;
    }
    trackLines.clear();

    for (auto& pair : cameraObjects) {
        delete pair.second.icon;
        delete pair.second.lines;
    }
    cameraObjects.clear();

    for (auto& pair : soundObjects) {
        delete pair.second.icon;
    }
    soundObjects.clear();

    for (auto& pair : light2DObjects) {
        delete pair.second.icon;
    }
    light2DObjects.clear();
}

bool editor::SceneRender2D::instanciateBodyLines(Entity entity){
    if (bodyLines.find(entity) == bodyLines.end()){
        ScopedDefaultEntityPool sys(*scene, EntityPool::System);
        bodyLines[entity] = new Lines(scene);
        bodyLines[entity]->setLayers(EDITOR_LAYER);

        return true;
    }

    return false;
}

bool editor::SceneRender2D::instanciateCharacterLines(Entity entity){
    if (characterLines.find(entity) == characterLines.end()){
        ScopedDefaultEntityPool sys(*scene, EntityPool::System);
        characterLines[entity] = new Lines(scene);
        characterLines[entity]->setLayers(EDITOR_LAYER);

        return true;
    }

    return false;
}

bool editor::SceneRender2D::instanciateJointLines(Entity entity){
    if (jointLines.find(entity) == jointLines.end()){
        ScopedDefaultEntityPool sys(*scene, EntityPool::System);
        jointLines[entity] = new Lines(scene);
        jointLines[entity]->setLayers(EDITOR_LAYER);

        return true;
    }

    return false;
}

bool editor::SceneRender2D::instanciateLight2DLines(Entity entity){
    if (light2DLines.find(entity) == light2DLines.end()){
        ScopedDefaultEntityPool sys(*scene, EntityPool::System);
        light2DLines[entity] = new Lines(scene);
        light2DLines[entity]->setLayers(EDITOR_LAYER);

        return true;
    }

    return false;
}

bool editor::SceneRender2D::instanciateOccluder2DLines(Entity entity){
    if (occluder2DLines.find(entity) == occluder2DLines.end()){
        ScopedDefaultEntityPool sys(*scene, EntityPool::System);
        occluder2DLines[entity] = new Lines(scene);
        occluder2DLines[entity]->setLayers(EDITOR_LAYER);

        return true;
    }

    return false;
}

bool editor::SceneRender2D::instanciateLinePointLines(Entity entity){
    if (linePointLines.find(entity) == linePointLines.end()){
        ScopedDefaultEntityPool sys(*scene, EntityPool::System);
        linePointLines[entity] = new Lines(scene);
        linePointLines[entity]->setLayers(EDITOR_LAYER);

        return true;
    }

    return false;
}

bool editor::SceneRender2D::instanciatePolygonPointLines(Entity entity){
    if (polygonPointLines.find(entity) == polygonPointLines.end()){
        ScopedDefaultEntityPool sys(*scene, EntityPool::System);
        polygonPointLines[entity] = new Lines(scene);
        polygonPointLines[entity]->setLayers(EDITOR_LAYER);

        return true;
    }

    return false;
}

namespace{
    // an overlay's lines for a frame, updated in place while their count holds
    struct LineBatch{
        std::vector<LineData> lines;

        void addLine(const Vector3& pointA, const Vector3& pointB, const Vector4& color){
            LineData line;
            line.pointA = pointA;
            line.pointB = pointB;
            line.colorA = color;
            line.colorB = color;
            lines.push_back(line);
        }

        void apply(Lines* target) const{
            if (target->getNumLines() == lines.size()){
                for (size_t i = 0; i < lines.size(); i++){
                    target->updateLine(i, lines[i]);
                }
                return;
            }
            target->clearLines();
            for (const LineData& line : lines){
                target->addLine(line);
            }
        }
    };
}

// square marker for an editable point (occluder polygon points, line endpoints)
template<typename LineSink>
void editor::SceneRender2D::addPointHandle(LineSink* linesObj, const Vector3& worldPoint, float halfSize, const Vector4& color){
    linesObj->addLine(worldPoint + Vector3(-halfSize, -halfSize, 0.0f), worldPoint + Vector3(halfSize, -halfSize, 0.0f), color);
    linesObj->addLine(worldPoint + Vector3(halfSize, -halfSize, 0.0f), worldPoint + Vector3(halfSize, halfSize, 0.0f), color);
    linesObj->addLine(worldPoint + Vector3(halfSize, halfSize, 0.0f), worldPoint + Vector3(-halfSize, halfSize, 0.0f), color);
    linesObj->addLine(worldPoint + Vector3(-halfSize, halfSize, 0.0f), worldPoint + Vector3(-halfSize, -halfSize, 0.0f), color);
}

void editor::SceneRender2D::createOrUpdateLight2DLines(Entity entity, const Transform& transform, const Light2DComponent& light, bool visible, bool highlighted){
    Lines* lightLinesObj = light2DLines[entity];

    lightLinesObj->clearLines();
    lightLinesObj->setVisible(transform.visibleInHierarchy && visible);

    if (!transform.visibleInHierarchy || !visible){
        return;
    }

    float alpha = highlighted ? 1.0f : 0.35f;
    const Vector4 lightColor(1.0f, 0.85f, 0.3f, alpha);
    const Vector3 center = transform.worldPosition;

    // range circle
    LineDrawUtils::addCircle2D(lightLinesObj, center, light.range, lightColor, 48);

    // small center cross
    float markSize = overlayPx(6.0f) * zoom;
    lightLinesObj->addLine(center + Vector3(-markSize, 0.0f, 0.0f), center + Vector3(markSize, 0.0f, 0.0f), lightColor);
    lightLinesObj->addLine(center + Vector3(0.0f, -markSize, 0.0f), center + Vector3(0.0f, markSize, 0.0f), lightColor);
}

void editor::SceneRender2D::createOrUpdateOccluder2DLines(Entity entity, const Transform& transform, const Occluder2DComponent& occluder, bool visible, bool highlighted){
    Lines* occluderLinesObj = occluder2DLines[entity];

    occluderLinesObj->clearLines();
    occluderLinesObj->setVisible(transform.visibleInHierarchy && visible && occluder.enabled);

    if (!transform.visibleInHierarchy || !visible || !occluder.enabled){
        return;
    }

    float alpha = highlighted ? 1.0f : 0.35f;
    const Vector4 occluderColor(0.9f, 0.35f, 0.9f, alpha);
    const Vector4 handleColor(1.0f, 1.0f, 1.0f, alpha);
    const Matrix4& modelMatrix = transform.modelMatrix;

    // same outline the shadow pass builds: polygon points or the sibling mesh AABB
    std::vector<Vector2> points;
    bool closed = true;

    if (occluder.shape == Occluder2DShape::AUTO_QUAD){
        MeshComponent* mesh = scene->findComponent<MeshComponent>(entity);
        if (!mesh || mesh->aabb == AABB::ZERO){
            return;
        }
        Vector3 mn = mesh->aabb.getMinimum();
        Vector3 mx = mesh->aabb.getMaximum();
        points.push_back(Vector2(mn.x, mn.y));
        points.push_back(Vector2(mx.x, mn.y));
        points.push_back(Vector2(mx.x, mx.y));
        points.push_back(Vector2(mn.x, mx.y));
    }else{
        points = occluder.points;
        closed = occluder.closed;
    }

    if (points.size() < 2){
        return;
    }

    std::vector<Vector3> worldPoints;
    worldPoints.reserve(points.size());
    for (const Vector2& point : points){
        worldPoints.push_back(modelMatrix * Vector3(point.x, point.y, 0.0f));
    }

    size_t numSegments = closed ? worldPoints.size() : (worldPoints.size() - 1);
    for (size_t s = 0; s < numSegments; s++){
        occluderLinesObj->addLine(worldPoints[s], worldPoints[(s + 1) % worldPoints.size()], occluderColor);
    }

    // point handles (visual markers for the editable polygon points); the
    // sub-selected point is drawn bigger and in the selection color
    if (highlighted && occluder.shape == Occluder2DShape::POLYGON){
        const Vector4 selectedHandleColor(1.0f, 0.6f, 0.0f, 1.0f);
        bool hasPointSelection = (getSelectedOccluderPointEntity() == entity);

        for (size_t i = 0; i < worldPoints.size(); i++){
            bool pointSelected = hasPointSelection && ((int)i == getSelectedOccluderPointIndex());
            addPointHandle(occluderLinesObj, worldPoints[i],
                           overlayPx(pointSelected ? 6.0f : 4.0f) * zoom,
                           pointSelected ? selectedHandleColor : handleColor);
        }
    }
}

// endpoint handles for a selected Lines entity (the lines themselves are the
// entity's own rendered geometry); the sub-selected endpoint is drawn bigger
// and in the selection color
void editor::SceneRender2D::createOrUpdateLinePointLines(Entity entity, const Transform& transform, const LinesComponent& lines, bool visible){
    Lines* handlesObj = linePointLines[entity];

    handlesObj->clearLines();
    handlesObj->setVisible(transform.visibleInHierarchy && visible);

    if (!transform.visibleInHierarchy || !visible){
        return;
    }

    const Vector4 handleColor(1.0f, 1.0f, 1.0f, 1.0f);
    const Vector4 selectedHandleColor(1.0f, 0.6f, 0.0f, 1.0f);
    bool hasPointSelection = (getSelectedLinePointEntity() == entity);

    for (size_t i = 0; i < lines.lines.size(); i++){
        for (int e = 0; e < 2; e++){
            const Vector3& localPoint = (e == 0) ? lines.lines[i].pointA : lines.lines[i].pointB;
            Vector3 worldPoint = transform.modelMatrix * localPoint;

            bool pointSelected = hasPointSelection && ((int)(i * 2) + e == getSelectedLinePointIndex());
            addPointHandle(handlesObj, worldPoint,
                           overlayPx(pointSelected ? 6.0f : 4.0f) * zoom,
                           pointSelected ? selectedHandleColor : handleColor);
        }
    }
}

bool editor::SceneRender2D::instanciateTrackLines(Entity entity){
    if (trackLines.find(entity) == trackLines.end()){
        ScopedDefaultEntityPool sys(*scene, EntityPool::System);
        trackLines[entity] = new Lines(scene);
        trackLines[entity]->setLayers(EDITOR_LAYER);

        return true;
    }

    return false;
}

// path of a selected TranslateTracks entity: a polyline through its keyframe
// values (in the action target's parent space) with square point handles; the
// sub-selected point is drawn bigger and in the selection color
void editor::SceneRender2D::createOrUpdateTrackLines(Entity entity, const TranslateTracksComponent& tracks){
    Lines* trackObj = trackLines[entity];

    trackObj->clearLines();
    trackObj->setVisible(true);

    const Vector4 pathColor(0.4f, 0.75f, 1.0f, 1.0f);
    const Vector4 handleColor(1.0f, 1.0f, 1.0f, 1.0f);
    const Vector4 selectedHandleColor(1.0f, 0.6f, 0.0f, 1.0f);
    bool hasPointSelection = (getSelectedTrackPointEntity() == entity);

    Matrix4 worldMatrix = getTrackPointsWorldMatrix(entity);

    Vector3 prevWorldPoint;
    for (size_t i = 0; i < tracks.values.size(); i++){
        Vector3 worldPoint = worldMatrix * tracks.values[i];

        if (i > 0){
            trackObj->addLine(prevWorldPoint, worldPoint, pathColor);
        }
        prevWorldPoint = worldPoint;

        bool pointSelected = hasPointSelection && ((int)i == getSelectedTrackPointIndex());
        addPointHandle(trackObj, worldPoint,
                       overlayPx(pointSelected ? 6.0f : 4.0f) * zoom,
                       pointSelected ? selectedHandleColor : handleColor);
    }
}

// vertex handles for a selected Polygon / MeshPolygon entity; the sub-selected
// vertex is drawn bigger and in the selection color
void editor::SceneRender2D::createOrUpdatePolygonPointLines(Entity entity, const Transform& transform, const std::vector<PolygonPoint>& points, bool isMesh, bool visible){
    Lines* handlesObj = polygonPointLines[entity];

    handlesObj->clearLines();
    handlesObj->setVisible(transform.visibleInHierarchy && visible);

    if (!transform.visibleInHierarchy || !visible){
        return;
    }

    const Vector4 handleColor(1.0f, 1.0f, 1.0f, 1.0f);
    const Vector4 selectedHandleColor(1.0f, 0.6f, 0.0f, 1.0f);
    bool hasPointSelection = (getSelectedPolygonPointEntity() == entity && isSelectedPolygonPointMesh() == isMesh);

    for (size_t i = 0; i < points.size(); i++){
        Vector3 worldPoint = transform.modelMatrix * points[i].position;

        bool pointSelected = hasPointSelection && ((int)i == getSelectedPolygonPointIndex());
        addPointHandle(handlesObj, worldPoint,
                       overlayPx(pointSelected ? 6.0f : 4.0f) * zoom,
                       pointSelected ? selectedHandleColor : handleColor);
    }
}

// the capsule PhysicsSystem moves, upright against gravity however the entity turns
void editor::SceneRender2D::createOrUpdateCharacterLines(Entity entity, const Transform& transform, const Character2DComponent& character, bool visible, bool highlighted){
    Lines* linesObj = characterLines[entity];

    linesObj->clearLines();
    linesObj->setVisible(transform.visibleInHierarchy && visible);

    if (!transform.visibleInHierarchy || !visible){
        return;
    }

    const float scale = transform.worldScale.x;
    const bool uniform = scale > 0.0f && std::fabs(scale - transform.worldScale.y) <= 1.0e-4f * scale;
    const float radius = character.radius * std::fabs(scale);
    const float height = character.height * std::fabs(scale);
    if (!(radius > 0.0f) || !(height > 0.0f)){
        return;
    }

    const float alpha = highlighted ? 1.0f : 0.35f;
    // red when physics will not move it
    const bool blocked = !uniform || scene->findComponent<Body2DComponent>(entity);
    const Vector4 color = blocked ? Vector4(0.95f, 0.3f, 0.3f, alpha) : Vector4(0.45f, 0.95f, 0.35f, alpha);

    Vector2 up(0.0f, 1.0f);
    const Vector2 gravity = scene->getGravity2D();
    if (gravity.length() > 0.0f){
        up = -gravity / gravity.length();
    }
    const Vector2 right(up.y, -up.x);
    const Vector2 feet(transform.worldPosition.x, transform.worldPosition.y);
    const float z = transform.worldPosition.z;

    auto toWorld = [&](const Vector2& point){
        return Vector3(point.x, point.y, z);
    };

    auto addArc = [&](const Vector2& center, float startAngle, float endAngle, int segments){
        for (int i = 0; i < segments; i++){
            float a0 = startAngle + (endAngle - startAngle) * (float)i / (float)segments;
            float a1 = startAngle + (endAngle - startAngle) * (float)(i + 1) / (float)segments;
            Vector2 p0 = center + Vector2(std::cos(a0), std::sin(a0)) * radius;
            Vector2 p1 = center + Vector2(std::cos(a1), std::sin(a1)) * radius;
            linesObj->addLine(toWorld(p0), toWorld(p1), color);
        }
    };

    const Vector2 bottom = feet + up * radius;
    const Vector2 top = feet + up * std::max(height - radius, radius);
    linesObj->addLine(toWorld(bottom + right * radius), toWorld(top + right * radius), color);
    linesObj->addLine(toWorld(bottom - right * radius), toWorld(top - right * radius), color);

    const float upAngle = std::atan2(up.y, up.x);
    addArc(top, upAngle - 0.5f * M_PI, upAngle + 0.5f * M_PI, 12);
    addArc(bottom, upAngle + 0.5f * M_PI, upAngle + 1.5f * M_PI, 12);

    // the feet, its origin
    linesObj->addLine(toWorld(feet - right * (radius * 0.6f)), toWorld(feet + right * (radius * 0.6f)), color);
    linesObj->addLine(toWorld(feet), toWorld(feet + up * (radius * 0.5f)), color);
}

void editor::SceneRender2D::createOrUpdateBodyLines(Entity entity, const Transform& transform, const Body2DComponent& body, bool visible, bool highlighted){
    Lines* bodyLinesObj = bodyLines[entity];

    bodyLinesObj->clearLines();
    bodyLinesObj->setVisible(transform.visibleInHierarchy && visible);

    if (!transform.visibleInHierarchy || !visible || body.numShapes == 0){
        return;
    }

    float alpha = highlighted ? 1.0f : 0.35f;
    const Vector4 solidColor(0.2f, 0.95f, 0.95f, alpha);
    const Vector4 sensorColor(0.95f, 0.75f, 0.2f, alpha);
    Vector4 bodyColor = solidColor;
    // must match how PhysicsSystem sizes the Box2D shape, parent scale included
    const Vector2 entityScale(transform.worldScale.x, transform.worldScale.y);
    const Vector2 absScale(std::fabs(entityScale.x), std::fabs(entityScale.y));
    const float radiusScale = std::max(absScale.x, absScale.y);
    const Matrix4 bodyMatrix = Matrix4::translateMatrix(transform.worldPosition) * transform.worldRotation.getRotationMatrix();

    auto scaledPoint = [&](const Vector2& point){
        return point * entityScale;
    };

    auto scaledRadius = [&](float radius){
        return radius * radiusScale;
    };

    auto toWorld = [&](const Vector2& point){
        return bodyMatrix * Vector3(point.x, point.y, 0.0f);
    };

    auto addCircle = [&](const Vector2& center, float radius, int segments){
        if (radius <= 0.0f){
            return;
        }

        for (int i = 0; i < segments; i++){
            float a0 = (2.0f * M_PI * i) / segments;
            float a1 = (2.0f * M_PI * (i + 1)) / segments;

            Vector2 p0 = center + Vector2(std::cos(a0), std::sin(a0)) * radius;
            Vector2 p1 = center + Vector2(std::cos(a1), std::sin(a1)) * radius;

            bodyLinesObj->addLine(toWorld(p0), toWorld(p1), bodyColor);
        }
    };

    auto addArc = [&](const Vector2& center, float radius, float startAngle, float endAngle, int segments){
        if (radius <= 0.0f){
            return;
        }

        for (int i = 0; i < segments; i++){
            float t0 = (float)i / (float)segments;
            float t1 = (float)(i + 1) / (float)segments;
            float a0 = startAngle + (endAngle - startAngle) * t0;
            float a1 = startAngle + (endAngle - startAngle) * t1;

            Vector2 p0 = center + Vector2(std::cos(a0), std::sin(a0)) * radius;
            Vector2 p1 = center + Vector2(std::cos(a1), std::sin(a1)) * radius;

            bodyLinesObj->addLine(toWorld(p0), toWorld(p1), bodyColor);
        }
    };

    auto addRoundedRect = [&](const Vector2& a, const Vector2& b, float radius){
        Vector2 minPt(std::min(a.x, b.x), std::min(a.y, b.y));
        Vector2 maxPt(std::max(a.x, b.x), std::max(a.y, b.y));

        const float width = maxPt.x - minPt.x;
        const float height = maxPt.y - minPt.y;
        if (width <= 0.0f || height <= 0.0f){
            return;
        }

        const float clampedRadius = std::max(0.0f, std::min(radius, std::min(width, height) * 0.5f));
        if (clampedRadius <= 0.0f){
            Vector2 p0(minPt.x, minPt.y);
            Vector2 p1(maxPt.x, minPt.y);
            Vector2 p2(maxPt.x, maxPt.y);
            Vector2 p3(minPt.x, maxPt.y);

            bodyLinesObj->addLine(toWorld(p0), toWorld(p1), bodyColor);
            bodyLinesObj->addLine(toWorld(p1), toWorld(p2), bodyColor);
            bodyLinesObj->addLine(toWorld(p2), toWorld(p3), bodyColor);
            bodyLinesObj->addLine(toWorld(p3), toWorld(p0), bodyColor);
            return;
        }

        const float x0 = minPt.x;
        const float y0 = minPt.y;
        const float x1 = maxPt.x;
        const float y1 = maxPt.y;
        const float r = clampedRadius;

        bodyLinesObj->addLine(toWorld(Vector2(x0 + r, y0)), toWorld(Vector2(x1 - r, y0)), bodyColor);
        bodyLinesObj->addLine(toWorld(Vector2(x1, y0 + r)), toWorld(Vector2(x1, y1 - r)), bodyColor);
        bodyLinesObj->addLine(toWorld(Vector2(x1 - r, y1)), toWorld(Vector2(x0 + r, y1)), bodyColor);
        bodyLinesObj->addLine(toWorld(Vector2(x0, y1 - r)), toWorld(Vector2(x0, y0 + r)), bodyColor);

        addArc(Vector2(x0 + r, y0 + r), r, M_PI, 1.5f * M_PI, 8);
        addArc(Vector2(x1 - r, y0 + r), r, 1.5f * M_PI, 2.0f * M_PI, 8);
        addArc(Vector2(x1 - r, y1 - r), r, 0.0f, 0.5f * M_PI, 8);
        addArc(Vector2(x0 + r, y1 - r), r, 0.5f * M_PI, M_PI, 8);
    };

    for (size_t i = 0; i < body.numShapes; i++){
        const Shape2D& shape = body.shapes[i];
        bodyColor = shape.sensor ? sensorColor : solidColor;

        auto addPolygonEdges = [&](){
            for (size_t j = 0; j < shape.numVertices; j++){
                Vector2 p0 = scaledPoint(shape.vertices[j]);
                Vector2 p1 = scaledPoint(shape.vertices[(j + 1) % shape.numVertices]);
                bodyLinesObj->addLine(toWorld(p0), toWorld(p1), bodyColor);
            }
        };

        if (shape.type == Shape2DType::POLYGON && shape.source == Shape2DSource::ENTITY_TILEMAP){
            if (TilemapComponent* tilemap = scene->findComponent<TilemapComponent>(entity)){
                for (const Rect& rect : PhysicsSystem::getTilemapCollisionRects(*tilemap)){
                    addRoundedRect(scaledPoint(Vector2(rect.getX(), rect.getY())),
                                   scaledPoint(Vector2(rect.getX() + rect.getWidth(), rect.getY() + rect.getHeight())), 0.0f);
                }
            }
        }else if (shape.type == Shape2DType::POLYGON){
            if (shape.numVertices >= 3){
                if (shape.radius > 0.0f && shape.numVertices == 4){
                    Vector2 minPt = scaledPoint(shape.vertices[0]);
                    Vector2 maxPt = minPt;
                    for (size_t j = 1; j < shape.numVertices; j++){
                        Vector2 p = scaledPoint(shape.vertices[j]);
                        minPt.x = std::min(minPt.x, p.x);
                        minPt.y = std::min(minPt.y, p.y);
                        maxPt.x = std::max(maxPt.x, p.x);
                        maxPt.y = std::max(maxPt.y, p.y);
                    }
                    addRoundedRect(minPt, maxPt, scaledRadius(shape.radius));
                }else{
                    addPolygonEdges();
                }
            }else{
                Vector2 pointA = scaledPoint(shape.pointA);
                Vector2 pointB = scaledPoint(shape.pointB);
                Vector2 minPt(std::min(pointA.x, pointB.x), std::min(pointA.y, pointB.y));
                Vector2 maxPt(std::max(pointA.x, pointB.x), std::max(pointA.y, pointB.y));

                Vector2 p0(minPt.x, minPt.y);
                Vector2 p1(maxPt.x, minPt.y);
                Vector2 p2(maxPt.x, maxPt.y);
                Vector2 p3(minPt.x, maxPt.y);

                bodyLinesObj->addLine(toWorld(p0), toWorld(p1), bodyColor);
                bodyLinesObj->addLine(toWorld(p1), toWorld(p2), bodyColor);
                bodyLinesObj->addLine(toWorld(p2), toWorld(p3), bodyColor);
                bodyLinesObj->addLine(toWorld(p3), toWorld(p0), bodyColor);
            }
        }else if (shape.type == Shape2DType::CIRCLE){
            addCircle(scaledPoint(shape.pointA), scaledRadius(shape.radius), 24);
        }else if (shape.type == Shape2DType::CAPSULE){
            Vector2 pointA = scaledPoint(shape.pointA);
            Vector2 pointB = scaledPoint(shape.pointB);
            float radius = scaledRadius(shape.radius);

            if (radius <= 0.0f){
                continue;
            }

            Vector2 axis = pointB - pointA;
            if (axis.length() <= 0.0f){
                addCircle(pointA, radius, 24);
                continue;
            }

            axis.normalize();
            Vector2 perp(-axis.y, axis.x);

            Vector2 sideA1 = pointA + perp * radius;
            Vector2 sideB1 = pointB + perp * radius;
            Vector2 sideA2 = pointA - perp * radius;
            Vector2 sideB2 = pointB - perp * radius;

            bodyLinesObj->addLine(toWorld(sideA1), toWorld(sideB1), bodyColor);
            bodyLinesObj->addLine(toWorld(sideA2), toWorld(sideB2), bodyColor);

            float baseAngle = std::atan2(axis.y, axis.x);
            addArc(pointA, radius, baseAngle + 0.5f * M_PI, baseAngle + 1.5f * M_PI, 12);
            addArc(pointB, radius, baseAngle - 0.5f * M_PI, baseAngle + 0.5f * M_PI, 12);
        }else if (shape.type == Shape2DType::SEGMENT){
            bodyLinesObj->addLine(toWorld(scaledPoint(shape.pointA)), toWorld(scaledPoint(shape.pointB)), bodyColor);
        }else if (shape.type == Shape2DType::CHAIN){
            if (shape.numVertices >= 2){
                for (size_t j = 0; j < shape.numVertices - 1; j++){
                    bodyLinesObj->addLine(toWorld(scaledPoint(shape.vertices[j])), toWorld(scaledPoint(shape.vertices[j + 1])), bodyColor);
                }

                if (shape.loop){
                    bodyLinesObj->addLine(toWorld(scaledPoint(shape.vertices[shape.numVertices - 1])), toWorld(scaledPoint(shape.vertices[0])), bodyColor);
                }
            }

            // ticks on the colliding side (right of each edge), open chains skip the end edges
            if (shape.numVertices >= 4){
                size_t n = shape.numVertices;
                size_t first = shape.loop ? 0 : 1;
                size_t end = shape.loop ? n : n - 2;
                // mirrored chains are reversed in PhysicsSystem, keeping the side
                float side = (entityScale.x * entityScale.y < 0.0f) ? -1.0f : 1.0f;

                for (size_t j = first; j < end; j++){
                    Vector2 p0 = scaledPoint(shape.vertices[j]);
                    Vector2 p1 = scaledPoint(shape.vertices[(j + 1) % n]);
                    Vector2 dir = p1 - p0;
                    float length = dir.normalizeL();
                    if (length > 0.0f){
                        Vector2 mid = p0.midPoint(p1);
                        Vector2 normal(dir.y * side, -dir.x * side);
                        bodyLinesObj->addLine(toWorld(mid), toWorld(mid + normal * std::min(overlayPx(8.0f) * zoom, length * 0.5f)), bodyColor);
                    }
                }
            }
        }
    }

    // vertex handles; the sub-selected one is drawn bigger and in the selection color
    if (highlighted){
        const Vector4 handleColor(1.0f, 1.0f, 1.0f, alpha);
        const Vector4 selectedHandleColor(1.0f, 0.6f, 0.0f, 1.0f);
        bool hasPointSelection = (getSelectedBody2DPointEntity() == entity);

        for (size_t i = 0; i < body.numShapes; i++){
            for (size_t j = 0; j < body.shapes[i].numVertices; j++){
                Vector3 worldPoint;
                if (!getBody2DPointWorld(entity, (int)i, (int)j, worldPoint)) break;

                bool pointSelected = hasPointSelection && (int)i == getSelectedBody2DPointShape() && (int)j == getSelectedBody2DPointIndex();
                addPointHandle(bodyLinesObj, worldPoint,
                               overlayPx(pointSelected ? 6.0f : 4.0f) * zoom,
                               pointSelected ? selectedHandleColor : handleColor);
            }
        }
    }
}

void editor::SceneRender2D::createOrUpdateJointLines(Entity entity, const Joint2DComponent& joint, bool visible, bool highlighted){
    Lines* jointLinesObj = jointLines[entity];

    jointLinesObj->clearLines();
    jointLinesObj->setVisible(visible);

    if (!visible){
        return;
    }

    auto getBodyWorldPosition = [&](Entity bodyEntity){
        if (bodyEntity != NULL_ENTITY){
            Transform* transform = scene->findComponent<Transform>(bodyEntity);
            if (transform){
                return transform->worldPosition;
            }
        }

        return Vector3::ZERO;
    };

    auto toWorldPoint = [](const Vector2& point){
        return Vector3(point.x, point.y, 0.0f);
    };

    float alpha = highlighted ? 1.0f : 0.35f;

    const Vector4 jointColor(0.95f, 0.75f, 0.2f, alpha);
    const Vector4 helperColor(0.85f, 0.85f, 0.85f, 0.8f * alpha);
    const Vector4 axisColor(0.2f, 0.9f, 1.0f, alpha);
    const Vector4 limitColor(1.0f, 0.35f, 0.35f, alpha);

    Vector3 anchorA = getBodyWorldPosition(joint.bodyA);
    Vector3 anchorB = getBodyWorldPosition(joint.bodyB);

    switch (joint.type){
        case Joint2DType::DISTANCE:
            if (!joint.autoAnchors){
                anchorA = toWorldPoint(joint.anchorA);
                anchorB = toWorldPoint(joint.anchorB);
            }
            break;
        case Joint2DType::REVOLUTE:
        case Joint2DType::PRISMATIC:
        case Joint2DType::WHEEL:
        case Joint2DType::WELD:
            anchorA = anchorB = toWorldPoint(joint.anchorA);
            break;
        case Joint2DType::MOUSE:
            anchorB = toWorldPoint(joint.target);
            break;
        case Joint2DType::MOTOR:
            break;
    }

    jointLinesObj->addLine(anchorA, anchorB, jointColor);

    const float sz = overlayScale * zoom;
    float markSize = 8.0f * sz;

    jointLinesObj->addLine(anchorA + Vector3(-markSize, 0.0f, 0.0f), anchorA + Vector3(markSize, 0.0f, 0.0f), helperColor);
    jointLinesObj->addLine(anchorA + Vector3(0.0f, -markSize, 0.0f), anchorA + Vector3(0.0f, markSize, 0.0f), helperColor);

    jointLinesObj->addLine(anchorB + Vector3(-markSize, 0.0f, 0.0f), anchorB + Vector3(markSize, 0.0f, 0.0f), helperColor);
    jointLinesObj->addLine(anchorB + Vector3(0.0f, -markSize, 0.0f), anchorB + Vector3(0.0f, markSize, 0.0f), helperColor);

    switch (joint.type){
        case Joint2DType::DISTANCE:{
            // Connection line + anchor crosses already drawn above
            break;
        }
        case Joint2DType::REVOLUTE:{
            LineDrawUtils::addCircle2D(jointLinesObj, anchorA, 10.0f * sz, helperColor, 18);
            if ((anchorB - anchorA).length() > 0.001f){
                LineDrawUtils::addCircle2D(jointLinesObj, anchorB, 8.0f * sz, helperColor, 16);
            }
            break;
        }
        case Joint2DType::WHEEL:{
            LineDrawUtils::addCircle2D(jointLinesObj, anchorA, 10.0f * sz, helperColor, 18);
            if ((anchorB - anchorA).length() > 0.001f){
                LineDrawUtils::addCircle2D(jointLinesObj, anchorB, 8.0f * sz, helperColor, 16);
            }
            break;
        }
        case Joint2DType::WELD:{
            // Diamond shape to indicate rigid lock
            float d = 10.0f * sz;
            jointLinesObj->addLine(anchorA + Vector3(0, d, 0), anchorA + Vector3(d, 0, 0), limitColor);
            jointLinesObj->addLine(anchorA + Vector3(d, 0, 0), anchorA + Vector3(0, -d, 0), limitColor);
            jointLinesObj->addLine(anchorA + Vector3(0, -d, 0), anchorA + Vector3(-d, 0, 0), limitColor);
            jointLinesObj->addLine(anchorA + Vector3(-d, 0, 0), anchorA + Vector3(0, d, 0), limitColor);
            if ((anchorB - anchorA).length() > 0.001f){
                float d2 = 8.0f * sz;
                jointLinesObj->addLine(anchorB + Vector3(0, d2, 0), anchorB + Vector3(d2, 0, 0), limitColor);
                jointLinesObj->addLine(anchorB + Vector3(d2, 0, 0), anchorB + Vector3(0, -d2, 0), limitColor);
                jointLinesObj->addLine(anchorB + Vector3(0, -d2, 0), anchorB + Vector3(-d2, 0, 0), limitColor);
                jointLinesObj->addLine(anchorB + Vector3(-d2, 0, 0), anchorB + Vector3(0, d2, 0), limitColor);
            }
            break;
        }
        case Joint2DType::MOTOR:{
            // Arrow arc to indicate driven rotation
            float radius = 10.0f * sz;
            float startAngle = 0.0f;
            float endAngle = 1.5f * M_PI;
            LineDrawUtils::addArc2D(jointLinesObj, anchorA, radius, startAngle, endAngle, axisColor, 14);
            // Arrowhead at end of arc
            float tipX = anchorA.x + std::cos(endAngle) * radius;
            float tipY = anchorA.y + std::sin(endAngle) * radius;
            Vector3 tip(tipX, tipY, anchorA.z);
            float arrowSize = 4.0f * sz;
            Vector3 dir(std::cos(endAngle + M_PI * 0.5f), std::sin(endAngle + M_PI * 0.5f), 0.0f);
            Vector3 perp(-dir.y, dir.x, 0.0f);
            jointLinesObj->addLine(tip, tip - dir * arrowSize + perp * arrowSize * 0.5f, axisColor);
            jointLinesObj->addLine(tip, tip - dir * arrowSize - perp * arrowSize * 0.5f, axisColor);
            break;
        }
        case Joint2DType::PRISMATIC:{
            Vector2 axis2 = joint.axis;
            if (axis2.length() <= 0.0001f){
                axis2 = Vector2(1.0f, 0.0f);
            }else{
                axis2.normalize();
            }

            Vector3 axis3(axis2.x, axis2.y, 0.0f);
            Vector3 railPerp(-axis3.y, axis3.x, 0.0f);

            float halfRail = 40.0f * sz;
            float railOffset = 5.0f * sz;

            Vector3 railStart = anchorA - axis3 * halfRail;
            Vector3 railEnd = anchorA + axis3 * halfRail;

            jointLinesObj->addLine(railStart + railPerp * railOffset, railEnd + railPerp * railOffset, axisColor);
            jointLinesObj->addLine(railStart - railPerp * railOffset, railEnd - railPerp * railOffset, axisColor);

            float endCap = 6.0f * sz;
            jointLinesObj->addLine(railStart - railPerp * endCap, railStart + railPerp * endCap, limitColor);
            jointLinesObj->addLine(railEnd - railPerp * endCap, railEnd + railPerp * endCap, limitColor);

            float t = (anchorB - anchorA).x * axis3.x + (anchorB - anchorA).y * axis3.y;
            t = std::max(-halfRail, std::min(halfRail, t));
            Vector3 sliderCenter = anchorA + axis3 * t;
            LineDrawUtils::addCircle2D(jointLinesObj, sliderCenter, 7.0f * sz, jointColor, 14);
            break;
        }
        case Joint2DType::MOUSE:{
            Vector3 target(joint.target.x, joint.target.y, 0.0f);
            LineDrawUtils::addCircle2D(jointLinesObj, target, 8.0f * sz, Vector4(1.0f, 0.4f, 0.4f, alpha), 16);
            jointLinesObj->addLine(target + Vector3(-markSize, 0.0f, 0.0f), target + Vector3(markSize, 0.0f, 0.0f), limitColor);
            jointLinesObj->addLine(target + Vector3(0.0f, -markSize, 0.0f), target + Vector3(0.0f, markSize, 0.0f), limitColor);
            break;
        }
    }

    // Only draw generic axis for types that don't already visualize it
    if (joint.axis.length() > 0.0001f && joint.type != Joint2DType::PRISMATIC){
        Vector2 axis = joint.axis;
        axis.normalize();

        Vector3 center = (anchorA + anchorB) * 0.5f;
        Vector3 axisEnd = center + Vector3(axis.x, axis.y, 0.0f) * (20.0f * sz);
        jointLinesObj->addLine(center, axisEnd, axisColor);
    }

}

void editor::SceneRender2D::createLines(unsigned int width, unsigned int height){
    lines->clearLines();

    lines->addLine(Vector3(0, -1000000, 0), Vector3(0, 1000000, 0), Vector4(0.2, 0.8, 0.4, 1.0));
    lines->addLine(Vector3(-1000000, 0, 0), Vector3(1000000, 0, 0), Vector4(0.8, 0.2, 0.4, 1.0));

    lines->addLine(Vector3(0, height, 0), Vector3(width, height, 0), Vector4(0.8, 0.8, 0.8, 1.0));
    lines->addLine(Vector3(width, height, 0), Vector3(width, 0, 0), Vector4(0.8, 0.8, 0.8, 1.0));
}

void editor::SceneRender2D::updateGridLines(){
    gridLines->clearLines();

    if (!displaySettings.showGrid2D || displaySettings.gridSpacing2D <= 0.0f){
        gridLines->setVisible(false);
        return;
    }

    gridLines->setVisible(true);

    float spacing = displaySettings.gridSpacing2D;

    Vector3 camPos = camera->getWorldPosition();

    float left = camera->getLeftClip() + camPos.x;
    float right = camera->getRightClip() + camPos.x;
    float bottom = camera->getBottomClip() + camPos.y;
    float top = camera->getTopClip() + camPos.y;

    // Add margin to avoid popping at edges
    float margin = spacing * 2.0f;
    left -= margin;
    right += margin;
    bottom -= margin;
    top += margin;

    Vector4 gridColor(0.5f, 0.5f, 0.5f, 0.3f);
    Vector4 gridColorMajor(0.5f, 0.5f, 0.5f, 0.6f);
    int majorEvery = 5;

    // Vertical lines
    float startX = std::floor(left / spacing) * spacing;
    for (float x = startX; x <= right; x += spacing){
        int ix = (int)std::round(x / spacing);
        Vector4 color = (ix % majorEvery == 0) ? gridColorMajor : gridColor;
        gridLines->addLine(Vector3(x, bottom, 0), Vector3(x, top, 0), color);
    }

    // Horizontal lines
    float startY = std::floor(bottom / spacing) * spacing;
    for (float y = startY; y <= top; y += spacing){
        int iy = (int)std::round(y / spacing);
        Vector4 color = (iy % majorEvery == 0) ? gridColorMajor : gridColor;
        gridLines->addLine(Vector3(left, y, 0), Vector3(right, y, 0), color);
    }
}

void editor::SceneRender2D::hideAllGizmos(){
    SceneRender::hideAllGizmos();

    lines->setVisible(false);
    gridLines->setVisible(false);
    tileLines->setVisible(false);
    boneLines->setVisible(false);
    for (auto& pair : containerLines) {
        pair.second->setVisible(false);
    }
    for (auto& pair : bodyLines) {
        pair.second->setVisible(false);
    }
    for (auto& pair : jointLines) {
        pair.second->setVisible(false);
    }
    for (auto& pair : light2DLines) {
        pair.second->setVisible(false);
    }
    for (auto& pair : occluder2DLines) {
        pair.second->setVisible(false);
    }
    for (auto& pair : linePointLines) {
        pair.second->setVisible(false);
    }
    for (auto& pair : polygonPointLines) {
        pair.second->setVisible(false);
    }
    for (auto& pair : trackLines) {
        pair.second->setVisible(false);
    }
    for (auto& pair : cameraObjects) {
        pair.second.icon->setVisible(false);
        pair.second.lines->setVisible(false);
    }
    for (auto& pair : soundObjects) {
        pair.second.icon->setVisible(false);
    }
    for (auto& pair : light2DObjects) {
        pair.second.icon->setVisible(false);
    }
}

void editor::SceneRender2D::activate(){
    SceneRender::activate();
}

void editor::SceneRender2D::applyZoomProjection(){
    Entity cameraEntity = camera->getEntity();
    CameraComponent& cameracomp = scene->getComponent<CameraComponent>(cameraEntity);
    Transform& cameratransform = scene->getComponent<Transform>(cameraEntity);

    float newWidth = viewportWidth * zoom;
    float newHeight = viewportHeight * zoom;

    if (cameracomp.leftClip != 0.0f || cameracomp.bottomClip != 0.0f || cameracomp.rightClip != newWidth || cameracomp.topClip != newHeight){
        cameracomp.leftClip = 0.0f;
        cameracomp.bottomClip = 0.0f;
        cameracomp.rightClip = newWidth;
        cameracomp.topClip = newHeight;
        cameracomp.needUpdate = true;
    }

    cameracomp.autoResize = false;

    toolslayer.updateCamera(cameracomp, cameratransform);
}

void editor::SceneRender2D::setCanvasFrameSize(unsigned int width, unsigned int height){
    createLines(width, height);
}

void editor::SceneRender2D::updateSize(int width, int height){
    SceneRender::updateSize(width, height);

    viewportWidth = width;
    viewportHeight = height;
    applyZoomProjection();
}

void editor::SceneRender2D::updateSelLines(Lines* lines, const std::vector<OBB>& obbs){
    Vector4 color = Vector4(1.0, 0.6, 0.0, 1.0);

    if (lines->getNumLines() != obbs.size() * 4){
        lines->clearLines();
        for (const OBB& obb : obbs){
            lines->addLine(obb.getCorner(OBB::NEAR_LEFT_BOTTOM), obb.getCorner(OBB::NEAR_LEFT_TOP), color);
            lines->addLine(obb.getCorner(OBB::NEAR_LEFT_TOP), obb.getCorner(OBB::NEAR_RIGHT_TOP), color);
            lines->addLine(obb.getCorner(OBB::NEAR_RIGHT_TOP), obb.getCorner(OBB::NEAR_RIGHT_BOTTOM), color);
            lines->addLine(obb.getCorner(OBB::NEAR_RIGHT_BOTTOM), obb.getCorner(OBB::NEAR_LEFT_BOTTOM), color);
        }
    }else{
        int i = 0;
        for (const OBB& obb : obbs){
            lines->updateLine(i * 4 + 0, obb.getCorner(OBB::NEAR_LEFT_BOTTOM), obb.getCorner(OBB::NEAR_LEFT_TOP));
            lines->updateLine(i * 4 + 1, obb.getCorner(OBB::NEAR_LEFT_TOP), obb.getCorner(OBB::NEAR_RIGHT_TOP));
            lines->updateLine(i * 4 + 2, obb.getCorner(OBB::NEAR_RIGHT_TOP), obb.getCorner(OBB::NEAR_RIGHT_BOTTOM));
            lines->updateLine(i * 4 + 3, obb.getCorner(OBB::NEAR_RIGHT_BOTTOM), obb.getCorner(OBB::NEAR_LEFT_BOTTOM));
            i++;
        }
    }
}

void editor::SceneRender2D::update(std::vector<Entity> selEntities, std::vector<Entity> entities, Entity mainCamera, const SceneDisplaySettings& settings){
    SceneRender::update(selEntities, entities, mainCamera, settings);

    if (isPlayView() || isPreviewCameraActive()){
        return;
    }

    lines->setVisible(displaySettings.showOrigin);

    updateGridLines();

    std::set<Entity> selectedEntities(selEntities.begin(), selEntities.end());

    // a release lost with the window focus ends the stroke too
    if (weightStroke && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        endWeightStroke();
    }
    // painting stops with the selection, the skin's bones or the play
    Skin2DComponent* paintedSkin = weightPaintEntity != NULL_ENTITY ? scene->findComponent<Skin2DComponent>(weightPaintEntity) : nullptr;
    if (weightPaintEntity != NULL_ENTITY && (isPlaying || !selectedEntities.count(weightPaintEntity) || !paintedSkin || paintedSkin->bones.empty())) {
        endWeightStroke();
        weightPaintEntity = NULL_ENTITY;
    }
    if (isWeightPainting()) {
        toolslayer.setGizmoVisible(false);
    }
    updateBoneLines(entities, selectedEntities, settings);

    auto isDescendantSelected = [&](Entity ancestor) -> bool {
        for (Entity sel : selectedEntities) {
            if (sel == ancestor || scene->isParentOf(ancestor, sel)) return true;
        }
        return false;
    };

    std::set<Entity> currentContainers;
    std::set<Entity> currentBodies;
    std::set<Entity> currentCharacters;
    std::set<Entity> currentJoints;
    std::set<Entity> currentLights2D;
    std::set<Entity> currentOccluders2D;
    std::set<Entity> currentLinePoints;
    std::set<Entity> currentPolygonPoints;
    std::set<Entity> currentTrackLines;
    std::set<Entity> currentCameras;
    std::set<Entity> currentSounds;
    // each block creates its lines first, a new lines entity can move the components
    for (Entity& entity: entities){
        Signature signature = scene->getSignature(entity);
        if (signature.test(scene->getComponentId<UIContainerComponent>()) && 
            signature.test(scene->getComponentId<Transform>()) && 
            signature.test(scene->getComponentId<UILayoutComponent>())){

            currentContainers.insert(entity);

            if (containerLines.find(entity) == containerLines.end()){
                ScopedDefaultEntityPool sys(*scene, EntityPool::System);
                containerLines[entity] = new Lines(scene);
                containerLines[entity]->setLayers(EDITOR_LAYER);
            }

            Lines* containerLinesObj = containerLines[entity];
            containerLinesObj->clearLines();

            Transform& transform = scene->getComponent<Transform>(entity);
            UILayoutComponent& layout = scene->getComponent<UILayoutComponent>(entity);
            UIContainerComponent& container = scene->getComponent<UIContainerComponent>(entity);

            if (transform.visibleInHierarchy && !displaySettings.hideContainerGuides){
                containerLinesObj->setVisible(true);

                Vector4 borderColor(0.55f, 0.35f, 0.85f, 1.0f); // Purple color for container
                Vector4 divColor(0.55f, 0.35f, 0.85f, 0.5f); // Semi-transparent purple for divisions

                Matrix4 modelMatrix = transform.modelMatrix;

                // Container borders
                Vector3 p1 = modelMatrix * Vector3(0, 0, 0);
                Vector3 p2 = modelMatrix * Vector3(layout.width, 0, 0);
                Vector3 p3 = modelMatrix * Vector3(layout.width, layout.height, 0);
                Vector3 p4 = modelMatrix * Vector3(0, layout.height, 0);

                containerLinesObj->addLine(p1, p2, borderColor);
                containerLinesObj->addLine(p2, p3, borderColor);
                containerLinesObj->addLine(p3, p4, borderColor);
                containerLinesObj->addLine(p4, p1, borderColor);

                // Divisions
                for (int b = 0; b < container.numBoxes; b++){
                    if (container.boxes[b].layout != NULL_ENTITY){
                        Rect rect = container.boxes[b].rect;

                        Vector3 bp1 = modelMatrix * Vector3(rect.getX(), rect.getY(), 0);
                        Vector3 bp2 = modelMatrix * Vector3(rect.getX() + rect.getWidth(), rect.getY(), 0);
                        Vector3 bp3 = modelMatrix * Vector3(rect.getX() + rect.getWidth(), rect.getY() + rect.getHeight(), 0);
                        Vector3 bp4 = modelMatrix * Vector3(rect.getX(), rect.getY() + rect.getHeight(), 0);

                        containerLinesObj->addLine(bp1, bp2, divColor);
                        containerLinesObj->addLine(bp2, bp3, divColor);
                        containerLinesObj->addLine(bp3, bp4, divColor);
                        containerLinesObj->addLine(bp4, bp1, divColor);
                    }
                }
            }else{
                containerLinesObj->setVisible(false);
            }
        }

        if (signature.test(scene->getComponentId<Body2DComponent>()) && signature.test(scene->getComponentId<Transform>())){
            currentBodies.insert(entity);
            instanciateBodyLines(entity);
            Body2DComponent& body = scene->getComponent<Body2DComponent>(entity);
            Transform& transform = scene->getComponent<Transform>(entity);

            bool highlighted = isDescendantSelected(entity);
            bool isVisible = displaySettings.showAllBodies || highlighted;

            createOrUpdateBodyLines(entity, transform, body, isVisible, highlighted);
        }

        if (signature.test(scene->getComponentId<Character2DComponent>()) && signature.test(scene->getComponentId<Transform>())){
            currentCharacters.insert(entity);
            instanciateCharacterLines(entity);
            Character2DComponent& character = scene->getComponent<Character2DComponent>(entity);
            Transform& transform = scene->getComponent<Transform>(entity);

            bool highlighted = isDescendantSelected(entity);
            bool isVisible = displaySettings.showAllBodies || highlighted;

            createOrUpdateCharacterLines(entity, transform, character, isVisible, highlighted);
        }

        if (signature.test(scene->getComponentId<Light2DComponent>()) && signature.test(scene->getComponentId<Transform>())){
            currentLights2D.insert(entity);
            instanciateLight2DLines(entity);
            Light2DComponent& light2d = scene->getComponent<Light2DComponent>(entity);
            Transform& transform = scene->getComponent<Transform>(entity);

            bool highlighted = isDescendantSelected(entity);

            createOrUpdateLight2DLines(entity, transform, light2d, highlighted, highlighted);

            bool newLight = false;
            if (light2DObjects.find(entity) == light2DObjects.end()){
                ScopedDefaultEntityPool sys(*toolslayer.getScene(), EntityPool::System);
                light2DObjects[entity].icon = new Sprite(toolslayer.getScene());
                newLight = true;
            }

            Light2DObjects& lo = light2DObjects[entity];
            if (newLight){
                setupLight2DIcon(lo);
            }

            lo.icon->setPosition(transform.worldPosition);
            lo.icon->setScale(billboardScreenScale(transform.worldPosition, 0.25f));
            lo.icon->setVisible(transform.visibleInHierarchy);
        }

        if (signature.test(scene->getComponentId<Occluder2DComponent>()) && signature.test(scene->getComponentId<Transform>())){
            currentOccluders2D.insert(entity);
            instanciateOccluder2DLines(entity);
            Occluder2DComponent& occluder2d = scene->getComponent<Occluder2DComponent>(entity);
            Transform& transform = scene->getComponent<Transform>(entity);

            bool highlighted = isDescendantSelected(entity);

            createOrUpdateOccluder2DLines(entity, transform, occluder2d, highlighted, highlighted);
        }

        if (signature.test(scene->getComponentId<LinesComponent>()) && signature.test(scene->getComponentId<Transform>())){
            currentLinePoints.insert(entity);
            instanciateLinePointLines(entity);
            LinesComponent& linesComp = scene->getComponent<LinesComponent>(entity);
            Transform& transform = scene->getComponent<Transform>(entity);

            bool highlighted = isDescendantSelected(entity);

            createOrUpdateLinePointLines(entity, transform, linesComp, highlighted);
        }

        if (signature.test(scene->getComponentId<PolygonComponent>()) && signature.test(scene->getComponentId<Transform>())){
            currentPolygonPoints.insert(entity);
            instanciatePolygonPointLines(entity);
            PolygonComponent& polygon = scene->getComponent<PolygonComponent>(entity);
            Transform& transform = scene->getComponent<Transform>(entity);

            bool highlighted = isDescendantSelected(entity);

            createOrUpdatePolygonPointLines(entity, transform, polygon.points, false, highlighted);
        }else if (signature.test(scene->getComponentId<MeshPolygonComponent>()) && signature.test(scene->getComponentId<Transform>())){
            currentPolygonPoints.insert(entity);
            instanciatePolygonPointLines(entity);
            MeshPolygonComponent& polygon = scene->getComponent<MeshPolygonComponent>(entity);
            Transform& transform = scene->getComponent<Transform>(entity);

            // the weight dots take their place while painting
            bool highlighted = isDescendantSelected(entity) && entity != weightPaintEntity;

            createOrUpdatePolygonPointLines(entity, transform, polygon.points, true, highlighted);
        }

        // only a selected track has a path, clips import one track a bone
        if (signature.test(scene->getComponentId<TranslateTracksComponent>()) && selectedEntities.find(entity) != selectedEntities.end()){
            currentTrackLines.insert(entity);
            instanciateTrackLines(entity);
            createOrUpdateTrackLines(entity, scene->getComponent<TranslateTracksComponent>(entity));
        }

        if (signature.test(scene->getComponentId<Joint2DComponent>())){
            Joint2DComponent& joint = scene->getComponent<Joint2DComponent>(entity);

            currentJoints.insert(entity);
            instanciateJointLines(entity);

            bool isSelectedJoint = selectedEntities.find(entity) != selectedEntities.end();
            bool isBodyASelected = joint.bodyA != NULL_ENTITY && isDescendantSelected(joint.bodyA);
            bool isBodyBSelected = joint.bodyB != NULL_ENTITY && isDescendantSelected(joint.bodyB);
            bool highlighted = isSelectedJoint || isBodyASelected || isBodyBSelected;
            bool isVisible = displaySettings.showAllJoints || highlighted;

            createOrUpdateJointLines(entity, joint, isVisible, highlighted);
        }

        if (signature.test(scene->getComponentId<CameraComponent>()) && signature.test(scene->getComponentId<Transform>())){
            if (entity != camera->getEntity()){
                Transform& transform = scene->getComponent<Transform>(entity);
                CameraComponent& cameraComp = scene->getComponent<CameraComponent>(entity);

                currentCameras.insert(entity);

                bool newCamera = false;
                if (cameraObjects.find(entity) == cameraObjects.end()){
                    ScopedDefaultEntityPool sys(*toolslayer.getScene(), EntityPool::System);
                    cameraObjects[entity].icon = new Sprite(toolslayer.getScene());
                    cameraObjects[entity].lines = new Lines(toolslayer.getScene());
                    newCamera = true;
                }

                CameraObjects& co = cameraObjects[entity];

                if (newCamera){
                    setupCameraIcon(co);
                }

                // Update icon position and scale
                co.icon->setPosition(transform.worldPosition);
                co.icon->setScale(billboardScreenScale(transform.worldPosition, 0.25f));

                // Update frustum lines
                co.lines->setPosition(transform.worldPosition);

                Quaternion rotation;
                rotation.fromRotationMatrix(cameraComp.viewMatrix.inverse());
                co.lines->setRotation(rotation);

                if (transform.visibleInHierarchy && !displaySettings.hideCameraView){
                    co.icon->setVisible(true);
                    co.lines->setVisible(true);

                    bool isMainCam = (mainCamera == entity);
                    updateCameraFrustum(co, cameraComp, isMainCam, !displaySettings.showFullFrustum);
                }else{
                    co.icon->setVisible(false);
                    co.lines->clearLines();
                    co.lines->setVisible(false);
                    // Reset cache so lines are redrawn when visible again
                    co.type = CameraType::CAMERA_UI;
                }
            }
        }

        if (signature.test(scene->getComponentId<SoundComponent>()) && signature.test(scene->getComponentId<Transform>())){
            Transform& transform = scene->getComponent<Transform>(entity);

            currentSounds.insert(entity);

            bool newSound = false;
            if (soundObjects.find(entity) == soundObjects.end()){
                ScopedDefaultEntityPool sys(*toolslayer.getScene(), EntityPool::System);
                soundObjects[entity].icon = new Sprite(toolslayer.getScene());
                newSound = true;
            }

            SoundObjects& so = soundObjects[entity];
            if (newSound){
                setupSoundIcon(so);
            }

            so.icon->setPosition(transform.worldPosition);
            so.icon->setScale(billboardScreenScale(transform.worldPosition, 0.25f));
            so.icon->setVisible(transform.visibleInHierarchy);

            if (displaySettings.hideSoundIcons) {
                so.icon->setVisible(false);
            }
        }
    }

    // --- Tile outlines for selected tilemap ---
    tileLines->clearLines();
    tileLines->setVisible(false);
    if (selEntities.size() == 1 && !isTilemapEditing()){
        Entity selEntity = selEntities[0];
        Signature selSig = scene->getSignature(selEntity);
        if (selSig.test(scene->getComponentId<TilemapComponent>()) && selSig.test(scene->getComponentId<Transform>())){
            TilemapComponent& tilemap = scene->getComponent<TilemapComponent>(selEntity);
            Transform& transform = scene->getComponent<Transform>(selEntity);
            const Matrix4& modelMatrix = transform.modelMatrix;

            if (transform.visibleInHierarchy && tilemap.numTiles > 0){
                tileLines->setVisible(true);

                const Vector4 normalColor(0.4f, 0.7f, 0.9f, 0.5f);
                const Vector4 selectedColor(1.0f, 0.8f, 0.2f, 1.0f);

                for (unsigned int i = 0; i < tilemap.numTiles; i++){
                    const TileData& tile = tilemap.tiles[i];
                    bool isSelected = ((int)i == getSelectedTileIndex() && selEntity == getSelectedTileEntity());
                    const Vector4& color = isSelected ? selectedColor : normalColor;

                    Vector3 p1 = modelMatrix * Vector3(tile.position.x, tile.position.y, 0);
                    Vector3 p2 = modelMatrix * Vector3(tile.position.x + tile.width, tile.position.y, 0);
                    Vector3 p3 = modelMatrix * Vector3(tile.position.x + tile.width, tile.position.y + tile.height, 0);
                    Vector3 p4 = modelMatrix * Vector3(tile.position.x, tile.position.y + tile.height, 0);

                    tileLines->addLine(p1, p2, color);
                    tileLines->addLine(p2, p3, color);
                    tileLines->addLine(p3, p4, color);
                    tileLines->addLine(p4, p1, color);
                }
            }
        }
    }

    auto it = containerLines.begin();
    while (it != containerLines.end()) {
        if (currentContainers.find(it->first) == currentContainers.end()) {
            delete it->second;
            it = containerLines.erase(it);
        } else {
            ++it;
        }
    }

    auto itBody = bodyLines.begin();
    while (itBody != bodyLines.end()) {
        if (currentBodies.find(itBody->first) == currentBodies.end()) {
            delete itBody->second;
            itBody = bodyLines.erase(itBody);
        } else {
            ++itBody;
        }
    }

    auto itCharacter = characterLines.begin();
    while (itCharacter != characterLines.end()) {
        if (currentCharacters.find(itCharacter->first) == currentCharacters.end()) {
            delete itCharacter->second;
            itCharacter = characterLines.erase(itCharacter);
        } else {
            ++itCharacter;
        }
    }

    auto itJoint = jointLines.begin();
    while (itJoint != jointLines.end()) {
        if (currentJoints.find(itJoint->first) == currentJoints.end()) {
            delete itJoint->second;
            itJoint = jointLines.erase(itJoint);
        } else {
            ++itJoint;
        }
    }

    auto itLight2D = light2DLines.begin();
    while (itLight2D != light2DLines.end()) {
        if (currentLights2D.find(itLight2D->first) == currentLights2D.end()) {
            delete itLight2D->second;
            itLight2D = light2DLines.erase(itLight2D);
        } else {
            ++itLight2D;
        }
    }

    auto itLight2DObj = light2DObjects.begin();
    while (itLight2DObj != light2DObjects.end()) {
        if (currentLights2D.find(itLight2DObj->first) == currentLights2D.end()) {
            delete itLight2DObj->second.icon;
            itLight2DObj = light2DObjects.erase(itLight2DObj);
        } else {
            ++itLight2DObj;
        }
    }

    auto itOccluder2D = occluder2DLines.begin();
    while (itOccluder2D != occluder2DLines.end()) {
        if (currentOccluders2D.find(itOccluder2D->first) == currentOccluders2D.end()) {
            delete itOccluder2D->second;
            itOccluder2D = occluder2DLines.erase(itOccluder2D);
        } else {
            ++itOccluder2D;
        }
    }

    auto itLinePoints = linePointLines.begin();
    while (itLinePoints != linePointLines.end()) {
        if (currentLinePoints.find(itLinePoints->first) == currentLinePoints.end()) {
            delete itLinePoints->second;
            itLinePoints = linePointLines.erase(itLinePoints);
        } else {
            ++itLinePoints;
        }
    }

    auto itPolygonPoints = polygonPointLines.begin();
    while (itPolygonPoints != polygonPointLines.end()) {
        if (currentPolygonPoints.find(itPolygonPoints->first) == currentPolygonPoints.end()) {
            delete itPolygonPoints->second;
            itPolygonPoints = polygonPointLines.erase(itPolygonPoints);
        } else {
            ++itPolygonPoints;
        }
    }

    auto itTrackLines = trackLines.begin();
    while (itTrackLines != trackLines.end()) {
        if (currentTrackLines.find(itTrackLines->first) == currentTrackLines.end()) {
            delete itTrackLines->second;
            itTrackLines = trackLines.erase(itTrackLines);
        } else {
            ++itTrackLines;
        }
    }

    auto itCam = cameraObjects.begin();
    while (itCam != cameraObjects.end()) {
        if (currentCameras.find(itCam->first) == currentCameras.end()) {
            delete itCam->second.icon;
            delete itCam->second.lines;
            itCam = cameraObjects.erase(itCam);
        } else {
            ++itCam;
        }
    }

    auto itSound = soundObjects.begin();
    while (itSound != soundObjects.end()) {
        if (currentSounds.find(itSound->first) == currentSounds.end()) {
            delete itSound->second.icon;
            itSound = soundObjects.erase(itSound);
        } else {
            ++itSound;
        }
    }
}

void editor::SceneRender2D::mouseHoverEvent(float x, float y){
    SceneRender::mouseHoverEvent(x, y);
}

void editor::SceneRender2D::mouseClickEvent(float x, float y, std::vector<Entity> selEntities){
    if (isWeightPainting()) {
        if (Skin2DComponent* skin = scene->findComponent<Skin2DComponent>(weightPaintEntity)) {
            weightStroke = true;
            weightStrokeChanged = false;
            weightErase = ImGui::GetIO().KeyShift;
            weightStrokeStart = skin->bones;
            paintWeights(x, y);
        }
        return;
    }
    SceneRender::mouseClickEvent(x, y, selEntities);
}

void editor::SceneRender2D::mouseReleaseEvent(float x, float y){
    endWeightStroke();
    SceneRender::mouseReleaseEvent(x, y);
}

void editor::SceneRender2D::mouseDragEvent(float x, float y, float origX, float origY, Project* project, size_t sceneId, std::vector<Entity> selEntities, bool disableSelection, bool invertRotationSnap, bool preserveAspectRatio){
    if (isWeightPainting()) {
        if (weightStroke) {
            paintWeights(x, y);
        }
        return;
    }
    SceneRender::mouseDragEvent(x, y, origX, origY, project, sceneId, selEntities, disableSelection, invertRotationSnap, preserveAspectRatio);
}

void editor::SceneRender2D::setWeightPaintEntity(Entity entity, Project* project, uint32_t sceneId){
    endWeightStroke();
    if (entity != NULL_ENTITY){
        clearPolygonPointSelection();
    }
    weightPaintEntity = entity;
    weightPaintProject = project;
    weightPaintSceneId = sceneId;
}

Entity editor::SceneRender2D::getWeightPaintEntity() const{
    return weightPaintEntity;
}

bool editor::SceneRender2D::isWeightPainting() const{
    return weightPaintEntity != NULL_ENTITY;
}

void editor::SceneRender2D::setWeightPaintBone(int bone){
    weightPaintBone = bone;
}

float editor::SceneRender2D::getWeightBrushRadius() const{
    return weightBrushRadius;
}

void editor::SceneRender2D::setWeightBrushRadius(float radius){
    weightBrushRadius = radius;
}

void editor::SceneRender2D::setWeightBrushScale(float scale){
    weightBrushScale = scale;
}

float editor::SceneRender2D::getWeightBrushStrength() const{
    return weightBrushStrength;
}

void editor::SceneRender2D::setWeightBrushStrength(float strength){
    weightBrushStrength = strength;
}

// the stroke goes to the undo history as one change
void editor::SceneRender2D::endWeightStroke(){
    if (!weightStroke) {
        return;
    }
    weightStroke = false;
    Skin2DComponent* skin = scene->findComponent<Skin2DComponent>(weightPaintEntity);
    if (skin && weightPaintProject && weightStrokeChanged) {
        std::vector<Skin2DBone> painted = skin->bones;
        skin->bones = weightStrokeStart;
        PropertyCmd<std::vector<Skin2DBone>>* cmd = new PropertyCmd<std::vector<Skin2DBone>>(weightPaintProject, weightPaintSceneId, weightPaintEntity, ComponentType::Skin2DComponent, "bones", painted);
        CommandHandle::get(weightPaintSceneId)->addCommandNoMerge(cmd);
    }
    weightStrokeChanged = false;
}

// where the bones put a point of a skinned polygon
Vector3 editor::SceneRender2D::skinnedPointWorld(Entity entity, size_t point) const{
    const MeshPolygonComponent& polygon = scene->getComponent<MeshPolygonComponent>(entity);
    const Transform& transform = scene->getComponent<Transform>(entity);
    const Vector3 local = polygon.points[point].position;

    Skin2DComponent* skin2d = scene->findComponent<Skin2DComponent>(entity);
    SkinComponent* skin = scene->findComponent<SkinComponent>(entity);
    if (!skin2d || !skin){
        return transform.modelMatrix * local;
    }
    // the four bones the shader takes, weighed as it does
    float ids[4];
    float weights[4];
    MeshSystem::getSkin2DInfluences(*skin2d, point, ids, weights);
    Vector3 moved = Vector3::ZERO;
    float total = 0.0f;
    for (int k = 0; k < 4; k++){
        const size_t id = (size_t)ids[k];
        if (weights[k] > 0.0f && id < skin->bonesMatrix.size()){
            moved += (skin->bonesMatrix[id] * local) * weights[k];
            total += weights[k];
        }
    }
    return transform.modelMatrix * (total > 0.0f ? moved / total : local);
}

// adds the brush to one bone, the others give way
void editor::SceneRender2D::paintWeights(float x, float y){
    Skin2DComponent* skin = scene->findComponent<Skin2DComponent>(weightPaintEntity);
    MeshPolygonComponent* polygon = scene->findComponent<MeshPolygonComponent>(weightPaintEntity);
    if (!skin || !polygon || !scene->findComponent<Transform>(weightPaintEntity) || weightPaintBone < 0 || weightPaintBone >= (int)skin->bones.size()) return;

    const Vector3 at = camera->screenToRay(x, y).getOrigin();
    const float radius = weightBrushRadius * weightBrushScale * zoom;
    if (!(radius > 0.0f)) return;
    // a stalled frame paints no more than a short one
    const float dt = std::min(ImGui::GetIO().DeltaTime, 0.1f);
    for (Skin2DBone& bone : skin->bones) {
        bone.weights.resize(polygon->points.size(), 0.0f);
    }
    bool changed = false;
    for (size_t i = 0; i < polygon->points.size(); i++) {
        const Vector3 point = skinnedPointWorld(weightPaintEntity, i);
        const float distance = std::sqrt((point.x - at.x) * (point.x - at.x) + (point.y - at.y) * (point.y - at.y));
        if (distance > radius) continue;

        float& weight = skin->bones[weightPaintBone].weights[i];
        // by time, so the brush paints alike at any frame rate
        const float step = weightBrushStrength * 15.0f * dt * (1.0f - 0.5f * distance / radius);
        const float painted = std::min(std::max(weight + (weightErase ? -step : step), 0.0f), 1.0f);
        if (painted == weight) continue;

        float others = 0.0f;
        for (size_t b = 0; b < skin->bones.size(); b++) {
            if ((int)b != weightPaintBone) others += skin->bones[b].weights[i];
        }
        weight = painted;
        if (others > 0.0f) {
            const float scale = (1.0f - painted) / others;
            for (size_t b = 0; b < skin->bones.size(); b++) {
                if ((int)b != weightPaintBone) skin->bones[b].weights[i] *= scale;
            }
        }
        changed = true;
    }
    if (changed) {
        skin->needUpdateSkin = true;
        weightStrokeChanged = true;
    }
}

void editor::SceneRender2D::updateBoneLines(const std::vector<Entity>& entities, const std::set<Entity>& selectedEntities, const SceneDisplaySettings& settings){
    LineBatch batch;
    drawnBones.clear();

    auto isDescendantSelected = [&](Entity ancestor) -> bool {
        for (Entity sel : selectedEntities) {
            if (sel == ancestor || scene->isParentOf(ancestor, sel)) return true;
        }
        return false;
    };
    // the entity a bone's chain hangs from
    auto skeletonOf = [&](Entity bone) -> Entity {
        for (Entity current = bone; ; ) {
            Transform* transform = scene->findComponent<Transform>(current);
            if (!transform || transform->parent == NULL_ENTITY) return current;
            if (!scene->findComponent<Bone2DComponent>(transform->parent)) return transform->parent;
            current = transform->parent;
        }
    };

    // a selected skin or IK target shows the bones under its skeleton
    std::vector<Entity> linkedRoots;
    for (Entity sel : selectedEntities) {
        Skin2DComponent* selectedSkin = scene->findComponent<Skin2DComponent>(sel);
        if (selectedSkin && selectedSkin->skeleton != NULL_ENTITY) linkedRoots.push_back(selectedSkin->skeleton);
    }
    auto iks = scene->getComponentArray<IK2DComponent>();
    for (int i = 0; i < iks->size(); i++) {
        if (selectedEntities.count(iks->getComponentFromIndex(i).target)) linkedRoots.push_back(skeletonOf(iks->getEntity(i)));
    }
    auto isLinked = [&](Entity bone) -> bool {
        for (Entity root : linkedRoots) {
            if (root == bone || scene->isParentOf(root, bone)) return true;
        }
        return false;
    };

    const Vector4 boneColor(0.92f, 0.94f, 1.0f, 0.7f);
    const Vector4 selectedColor(1.0f, 0.6f, 0.15f, 1.0f);
    const Vector4 partColor(0.35f, 0.9f, 0.45f, 0.9f);
    std::map<Entity, bool> skeletonShown;
    for (Entity entity : entities) {
        Transform* transform = scene->findComponent<Transform>(entity);
        if (!transform || !transform->visibleInHierarchy) continue;

        if (Bone2DComponent* bone = scene->findComponent<Bone2DComponent>(entity)) {
            // shown as a model's bones are, with its skeleton selected
            const Entity skeleton = skeletonOf(entity);
            auto shownIt = skeletonShown.find(skeleton);
            if (shownIt == skeletonShown.end()) {
                shownIt = skeletonShown.emplace(skeleton, settings.showAllBones || isDescendantSelected(skeleton)).first;
            }
            if (shownIt->second || isLinked(entity)) {
                // a kite from the joint to the end of the bone
                const Vector3 origin = transform->modelMatrix * Vector3::ZERO;
                const Vector3 tip = transform->modelMatrix * Vector3(bone->length, 0.0f, 0.0f);
                const Vector3 axis = tip - origin;
                const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y);
                const Vector4& color = selectedEntities.count(entity) ? selectedColor : boneColor;
                if (length > 1e-4f) {
                    const float width = std::min(length * 0.12f, overlayPx(7.0f) * zoom);
                    const Vector3 side(-axis.y / length * width, axis.x / length * width, 0.0f);
                    const Vector3 neck = origin + axis * 0.15f;
                    batch.addLine(origin, neck + side, color);
                    batch.addLine(neck + side, tip, color);
                    batch.addLine(tip, neck - side, color);
                    batch.addLine(neck - side, origin, color);
                }
                LineDrawUtils::addCircle2D(&batch, origin, overlayPx(3.0f) * zoom, color, 12);
                drawnBones.insert(entity);
            }
        }

        Ragdoll2DComponent* ragdoll = scene->findComponent<Ragdoll2DComponent>(entity);
        if (ragdoll && (settings.showAllBodies || isDescendantSelected(entity))) {
            const std::string rootName = scene->getEntityName(entity);
            for (const Ragdoll2DPart& part : ragdoll->parts) {
                Entity bone = part.bone.empty() ? NULL_ENTITY : (part.bone == rootName ? entity : scene->findEntity(part.bone, entity));
                Transform* boneTransform = scene->findComponent<Transform>(bone);
                if (!boneTransform) continue;

                // the shape as Box2D gets it, where the bone is
                const std::vector<Vector2> outline = PhysicsSystem::getRagdoll2DPartOutline(scene, bone, part);
                const float depth = boneTransform->worldPosition.z;
                for (size_t k = 0; k < outline.size(); k++) {
                    const Vector2& from = outline[k];
                    const Vector2& to = outline[(k + 1) % outline.size()];
                    batch.addLine(Vector3(from.x, from.y, depth), Vector3(to.x, to.y, depth), partColor);
                }
            }
        }
    }

    // how much the painted bone moves each point, from blue to red
    Skin2DComponent* skin = scene->findComponent<Skin2DComponent>(weightPaintEntity);
    MeshPolygonComponent* polygon = scene->findComponent<MeshPolygonComponent>(weightPaintEntity);
    if (skin && polygon && scene->findComponent<Transform>(weightPaintEntity) && weightPaintBone >= 0 && weightPaintBone < (int)skin->bones.size()) {
        const std::vector<float>& weights = skin->bones[weightPaintBone].weights;
        for (size_t i = 0; i < polygon->points.size(); i++) {
            const float weight = i < weights.size() ? weights[i] : 0.0f;
            const Vector4 color(weight, 0.25f, 1.0f - weight, 1.0f);
            addPointHandle(&batch, skinnedPointWorld(weightPaintEntity, i), overlayPx(3.0f + 3.0f * weight) * zoom, color);
        }
    }

    // rebuilt only when the number of lines changes
    batch.apply(boneLines);
    boneLines->setVisible(!batch.lines.empty());
}

bool editor::SceneRender2D::isGizmoHidden(Entity entity) const{
    if (scene->findComponent<Bone2DComponent>(entity)){
        return !drawnBones.count(entity);
    }
    if (isGuideOnly(scene, entity)){
        const Transform* transform = scene->findComponent<Transform>(entity);
        // drawn as a container, or as a box of one
        const bool drawn = scene->findComponent<UIContainerComponent>(entity) || scene->getComponent<UILayoutComponent>(entity).containerBoxIndex >= 0;
        return displaySettings.hideContainerGuides || !drawn || !transform || !transform->visibleInHierarchy;
    }

    return false;
}

void editor::SceneRender2D::zoomAtPosition(float width, float height, Vector2 pos, float zoomFactor){
    float shiftX = pos.x * zoom * (1.0f - zoomFactor);
    float shiftY = pos.y * zoom * (1.0f - zoomFactor);

    camera->slide(shiftX);
    camera->slideUp(shiftY);

    zoom *= zoomFactor;

    applyZoomProjection();
}

float editor::SceneRender2D::getZoom() const {
    return zoom;
}

void editor::SceneRender2D::setZoom(float zoom) {
    this->zoom = zoom;

    if (viewportWidth > 0 && viewportHeight > 0) {
        applyZoomProjection();
    }
}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "SceneRender.h"

#include "Doriax.h"
#include "UILayer.h"
#include "command/Command.h"

namespace doriax::editor{

    class SceneRender2D: public SceneRender{
    private:
        Lines* lines;
        Lines* gridLines;
        std::map<Entity, Lines*> containerLines;
        std::map<Entity, Lines*> bodyLines;
        std::map<Entity, Lines*> characterLines;
        std::map<Entity, Lines*> jointLines;
        std::map<Entity, Lines*> light2DLines;
        std::map<Entity, Lines*> occluder2DLines;
        std::map<Entity, Lines*> linePointLines;
        std::map<Entity, Lines*> polygonPointLines;
        std::map<Entity, Lines*> trackLines;
        std::map<Entity, CameraObjects> cameraObjects;
        std::map<Entity, SoundObjects> soundObjects;
        std::map<Entity, Light2DObjects> light2DObjects;
        Lines* tileLines = nullptr;
        // 2D bones, the ragdoll parts on them and the weights being painted
        Lines* boneLines = nullptr;
        Entity weightPaintEntity = NULL_ENTITY;
        Project* weightPaintProject = nullptr;
        uint32_t weightPaintSceneId = 0;
        int weightPaintBone = 0;
        float weightBrushRadius = 30.0f;
        float weightBrushScale = 1.0f;
        float weightBrushStrength = 0.5f;
        bool weightStroke = false;
        bool weightStrokeChanged = false;
        bool weightErase = false;
        std::vector<Skin2DBone> weightStrokeStart;
        // bones drawn now with their two ends, the only ones a click picks
        std::map<Entity, std::pair<Vector2, Vector2>> drawnBones;
        bool isUI;
        int viewportWidth;
        int viewportHeight;

        void createLines(unsigned int width, unsigned int height);
        void applyZoomProjection();
        void updateGridLines();
        bool instanciateBodyLines(Entity entity);
        bool instanciateCharacterLines(Entity entity);
        bool instanciateJointLines(Entity entity);
        bool instanciateLight2DLines(Entity entity);
        bool instanciateOccluder2DLines(Entity entity);
        bool instanciateLinePointLines(Entity entity);
        bool instanciatePolygonPointLines(Entity entity);
        template<typename LineSink>
        void addPointHandle(LineSink* linesObj, const Vector3& worldPoint, float halfSize, const Vector4& color);
        void createOrUpdateBodyLines(Entity entity, const Transform& transform, const Body2DComponent& body, bool visible, bool highlighted);
        void createOrUpdateCharacterLines(Entity entity, const Transform& transform, const Character2DComponent& character, bool visible, bool highlighted);
        void createOrUpdateJointLines(Entity entity, const Joint2DComponent& joint, bool visible, bool highlighted);
        void createOrUpdateLight2DLines(Entity entity, const Transform& transform, const Light2DComponent& light, bool visible, bool highlighted);
        void createOrUpdateOccluder2DLines(Entity entity, const Transform& transform, const Occluder2DComponent& occluder, bool visible, bool highlighted);
        void createOrUpdateLinePointLines(Entity entity, const Transform& transform, const LinesComponent& lines, bool visible);
        void createOrUpdatePolygonPointLines(Entity entity, const Transform& transform, const std::vector<PolygonPoint>& points, bool isMesh, bool visible);
        bool instanciateTrackLines(Entity entity);
        void updateBoneLines(const std::vector<Entity>& entities, const std::set<Entity>& selectedEntities, const SceneDisplaySettings& settings);
        Vector3 skinnedPointWorld(Entity entity, size_t point) const;
        void paintWeights(float x, float y);
        void endWeightStroke();
        void createOrUpdateTrackLines(Entity entity, const TranslateTracksComponent& tracks);

    protected:
        void hideAllGizmos() override;
        void clearEntityOverlays() override;

    public:
        SceneRender2D(Scene* scene, unsigned int width, unsigned int height, bool isUI);
        virtual ~SceneRender2D();

        void activate() override;
        void setCanvasFrameSize(unsigned int width, unsigned int height);
        void updateSize(int width, int height) override;
        void updateSelLines(Lines* lines, const std::vector<OBB>& obbs) override;

        void update(std::vector<Entity> selEntities, std::vector<Entity> entities, Entity mainCamera, const SceneDisplaySettings& settings = SceneDisplaySettings{}) override;
        void mouseHoverEvent(float x, float y) override;
        void mouseClickEvent(float x, float y, std::vector<Entity> selEntities) override;
        void mouseReleaseEvent(float x, float y) override;
        void mouseDragEvent(float x, float y, float origX, float origY, Project* project, size_t sceneId, std::vector<Entity> selEntities, bool disableSelection, bool invertRotationSnap, bool preserveAspectRatio) override;

        void zoomAtPosition(float width, float height, Vector2 pos, float zoomFactor);

        bool isGizmoHidden(Entity entity) const override;
        Entity hitTestBone(const SceneProject* sceneProject, float x, float y) override;

        float getZoom() const;
        void setZoom(float zoom);

        // the skinned polygon whose bone weights the mouse paints
        void setWeightPaintEntity(Entity entity, Project* project, uint32_t sceneId);
        Entity getWeightPaintEntity() const;
        bool isWeightPainting() const;
        void setWeightPaintBone(int bone);
        float getWeightBrushRadius() const;
        void setWeightBrushRadius(float radius);
        void setWeightBrushScale(float scale);
        float getWeightBrushStrength() const;
        void setWeightBrushStrength(float strength);
    };

}
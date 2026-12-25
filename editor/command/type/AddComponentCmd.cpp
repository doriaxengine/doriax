// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "AddComponentCmd.h"

#include "Out.h"
#include "util/CameraTextureLink.h"
#include "util/ProjectUtils.h"
#include "subsystem/PhysicsSystem.h"

using namespace doriax;

editor::AddComponentCmd::AddComponentCmd(Project* project, size_t sceneId, Entity entity, ComponentType componentType){
    this->project = project;
    this->sceneId = sceneId;
    this->entities.push_back(entity);
    this->componentType = componentType;

    this->wasModified = project->getScene(sceneId)->isModified;
}

bool editor::AddComponentCmd::execute() {
    SceneProject* sceneProject = project->getScene(sceneId);
    if (sceneProject) {
        Scene* scene = sceneProject->scene;

        oldLayouts = Catalog::getLayouts(scene);
        for (Entity& entity : entities){
            ProjectUtils::addEntityComponent(scene, entity, componentType, sceneProject->entities);

            // a button starts with the look of its image
            UIComponent* ui = scene->findComponent<UIComponent>(entity);
            if (componentType == ComponentType::ButtonComponent && ui){
                ButtonComponent& button = scene->getComponent<ButtonComponent>(entity);
                button.textureNormal = ui->texture;
                button.colorNormal = ui->color;
                button.colorHovered = ui->color;
            }

            if (componentType == ComponentType::InstancedMeshComponent &&
                ProjectUtils::hasModelMeshChildrenWithoutRootGeometry(scene, entity)){
                Out::warning(
                    "Instanced Mesh on '%s' will not render: this model stores its geometry in child mesh entities. "
                    "Right-click the model in Structure and choose 'Merge static model'.",
                    scene->getEntityName(entity).c_str());
            }

            // a ragdoll comes with the parts of its skeleton
            ModelComponent* model = scene->findComponent<ModelComponent>(entity);
            if (componentType == ComponentType::Ragdoll3DComponent && model && !model->bonesNameMapping.empty()){
                scene->getComponent<Ragdoll3DComponent>(entity).parts = PhysicsSystem::generateRagdoll3DParts(scene, entity, 0.15f);
            }

            // and a 2D one with a capsule along each bone under it
            if (componentType == ComponentType::Ragdoll2DComponent){
                scene->getComponent<Ragdoll2DComponent>(entity).parts = PhysicsSystem::generateRagdoll2DParts(scene, entity);
            }

            // a closed mesh is a ball, held round by its air
            if (componentType == ComponentType::SoftBody3DComponent){
                SoftBody3DComponent& softBody = scene->getComponent<SoftBody3DComponent>(entity);
                const float pressure = PhysicsSystem::getSoftBody3DBallPressure(scene, entity, softBody.mass);
                if (pressure > 0.0f){
                    softBody.pressure = pressure;
                    softBody.bendStiffness = 0.5f;
                    softBody.iterations = 10;
                }
            }

            if (project->isEntityInBundle(sceneId, entity)){
                // the other instances get what was filled in here
                if (project->addComponentToBundle(sceneId, entity, componentType, false)){
                    project->bundlePropertyChanged(sceneId, entity, componentType, {});
                }
            }
        }

        sceneProject->isModified = true;
    }

    return true;
}

void editor::AddComponentCmd::undo() {
    SceneProject* sceneProject = project->getScene(sceneId);
    if (sceneProject) {
        Scene* scene = sceneProject->scene;

        for (Entity& entity : entities){
            // Undoing an add removes only the component introduced by this command. Any
            // ownership configured later belongs to later commands and must not broaden undo.
            ProjectUtils::removeEntityComponent(scene, entity, componentType, sceneProject->entities);

            if (project->isEntityInBundle(sceneId, entity)){
                project->removeComponentFromBundle(sceneId, entity, componentType, false, false);
            }
        }

        ProjectUtils::reconcileTrackedEntities(scene, sceneProject->entities, project, sceneId);

        Catalog::setLayouts(scene, oldLayouts);

        if (componentType == ComponentType::CameraComponent){
            CameraTextureLink::resolve(scene);
        }

        sceneProject->isModified = wasModified;
    }
}

bool editor::AddComponentCmd::mergeWith(Command* otherCommand){
    AddComponentCmd* otherCmd = dynamic_cast<AddComponentCmd*>(otherCommand);
    if (otherCmd != nullptr){
        if (project == otherCmd->project && sceneId == otherCmd->sceneId && componentType == otherCmd->componentType){

            for (Entity& otherEntity :  otherCmd->entities){
                entities.push_back(otherEntity);
            }
            oldLayouts = otherCmd->oldLayouts;

            wasModified = otherCmd->wasModified;

            return true;
        }
    }

    return false;
}

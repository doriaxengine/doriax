// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Container.h"

#include <algorithm>
#include <cmath>

using namespace doriax;

// more is a mistake, as the one before the first
static const size_t MAX_BOX_ID = 100000;

Container::Container(Scene* scene): UILayout(scene){
    addComponent<UIContainerComponent>();
}

Container::Container(Scene* scene, Entity entity): UILayout(scene, entity){
}

Container::~Container(){
}

void Container::setType(ContainerType type){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.type = type;
}

ContainerType Container::getType() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.type;
}

void Container::setUseAllWrapSpace(bool useAllWrapSpace){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.useAllWrapSpace = useAllWrapSpace;
}

bool Container::isUseAllWrapSpace() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.useAllWrapSpace;
}

void Container::setWrapCellWidth(unsigned int width){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.wrapCellWidth = width;
}

unsigned int Container::getWrapCellWidth() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.wrapCellWidth;
}

void Container::setWrapCellHeight(unsigned int height){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.wrapCellHeight = height;
}

unsigned int Container::getWrapCellHeight() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.wrapCellHeight;
}

unsigned int Container::getContentWidth() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    float maxX = 0.0f;
    for (int b = 0; b < container.numBoxes; b++){
        if (container.boxes[b].layout != NULL_ENTITY){
            maxX = std::max(maxX, container.boxes[b].rect.getX() + container.boxes[b].rect.getWidth());
        }
    }

    return static_cast<unsigned int>(std::ceil(maxX));
}

unsigned int Container::getContentHeight() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    float maxY = 0.0f;
    for (int b = 0; b < container.numBoxes; b++){
        if (container.boxes[b].layout != NULL_ENTITY){
            maxY = std::max(maxY, container.boxes[b].rect.getY() + container.boxes[b].rect.getHeight());
        }
    }

    return static_cast<unsigned int>(std::ceil(maxY));
}

void Container::resize(){
    setSize(0, 0);
}

void Container::setBoxExpand(bool expand){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.expandBoxes = expand;
    for (size_t b = 0; b < container.boxes.size(); b++){
        container.boxes[b].expand = expand;
    }
}

void Container::setBoxExpand(size_t id, bool expand){
    if (id > MAX_BOX_ID){
        Log::error("Cannot find a box container with id %zu", id);
        return;
    }

    UIContainerComponent& container = getComponent<UIContainerComponent>();

    if (!container.boxes.validIndex((int)id)){
        Log::error("Box %zu is past MAX_CONTAINER_BOXES", id);
        return;
    }
    container.getBox(id).expand = expand;
}

bool Container::isBoxExpand(size_t id) const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return (id < container.boxes.size()) ? container.boxes[id].expand : container.expandBoxes;
}

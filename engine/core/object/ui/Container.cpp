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

void Container::setFitChildren(bool fitChildren){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.fitChildren = fitChildren;
}

bool Container::isFitChildren() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.fitChildren;
}

void Container::setSpacing(unsigned int spacing){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.spacing = spacing;
}

unsigned int Container::getSpacing() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.spacing;
}

void Container::setLineSpacing(unsigned int lineSpacing){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.lineSpacing = lineSpacing;
}

unsigned int Container::getLineSpacing() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.lineSpacing;
}

void Container::setPadding(unsigned int padding){
    setPadding(padding, padding, padding, padding);
}

void Container::setPadding(unsigned int paddingLeft, unsigned int paddingRight, unsigned int paddingTop, unsigned int paddingBottom){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.paddingLeft = paddingLeft;
    container.paddingRight = paddingRight;
    container.paddingTop = paddingTop;
    container.paddingBottom = paddingBottom;
}

void Container::setPaddingBottom(unsigned int paddingBottom){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.paddingBottom = paddingBottom;
}

void Container::setPaddingLeft(unsigned int paddingLeft){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.paddingLeft = paddingLeft;
}

void Container::setPaddingRight(unsigned int paddingRight){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.paddingRight = paddingRight;
}

void Container::setPaddingTop(unsigned int paddingTop){
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    container.paddingTop = paddingTop;
}

unsigned int Container::getPaddingBottom() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.paddingBottom;
}

unsigned int Container::getPaddingLeft() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.paddingLeft;
}

unsigned int Container::getPaddingRight() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.paddingRight;
}

unsigned int Container::getPaddingTop() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    return container.paddingTop;
}

unsigned int Container::getContentWidth() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    if (container.numBoxes == 0){
        return 0;
    }

    float maxX = 0.0f;
    for (int b = 0; b < container.numBoxes; b++){
        if (container.boxes[b].layout != NULL_ENTITY){
            maxX = std::max(maxX, container.boxes[b].rect.getX() + container.boxes[b].rect.getWidth());
        }
    }

    return static_cast<unsigned int>(std::ceil(maxX)) + container.paddingRight;
}

unsigned int Container::getContentHeight() const{
    UIContainerComponent& container = getComponent<UIContainerComponent>();

    if (container.numBoxes == 0){
        return 0;
    }

    float maxY = 0.0f;
    for (int b = 0; b < container.numBoxes; b++){
        if (container.boxes[b].layout != NULL_ENTITY){
            maxY = std::max(maxY, container.boxes[b].rect.getY() + container.boxes[b].rect.getHeight());
        }
    }

    return static_cast<unsigned int>(std::ceil(maxY)) + container.paddingBottom;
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

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ScrollView.h"

#include <algorithm>

#include "component/ScrollViewComponent.h"
#include "subsystem/UISystem.h"

#include <limits>

using namespace doriax;

ScrollView::ScrollView(Scene* scene): Image(scene){
    addComponent<ScrollViewComponent>();
    ensureBars();
}

ScrollView::ScrollView(Scene* scene, Entity entity): Image(scene, entity){
}

ScrollView::~ScrollView(){
}

void ScrollView::ensureBars(){
    scene->getSystem<UISystem>()->createScrollViewObjects(getEntity(), getComponent<ScrollViewComponent>());
}

Scrollbar ScrollView::getVerticalBarObject() const{
    return Scrollbar(scene, getComponent<ScrollViewComponent>().verticalBar);
}

Scrollbar ScrollView::getHorizontalBarObject() const{
    return Scrollbar(scene, getComponent<ScrollViewComponent>().horizontalBar);
}

void ScrollView::setScrollVertical(bool scrollVertical){
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    viewcomp.scrollVertical = scrollVertical;
}

bool ScrollView::isScrollVertical() const{
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    return viewcomp.scrollVertical;
}

void ScrollView::setScrollHorizontal(bool scrollHorizontal){
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    viewcomp.scrollHorizontal = scrollHorizontal;
}

bool ScrollView::isScrollHorizontal() const{
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    return viewcomp.scrollHorizontal;
}

void ScrollView::setScroll(Vector2 scroll){
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    viewcomp.scroll = scroll;
    viewcomp.velocity = Vector2(0, 0);
}

void ScrollView::setScroll(const float x, const float y){
    setScroll(Vector2(x, y));
}

Vector2 ScrollView::getScroll() const{
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    // a scroll to the end is cut by the next update
    return Vector2(std::min(viewcomp.scroll.x, viewcomp.maxScroll.x), std::min(viewcomp.scroll.y, viewcomp.maxScroll.y));
}

Vector2 ScrollView::getMaxScroll() const{
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    return viewcomp.maxScroll;
}

void ScrollView::scrollToStart(){
    setScroll(Vector2(0, 0));
}

void ScrollView::scrollToEnd(){
    // the next update cuts it to the content
    setScroll(Vector2(std::numeric_limits<float>::max(), std::numeric_limits<float>::max()));
}

void ScrollView::scrollTo(Entity entity){
    // only what is inside this view, with the views around it
    for (Entity parent = entity; parent != NULL_ENTITY; ){
        if (parent == this->entity){
            scene->getSystem<UISystem>()->scrollIntoView(entity);
            return;
        }
        const Transform* transform = scene->findComponent<Transform>(parent);
        parent = transform ? transform->parent : NULL_ENTITY;
    }
}

void ScrollView::setWheelStep(float wheelStep){
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    viewcomp.wheelStep = wheelStep;
}

float ScrollView::getWheelStep() const{
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    return viewcomp.wheelStep;
}

void ScrollView::setDragScroll(bool dragScroll){
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    viewcomp.dragScroll = dragScroll;
}

bool ScrollView::isDragScroll() const{
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    return viewcomp.dragScroll;
}

void ScrollView::setAutoHideBars(bool autoHideBars){
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    viewcomp.autoHideBars = autoHideBars;
}

bool ScrollView::isAutoHideBars() const{
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    return viewcomp.autoHideBars;
}

void ScrollView::setFollowEnd(bool followEnd){
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    viewcomp.followEnd = followEnd;
}

bool ScrollView::isFollowEnd() const{
    ScrollViewComponent& viewcomp = getComponent<ScrollViewComponent>();

    return viewcomp.followEnd;
}

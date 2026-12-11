// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SCROLLVIEW_H
#define SCROLLVIEW_H

#include "Image.h"
#include "Scrollbar.h"

namespace doriax{
    // shows a part of its first child, which can be larger than it
    class DORIAX_API ScrollView: public Image{
    private:
        void ensureBars();

    public:
        ScrollView(Scene* scene);
        ScrollView(Scene* scene, Entity entity);
        virtual ~ScrollView();

        Scrollbar getVerticalBarObject() const;
        Scrollbar getHorizontalBarObject() const;

        void setScrollVertical(bool scrollVertical);
        bool isScrollVertical() const;

        void setScrollHorizontal(bool scrollHorizontal);
        bool isScrollHorizontal() const;

        void setScroll(Vector2 scroll);
        void setScroll(const float x, const float y);
        Vector2 getScroll() const;
        // of the last update
        Vector2 getMaxScroll() const;

        void scrollToStart();
        void scrollToEnd();
        // moves just enough to show an element of its content
        void scrollTo(Entity entity);

        void setWheelStep(float wheelStep);
        float getWheelStep() const;

        void setDragScroll(bool dragScroll);
        bool isDragScroll() const;

        void setAutoHideBars(bool autoHideBars);
        bool isAutoHideBars() const;

        void setFollowEnd(bool followEnd);
        bool isFollowEnd() const;
    };
}

#endif //SCROLLVIEW_H

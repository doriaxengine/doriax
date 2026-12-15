// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef CONTAINER_H
#define CONTAINER_H

#include "UILayout.h"

namespace doriax{
    class DORIAX_API Container: public UILayout{

    public:
        Container(Scene* scene);
        Container(Scene* scene, Entity entity);
        virtual ~Container();
        
        void setType(ContainerType type);
        ContainerType getType() const;
        void setUseAllWrapSpace(bool useAllWrapSpace);
        bool isUseAllWrapSpace() const;

        void setWrapCellWidth(unsigned int width);
        unsigned int getWrapCellWidth() const;
        void setWrapCellHeight(unsigned int height);
        unsigned int getWrapCellHeight() const;

        void setFitChildren(bool fitChildren);
        bool isFitChildren() const;

        void setSpacing(unsigned int spacing);
        unsigned int getSpacing() const;
        void setLineSpacing(unsigned int lineSpacing);
        unsigned int getLineSpacing() const;

        void setPadding(unsigned int padding);
        void setPadding(unsigned int paddingLeft, unsigned int paddingRight, unsigned int paddingTop, unsigned int paddingBottom);

        void setPaddingBottom(unsigned int paddingBottom);
        void setPaddingLeft(unsigned int paddingLeft);
        void setPaddingRight(unsigned int paddingRight);
        void setPaddingTop(unsigned int paddingTop);

        unsigned int getPaddingBottom() const;
        unsigned int getPaddingLeft() const;
        unsigned int getPaddingRight() const;
        unsigned int getPaddingTop() const;

        unsigned int getContentWidth() const;
        unsigned int getContentHeight() const;

        void resize();

        // until a later version: UILayout::setExpand on the child
        void setBoxExpand(bool expand);
        void setBoxExpand(size_t id, bool expand);
        bool isBoxExpand(size_t id) const;
    };
}

#endif //CONTAINER_H

#ifndef Rect_h
#define Rect_h

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Vector2.h"
#include "Vector4.h"
#include <string>

namespace doriax {

    class DORIAX_API Rect{
    private:
        
        float x, y, width, height;
        
    public:
        
        Rect();
        Rect(float x, float y, float width, float height);
        Rect(const Rect& t) noexcept = default;
        Rect(const Vector4& v);

        std::string toString() const;
        
        float operator [] ( const size_t i ) const;
        float& operator [] ( const size_t i );
        Rect& operator = (const Rect& t) noexcept = default;
        Rect& operator = (const Vector4& v);
        bool operator == (const Rect& t) const;
        bool operator != (const Rect& t) const;
        
        float getX() const;
        void setX(float x);
        float getY() const;
        void setY(float y);
        float getWidth() const;
        void setWidth(float width);
        float getHeight() const;
        void setHeight(float height);

        Vector4 getVector() const;
        
        float* ptr();
        
        void setRect(float x, float y, float width, float height);
        void setRect(Rect rect);

        Rect& fitOnRect(Rect rect);

        bool contains(Vector2 point);

        bool isNormalized() const;
        // from pixels of a picture of this size to shares of it
        Rect normalized(unsigned int width, unsigned int height) const;
        bool isZero() const;
    };
        
}

#endif /* Rect_h */

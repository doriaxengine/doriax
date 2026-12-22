// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef BufferRender_h
#define BufferRender_h

#include "Render.h"
#include "sokol/SokolBuffer.h"

namespace doriax{
    class DORIAX_API BufferRender{

    public:
        //***Backend***
        SokolBuffer backend;
        //***
        
        BufferRender();
        // copies the handle, as moving would
        BufferRender(const BufferRender& rhs) noexcept;
        BufferRender& operator=(const BufferRender& rhs) noexcept;
        virtual ~BufferRender();

        void setContentHash(uint64_t hash);
        bool createBuffer(unsigned int size, void* data, BufferType type, BufferUsage usage);
        void updateBuffer(unsigned int size, const void* data);
        static BufferRender transient(BufferType type, unsigned int size, const void* data);
        void destroyBuffer();
        bool isCreated();
        BufferUsage getCreatedUsage() const;
        size_t getCreatedSize() const;
    };
}


#endif /* BufferRender_h */
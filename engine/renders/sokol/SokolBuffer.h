// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef SokolBuffer_h
#define SokolBuffer_h

#include "render/Render.h"
#include "sokol_gfx.h"

namespace doriax{
    class SokolBuffer{

    private:
        sg_buffer buffer;
        sg_view view; // only created for storage buffers
        // usage the live buffer was created with: a sokol buffer keeps it for life,
        // so a usage change means the buffer has to be recreated
        BufferUsage createdUsage = BufferUsage::IMMUTABLE;
        uint64_t contentHash = 0;

    public:
        SokolBuffer();
        SokolBuffer(const SokolBuffer& rhs) noexcept;
        SokolBuffer& operator=(const SokolBuffer& rhs) noexcept;

        // of the data the next createBuffer() gets, which else computes it
        void setContentHash(uint64_t hash);
        bool createBuffer(unsigned int size, void* data, BufferType type, BufferUsage usage);
        void updateBuffer(unsigned int size, const void* data);
        // Borrowed for one frame. The upload pool owns the buffer.
        static SokolBuffer transient(BufferType type, unsigned int size, const void* data);
        static void upload(sg_buffer buffer, sg_range data);
        static void upload(sg_image image, sg_range data);
        // On Vulkan the data of new buffers and images waits for copyStaged(), before the next pass.
        static void initImage(sg_image image, sg_image_desc desc);
        // an image made without data gets it as rows, over several frames
        static void initEmptyImage(sg_image image, sg_image_desc desc);
        // false when this frame takes no more
        static bool writeRows(sg_image image, int level, int y, int width, int rows, sg_range data);
        // after the last rows, true once it can be drawn
        static bool finishImage(sg_image image);
        static void copyStaged();
        // one made while a pass draws may be drawn by it, so its data goes at once
        static void setInsidePass(bool inside);
        static bool hasUploadRoom(size_t size);
        static void finishUploads();
        void destroyBuffer();
        bool isCreated();
        BufferUsage getCreatedUsage() const;
        size_t getCreatedSize() const;

        // the shared buffers belong to the current sokol context
        static void clearSharedBuffers();

        sg_buffer get();
        sg_view getView();
    };
}

#endif /* SokolBuffer_h */

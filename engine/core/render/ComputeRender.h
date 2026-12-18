// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef DORIAX_COMPUTE_RENDER_H
#define DORIAX_COMPUTE_RENDER_H

#include "BufferRender.h"
#include <memory>
#include <string>
#include <vector>

namespace doriax {
    class ShaderData;
    class TextureRender;

    // Use on the render thread between graphics passes. The caller owns buffers and textures.
    class DORIAX_API ComputeRender {
    public:
        struct Storage {
            std::string name;
            BufferRender* buffer; // writable blocks require BufferUsage::IMMUTABLE
        };
        struct Image {
            std::string name;
            TextureRender* texture;
        };
        struct Uniforms {
            std::string name;
            const void* data;
            // std140 bytes including padding to a multiple of 16 (e.g. 20 becomes 32).
            unsigned int size;
        };

        ComputeRender();
        ~ComputeRender();
        ComputeRender(const ComputeRender&) = delete;
        ComputeRender& operator=(const ComputeRender&) = delete;

        static bool isSupported();
        bool create(const ShaderData& data);
        bool load(const std::string& path);
        // Counts are workgroups, not individual threads.
        // Bind buffers and uniforms by GLSL block name and images by GLSL uniform name.
        // Each sampled texture supplies its own sampler. Bind by texture name.
        bool dispatch(int x, int y, int z, const std::vector<Storage>& buffers,
                      const std::vector<Uniforms>& uniforms = {},
                      const std::vector<Image>& images = {},
                      const std::vector<Image>& textures = {});
        void destroy();

    private:
        struct Impl;
        std::unique_ptr<Impl> impl;
    };
}

#endif

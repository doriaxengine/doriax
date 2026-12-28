// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef TEXTUREPOOL_H
#define TEXTUREPOOL_H

#include "render/TextureRender.h"
#include "texture/TextureData.h"
#include <map>
#include <memory>
#include <array>
#include <set>
#include <vector>

namespace doriax{

    typedef std::map< std::string, std::shared_ptr<TextureRender> > textures_t;

    class DORIAX_API TexturePool{
    private:
        static textures_t& getMap();
        static std::set<std::string>& getInvalidated();
        // the id and what follows it with one of the suffixes, with the mutex held
        static std::vector<std::string> getKeys(const std::string& id, const std::vector<std::string>& suffixes);

    public:
        // the sampler is baked into the backend texture, so a non-default one is part of the key
        static std::string getRenderId(const std::string& id, TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV);

        static std::shared_ptr<TextureRender> get(const std::string& id);
        // a large one that is still being sent in parts
        static std::shared_ptr<TextureRender> getUploading(const std::string& id);
        // with inParts a large one can come still uploading, and each call goes on with it
        static std::shared_ptr<TextureRender> get(const std::string& id, TextureType type, const std::shared_ptr<std::array<TextureData,6>> &data, TextureFilter minFilter, TextureFilter magFilter, TextureWrap wrapU, TextureWrap wrapV, bool inParts = false);
        static void add(const std::string& id, std::shared_ptr<TextureRender> render);
        static void remove(const std::string& id);
        // also the id's sampler variants and lighting maps
        static void invalidate(const std::string& id);
        static bool contains(const std::string& id);
        // in place, with its sampler variants; false if none took it
        static bool replace(const std::string& id, TextureType type, const std::shared_ptr<std::array<TextureData,6>>& data);

        // necessary for engine shutdown
        static void clear();
        // destroys only entries no one else references (safe while other scenes are alive)
        static void clearUnused();

    };
}

#endif /* TEXTUREPOOL_H */

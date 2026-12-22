// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef MODELPOOL_H
#define MODELPOOL_H

#include "Export.h"
#include "math/AABB.h"
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace tinygltf { class Model; }

namespace doriax{

    struct ObjModelData;

    struct VertexBoxes {
        AABB all;
        std::vector<AABB> bones; // the vertices each one moves
    };
    // everything the boxes come from: three counts, then five values of each attribute
    typedef std::array<size_t, 18> VertexRun;
    typedef std::shared_ptr<const VertexBoxes> VertexBoxesRef;

    typedef std::map< std::string, std::shared_ptr<tinygltf::Model> > models_t;
    typedef std::map< std::string, std::shared_ptr<ObjModelData> > obj_models_t;

    class DORIAX_API ModelPool{
    private:
        static models_t& getMap();
        static obj_models_t& getObjMap();

    public:
        static std::shared_ptr<tinygltf::Model> getGLTF(const std::string& id);
        static std::shared_ptr<tinygltf::Model> addGLTF(const std::string& id, std::shared_ptr<tinygltf::Model> model);
        // of a buffer view, computed once for all instances
        static uint64_t getBufferHash(const std::shared_ptr<tinygltf::Model>& model, int bufferView);
        // of vertices in the model's data, computed once for all instances
        static VertexBoxesRef getVertexBoxes(const std::shared_ptr<tinygltf::Model>& model, const VertexRun& run, const std::function<VertexBoxesRef()>& compute);
        static std::shared_ptr<ObjModelData> getObj(const std::string& id);
        static std::shared_ptr<ObjModelData> addObj(const std::string& id, std::shared_ptr<ObjModelData> model);
        static std::set<std::string> getIds();
        static void removeGLTF(const std::string& id);
        static void removeObj(const std::string& id);
        // Drops the entry even while others hold it, so the next load parses the file again
        static void invalidate(const std::string& id);

        // necessary for engine shutdown
        static void clear();
        // removes only entries no one else references (safe while other scenes are alive)
        static void clearUnused();
    };
}

#endif /* MODELPOOL_H */

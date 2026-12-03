// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ComponentManager.h"

#include <mutex>
#include <string>
#include <unordered_map>

using namespace doriax;

// One registry inside the library, so every module caches the same index for a type.
// Keyed by mangled name, not type_index: identity is then plain string equality.
static size_t indexOfName(std::unordered_map<std::string, size_t>& indices, size_t& next, const char* mangledName){
    static std::mutex mutex;

    std::lock_guard<std::mutex> lock(mutex);

    auto it = indices.find(mangledName);
    if (it != indices.end()){
        return it->second;
    }

    indices.emplace(mangledName, next);
    return next++;
}

size_t ComponentTypeRegistry::indexOf(const char* mangledName){
    static std::unordered_map<std::string, size_t> indices;
    static size_t next = 0;

    return indexOfName(indices, next, mangledName);
}

size_t ScriptTypeRegistry::indexOf(const char* mangledName){
    static std::unordered_map<std::string, size_t> indices;
    static size_t next = 1;

    return indexOfName(indices, next, mangledName);
}

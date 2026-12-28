// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "PluginScripts.h"

#include <algorithm>
#include <cctype>
#include <mutex>

using namespace doriax;

namespace {

    std::mutex typesMutex;
    std::vector<editor::PluginScripts::Type> registered;

    std::string extensionOf(const std::string& path) {
        std::string extension = std::filesystem::path(path).extension().string();
        if (extension.empty() && !path.empty() && path[0] == '.') extension = path;
        for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return extension;
    }

}

void editor::PluginScripts::set(std::vector<Type> types) {
    std::lock_guard<std::mutex> lock(typesMutex);
    registered = std::move(types);
}

std::vector<editor::PluginScripts::Type> editor::PluginScripts::getAll() {
    std::lock_guard<std::mutex> lock(typesMutex);
    return registered;
}

bool editor::PluginScripts::isOfType(const std::string& path, const std::string& extension) {
    return extensionOf(path) == extension && !isDeclaration(path, extension);
}

bool editor::PluginScripts::find(const std::string& path, Type* type) {
    std::lock_guard<std::mutex> lock(typesMutex);
    for (const Type& known : registered) {
        if (!isOfType(path, known.extension)) continue;
        if (type) *type = known;
        return true;
    }
    return false;
}

bool editor::PluginScripts::isLua(const std::string& path) {
    Type type;
    return find(path, &type) && !type.cpp;
}

bool editor::PluginScripts::isCpp(const std::string& path) {
    Type type;
    return find(path, &type) && type.cpp;
}

std::vector<std::string> editor::PluginScripts::getPlugins(bool cpp) {
    std::lock_guard<std::mutex> lock(typesMutex);
    std::vector<std::string> plugins;
    for (const Type& type : registered) {
        if (type.cpp == cpp && std::find(plugins.begin(), plugins.end(), type.plugin) == plugins.end()) plugins.push_back(type.plugin);
    }
    return plugins;
}

bool editor::PluginScripts::isDeclaration(const std::string& path, const std::string& extension) {
    std::string name = std::filesystem::path(path).filename().string();
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::string ending = ".d" + extension;
    return name.size() >= ending.size() && name.compare(name.size() - ending.size(), ending.size(), ending) == 0;
}

std::string editor::PluginScripts::getExtensionList() {
    std::lock_guard<std::mutex> lock(typesMutex);
    std::string list;
    for (const Type& type : registered) list += (list.empty() ? "" : ",") + type.extension.substr(1);
    return list;
}

std::filesystem::path editor::PluginScripts::getOutput(const std::filesystem::path& output, const std::filesystem::path& relative, bool cpp) {
    return (output / relative).replace_extension(cpp ? ".h" : ".lua");
}

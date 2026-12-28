// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace doriax::editor {

    // Script files of a plugin's language, attached to entities as they
    // are; the plugin makes their Lua or C++, hidden from the project
    class PluginScripts {
    public:
        struct Type {
            std::string name; // "TypeScript"
            std::string extension; // ".ts", lower case
            std::string plugin;
            // a new script; $NAME is its name
            std::string templateText;
            bool cpp = false; // made into C++, not Lua
        };

        // from any thread
        static void set(std::vector<Type> types);
        static std::vector<Type> getAll();
        static bool isOfType(const std::string& path, const std::string& extension);
        static bool find(const std::string& path, Type* type = nullptr);
        static bool isLua(const std::string& path);
        static bool isCpp(const std::string& path);
        // the plugins with such scripts
        static std::vector<std::string> getPlugins(bool cpp);
        // as types.d.ts for ".ts"
        static bool isDeclaration(const std::string& path, const std::string& extension);
        static std::string getExtensionList();
        // its Lua, or its header, which has the .cpp beside it
        static std::filesystem::path getOutput(const std::filesystem::path& output, const std::filesystem::path& relative, bool cpp = false);
    };

}

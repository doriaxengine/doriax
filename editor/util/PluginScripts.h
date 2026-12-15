// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace doriax::editor {

    // Script files of a plugin's language, attached to entities as
    // they are; the plugin makes their Lua, hidden from the project
    class PluginScripts {
    public:
        struct Type {
            std::string name; // "TypeScript"
            std::string extension; // ".ts", lower case
            std::string plugin;
            // a new script; $NAME is its name
            std::string templateText;
        };

        // from any thread
        static void set(std::vector<Type> types);
        static std::vector<Type> getAll();
        // by a path or an extension
        static bool find(const std::string& path, Type* type = nullptr);
        // "ts,tsx", for file dialogs
        static std::string getExtensionList();
        // its path in the Lua folder, under output, as .lua
        static std::filesystem::path getOutput(const std::filesystem::path& output, const std::filesystem::path& luaRelative);
    };

}

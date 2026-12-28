// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

// What the asset types of editor extensions imported, and their script
// types, kept in the project's .doriax/plugin-imports.json. An import
// writes its files beside the asset in the import mirror, named the
// asset's name and an extension more, as an FBX import is
namespace doriax::editor::PluginImports {

    struct Stamp {
        std::string plugin;
        std::string version;
        long long time = 0; // of the asset's file
        std::string hash;
        std::vector<std::string> files;
        bool listed = false;
        bool shipSource = false;

        bool operator==(const Stamp& other) const {
            return plugin == other.plugin && version == other.version && time == other.time;
        }
        bool operator!=(const Stamp& other) const { return !(*this == other); }
    };

    struct Record {
        std::map<std::string, Stamp> imports;
        std::map<std::string, std::string> thumbnails;
        // by plugin, on or off: "lua" or "cpp" of each script extension
        std::map<std::string, std::map<std::string, std::string>> scripts;
    };

    Record read(const std::filesystem::path& projectPath);
    bool write(const std::filesystem::path& projectPath, const Record& record);

    std::vector<std::filesystem::path> listOutputs(const std::filesystem::path& importPath, const std::string& asset, const Record& record);
    void removeOutputs(const std::filesystem::path& importPath, const std::string& asset, const Record& record);
    bool hasOutputs(const std::filesystem::path& importPath, const std::string& asset, const Stamp& stamp);

}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

// What the asset types of editor extensions imported, kept in the
// project's .doriax/plugin-imports.json. An import writes its files
// beside the asset in the import mirror, named the asset's name and
// an extension more, as an FBX import is
namespace doriax::editor::PluginImports {

    // What an import was made from
    struct Stamp {
        std::string plugin;
        std::string version;
        long long time = 0; // of the asset's file
        // of the asset's bytes, which an export checks
        std::string hash;
        // names of the files it made, beside the asset; listed is false
        // in a record written before they were kept
        std::vector<std::string> files;
        bool listed = false;
        // exports take the asset's file too
        bool shipSource = false;

        // of the same asset file and import code, whatever it made
        bool operator==(const Stamp& other) const {
            return plugin == other.plugin && version == other.version && time == other.time;
        }
        bool operator!=(const Stamp& other) const { return !(*this == other); }
    };

    struct Record {
        // by asset, relative to the assets with "/"
        std::map<std::string, Stamp> imports;
        // images the Resources window shows for assets
        std::map<std::string, std::string> thumbnails;
    };

    Record read(const std::filesystem::path& projectPath);
    bool write(const std::filesystem::path& projectPath, const Record& record);

    // The files an asset's import made in the mirror, as recorded;
    // else found by name, without those of a longer asset of the
    // record, as a.lvl.nat for a.lvl
    std::vector<std::filesystem::path> listOutputs(const std::filesystem::path& importPath, const std::string& asset, const Record& record);
    // Removes them, and the folders they leave empty
    void removeOutputs(const std::filesystem::path& importPath, const std::string& asset, const Record& record);
    // Whether the files an import made are all still there
    bool hasOutputs(const std::filesystem::path& importPath, const std::string& asset, const Stamp& stamp);

}

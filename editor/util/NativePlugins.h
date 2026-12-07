// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace doriax::editor {

    // A project folder with a doriax-plugin.yaml: platform code the export builds into the app
    struct NativePluginInfo {
        std::string name;
        std::filesystem::path dir;
        // Why the export refuses it, empty for a valid plugin
        std::string error;

        // An android section in the descriptor, or an android folder beside it
        bool hasAndroid = false;
        // The Plugin subclass NativePlugin calls, empty for a plugin that only adds to the build
        std::string androidClass;
        // Java package of the plugin's resources
        std::string androidNamespace;
        // 0 when the plugin sets no floor
        unsigned int androidMinSdk = 0;
        // Maven coordinates, and the extra repositories they come from
        std::vector<std::string> androidDependencies;
        std::vector<std::string> androidRepositories;

        std::filesystem::path getAndroidDir() const;
    };

    class NativePlugins {
    public:
        static constexpr const char* descriptorName = "doriax-plugin.yaml";
        static constexpr const char* androidDirName = "android";

        // Every plugin of the project, sorted by name
        static std::vector<NativePluginInfo> scan(const std::filesystem::path& projectPath);

        static bool isDescriptor(const std::filesystem::path& path);
        // A platform folder of a plugin: sources for the export, never assets
        static bool isPlatformDir(const std::filesystem::path& path);

        static bool isNameValid(const std::string& name);
    };

}

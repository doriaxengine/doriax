// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace doriax::editor {

    // An Info.plist value: a scalar, array or dictionary
    struct PluginPlistValue {
        enum class Type { String, Boolean, Integer, Real, Array, Dictionary };
        Type type = Type::String;
        std::string text; // a scalar as the plist writes it
        std::vector<PluginPlistValue> items;
        std::vector<std::string> keys; // of a dictionary, one per item
    };

    struct PluginSwiftPackage {
        std::string url;
        std::string version; // the lowest one, up to the next major
        std::vector<std::string> products;
    };

    // The ios or macos part of a plugin, built by the Xcode workspace
    struct PluginApplePart {
        bool present = false;
        // The DoriaxPlugin subclass, empty for a part that only builds
        std::string className;
        std::vector<std::string> frameworks; // system frameworks
        std::vector<std::string> embed;      // bundled frameworks copied into the app
        std::vector<PluginSwiftPackage> packages;
        std::vector<std::pair<std::string, PluginPlistValue>> plist;
    };

    // A project folder with a doriax-plugin.yaml
    struct NativePluginInfo {
        std::string name;
        std::filesystem::path dir;
        // Why exports refuse it, empty for a valid plugin
        std::string error;

        // A part is there with its section in the descriptor or its folder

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

        PluginApplePart ios;
        PluginApplePart macos;

        bool hasWeb = false;
        // The DoriaxPlugin subclass of its scripts
        std::string webClass;

        bool hasCpp = false;
        // The doriax::Plugin subclass and its header, relative to the cpp folder
        std::string cppClass;
        std::string cppHeader;
        // Where the C++ part builds; empty is everywhere
        std::set<std::string> cppPlatforms;

        bool hasEditor = false;

        std::filesystem::path getAndroidDir() const;
        std::filesystem::path getIOSDir() const;
        std::filesystem::path getMacOSDir() const;
        std::filesystem::path getWebDir() const;
        std::filesystem::path getCppDir() const;
        std::filesystem::path getEditorDir() const;

        bool buildsCppFor(const std::string& platform) const;
    };

    class NativePlugins {
    public:
        static constexpr const char* descriptorName = "doriax-plugin.yaml";
        static constexpr const char* androidDirName = "android";
        static constexpr const char* iosDirName = "ios";
        static constexpr const char* macosDirName = "macos";
        static constexpr const char* webDirName = "web";
        static constexpr const char* cppDirName = "cpp";
        static constexpr const char* editorDirName = "editor";
        // The build file of a cpp part, included once the target exists
        static constexpr const char* cppBuildFileName = "plugin.cmake";
        // The script an editor part starts from
        static constexpr const char* editorScriptName = "main.lua";

        // What cpp.platforms takes
        static const std::vector<std::string>& getPlatforms();
        // The platform this editor runs on
        static std::string getHostPlatform();

        // Every plugin of the project, sorted by name
        static std::vector<NativePluginInfo> scan(const std::filesystem::path& projectPath);

        static bool isDescriptor(const std::filesystem::path& path);
        // A part folder of a plugin, never shipped as assets
        static bool isPartDir(const std::filesystem::path& path);

        static bool isNameValid(const std::string& name);

        // True on one of the platforms; all of them when empty
        static std::string getPreprocessorCondition(const std::set<std::string>& platforms);
        static std::string getCMakeCondition(const std::set<std::string>& platforms);

        // Files with these extensions (all when empty), sorted, relative
        static std::vector<std::filesystem::path> listFiles(const std::filesystem::path& dir, const std::set<std::string>& extensions);

        // As the project holds it: a linked plugin stays at its link
        static std::filesystem::path getProjectRelativePath(const std::filesystem::path& path, const std::filesystem::path& projectPath);
    };

}

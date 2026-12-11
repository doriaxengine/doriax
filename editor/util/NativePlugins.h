// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <map>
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
        // Lua modules, which scripts require as Name.module
        bool hasLua = false;

        // From this computer's plugin library, outside the project
        bool library = false;
        // From the descriptor; empty when it has none
        std::string version;

        std::filesystem::path getAndroidDir() const;
        std::filesystem::path getIOSDir() const;
        std::filesystem::path getMacOSDir() const;
        std::filesystem::path getWebDir() const;
        std::filesystem::path getCppDir() const;
        std::filesystem::path getEditorDir() const;
        std::filesystem::path getLuaDir() const;

        bool buildsCppFor(const std::string& platform) const;
        // Only an editor part: nothing of it ships
        bool isEditorTool() const;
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
        static constexpr const char* luaDirName = "lua";
        // The build file of a cpp part, included once the target exists
        static constexpr const char* cppBuildFileName = "plugin.cmake";
        // The script an editor part starts from
        static constexpr const char* editorScriptName = "main.lua";

        // What cpp.platforms takes
        static const std::vector<std::string>& getPlatforms();
        // The platform this editor runs on
        static std::string getHostPlatform();

        // The project's plugins, then the library's, each sorted by name;
        // folderErrors gets what is wrong with each library folder
        static std::vector<NativePluginInfo> scan(const std::filesystem::path& projectPath,
                                                  const std::vector<std::filesystem::path>& libraryFolders = {},
                                                  std::vector<std::string>* folderErrors = nullptr);
        // A project's plugins but the disabled, the library's it names,
        // and editor tools; its own hide the library's of that name.
        // missing gets the names no plugin has
        static std::vector<NativePluginInfo> select(const std::vector<NativePluginInfo>& plugins, const std::set<std::string>& disabled,
                                                    const std::map<std::string, std::string>& libraryPlugins,
                                                    std::vector<std::string>* missing = nullptr);
        // Its parts as a list to show, like "C++ · Lua · Editor"
        static std::string getPartNames(const NativePluginInfo& plugin);
        // The class header as the generated code includes it in Play
        static std::string getHeaderInclude(const NativePluginInfo& plugin, const std::filesystem::path& projectPath);

        static bool isDescriptor(const std::filesystem::path& path);
        // A part folder of a plugin, never shipped as assets
        static bool isPartDir(const std::filesystem::path& path);

        static bool isNameValid(const std::string& name);

        // True on one of the platforms; all of them when empty
        static std::string getPreprocessorCondition(const std::set<std::string>& platforms);
        static std::string getCMakeCondition(const std::set<std::string>& platforms);

        // Files with these extensions (all when empty), sorted, relative
        // Of the C and C++ sources an editor part builds from
        static const std::set<std::string>& getSourceExtensions();
        static std::vector<std::filesystem::path> listFiles(const std::filesystem::path& dir, const std::set<std::string>& extensions);

        // As the project holds it: a linked plugin stays at its link;
        // absolute where no relative path leads, as to another drive
        static std::filesystem::path getProjectRelativePath(const std::filesystem::path& path, const std::filesystem::path& projectPath);
    };

}

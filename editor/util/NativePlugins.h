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
        std::string error;
        // Keys of the descriptor nothing reads, like a misspelled one,
        // which builds and the editor warn of and leave out
        std::vector<std::string> warnings;

        bool hasAndroid = false;
        std::string androidClass;
        std::string androidNamespace;
        unsigned int androidMinSdk = 0;
        std::vector<std::string> androidDependencies;
        std::vector<std::string> androidRepositories;

        PluginApplePart ios;
        PluginApplePart macos;

        bool hasWeb = false;
        std::string webClass;

        bool hasCpp = false;
        std::string cppClass;
        std::string cppHeader;
        std::set<std::string> cppPlatforms;

        bool hasEditor = false;
        bool hasLua = false;

        bool library = false;
        std::string version;

        std::filesystem::path getAndroidDir() const;
        std::filesystem::path getIOSDir() const;
        std::filesystem::path getMacOSDir() const;
        std::filesystem::path getWebDir() const;
        std::filesystem::path getCppDir() const;
        std::filesystem::path getEditorDir() const;
        std::filesystem::path getLuaDir() const;

        bool buildsCppFor(const std::string& platform) const;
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
        static constexpr const char* cppBuildFileName = "plugin.cmake";
        static constexpr const char* editorScriptName = "main.lua";

        static const std::vector<std::string>& getPlatforms();
        static std::string getHostPlatform();

        static std::vector<NativePluginInfo> scan(const std::filesystem::path& projectPath,
                                                  const std::vector<std::filesystem::path>& libraryFolders = {},
                                                  std::vector<std::string>* folderErrors = nullptr);
        static std::vector<NativePluginInfo> select(const std::vector<NativePluginInfo>& plugins, const std::set<std::string>& disabled,
                                                    const std::map<std::string, std::string>& libraryPlugins,
                                                    std::vector<std::string>* missing = nullptr);
        static std::string getPartNames(const NativePluginInfo& plugin);
        static std::string getHeaderInclude(const NativePluginInfo& plugin, const std::filesystem::path& projectPath);

        static bool isDescriptor(const std::filesystem::path& path);
        static bool isPartDir(const std::filesystem::path& path);

        static bool isNameValid(const std::string& name);
        static bool meetsMinVersion(const std::string& editorVersion, const std::string& minVersion);

        static std::string getPreprocessorCondition(const std::set<std::string>& platforms);
        static std::string getCMakeCondition(const std::set<std::string>& platforms);

        static const std::set<std::string>& getSourceExtensions();
        static std::vector<std::filesystem::path> listFiles(const std::filesystem::path& dir, const std::set<std::string>& extensions);

        static std::filesystem::path getProjectRelativePath(const std::filesystem::path& path, const std::filesystem::path& projectPath);
    };

}

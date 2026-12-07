// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "NativePlugins.h"

#include "FileUtils.h"
#include "yaml-cpp/yaml.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>

using namespace doriax;

namespace fs = std::filesystem;

namespace {

    bool isIdentifier(const std::string& value, size_t start, size_t end) {
        if (start >= end) return false;
        if (!std::isalpha(static_cast<unsigned char>(value[start])) && value[start] != '_') return false;
        for (size_t i = start + 1; i < end; i++) {
            if (!std::isalnum(static_cast<unsigned char>(value[i])) && value[i] != '_') return false;
        }
        return true;
    }

    // Identifiers between dots, at least two of them
    bool isJavaName(const std::string& value) {
        if (value.empty() || value.back() == '.') return false;
        size_t start = 0;
        int parts = 0;
        while (start < value.size()) {
            const size_t dot = value.find('.', start);
            const size_t end = (dot == std::string::npos) ? value.size() : dot;
            if (!isIdentifier(value, start, end)) return false;
            parts++;
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        return parts >= 2;
    }

    // The values go into Gradle files as written, so nothing that could leave a string
    bool isGradleSafe(const std::string& value, const std::string& extra) {
        if (value.empty()) return false;
        for (char c : value) {
            if (!std::isalnum(static_cast<unsigned char>(c)) && extra.find(c) == std::string::npos) return false;
        }
        return true;
    }

    // group:artifact:version, with what Gradle allows in versions and classifiers
    bool isDependency(const std::string& value) {
        return isGradleSafe(value, "._-:+@[](),") && std::count(value.begin(), value.end(), ':') >= 2;
    }

    bool isRepository(const std::string& value) {
        return value.rfind("https://", 0) == 0 && isGradleSafe(value, "._-:/~%?=&+@");
    }

    std::string toLower(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
        return value;
    }

    bool readStringList(const YAML::Node& node, const char* key, bool (*valid)(const std::string&),
                        std::vector<std::string>& out, std::string& error) {
        if (!node[key]) return true;
        if (!node[key].IsSequence()) {
            error = std::string("android.") + key + " must be a list";
            return false;
        }
        for (const auto& item : node[key]) {
            const std::string value = item.IsScalar() ? item.as<std::string>() : "";
            if (!valid(value)) {
                error = std::string("android.") + key + " has an invalid entry: \"" + value + "\"";
                return false;
            }
            if (std::find(out.begin(), out.end(), value) == out.end()) out.push_back(value);
        }
        return true;
    }

    editor::NativePluginInfo load(const fs::path& dir) {
        editor::NativePluginInfo plugin;
        plugin.dir = dir;

        std::error_code ec;
        plugin.hasAndroid = fs::is_directory(plugin.getAndroidDir(), ec);

        const std::string folderName = editor::FileUtils::pathToUtf8(dir.filename());

        YAML::Node root;
        try {
            std::ifstream file(dir / editor::NativePlugins::descriptorName);
            if (!file) throw YAML::BadFile(editor::FileUtils::pathToGenericUtf8(dir / editor::NativePlugins::descriptorName));
            root = YAML::Load(file);
        } catch (const YAML::Exception& e) {
            plugin.name = folderName;
            plugin.error = std::string("cannot be read: ") + e.what();
            return plugin;
        }

        try {
            if (root.IsMap() && root["name"] && root["name"].IsScalar()) {
                plugin.name = root["name"].as<std::string>();
            }
            if (!editor::NativePlugins::isNameValid(plugin.name)) {
                plugin.error = plugin.name.empty() ? "has no name" : "name must be letters, digits and underscores, starting with a letter";
                if (plugin.name.empty()) plugin.name = folderName;
                return plugin;
            }

            const YAML::Node android = root["android"];
            if (android && !android.IsMap() && !android.IsNull()) {
                plugin.error = "android must be a map";
                return plugin;
            }
            if (android) plugin.hasAndroid = true;

            plugin.androidNamespace = "org.doriaxengine.plugins." + toLower(plugin.name);
            if (android && android.IsMap()) {
                if (android["class"]) {
                    plugin.androidClass = android["class"].IsScalar() ? android["class"].as<std::string>() : "";
                    if (!isJavaName(plugin.androidClass)) {
                        plugin.error = "android.class must be a Java class with its package, like com.company.MyPlugin";
                        return plugin;
                    }
                }
                if (android["namespace"]) {
                    plugin.androidNamespace = android["namespace"].IsScalar() ? android["namespace"].as<std::string>() : "";
                    if (!isJavaName(plugin.androidNamespace)) {
                        plugin.error = "android.namespace must be a Java package, like com.company.myplugin";
                        return plugin;
                    }
                }
                if (android["minSdk"]) {
                    const int minSdk = android["minSdk"].as<int>();
                    if (minSdk < 1 || minSdk > 1000) {
                        plugin.error = "android.minSdk must be an Android API level";
                        return plugin;
                    }
                    plugin.androidMinSdk = static_cast<unsigned int>(minSdk);
                }
                if (!readStringList(android, "dependencies", isDependency, plugin.androidDependencies, plugin.error)) return plugin;
                if (!readStringList(android, "repositories", isRepository, plugin.androidRepositories, plugin.error)) return plugin;
            }
        } catch (const YAML::Exception& e) {
            plugin.error = std::string("has an invalid value: ") + e.what();
        }

        return plugin;
    }

    // Hidden folders, build output and source exports hold no plugins
    bool isSkippedDir(const fs::path& dir) {
        const fs::path name = dir.filename();
        std::error_code ec;
        return name.empty() || name.native()[0] == '.' || name == "build" || fs::is_regular_file(dir / "doriax.py", ec);
    }

}

fs::path editor::NativePluginInfo::getAndroidDir() const {
    return dir / NativePlugins::androidDirName;
}

bool editor::NativePlugins::isNameValid(const std::string& name) {
    return !name.empty() && name.size() <= 64 && std::isalpha(static_cast<unsigned char>(name[0]))
        && isIdentifier(name, 0, name.size());
}

bool editor::NativePlugins::isDescriptor(const fs::path& path) {
    return path.filename() == descriptorName;
}

bool editor::NativePlugins::isPlatformDir(const fs::path& path) {
    std::error_code ec;
    return path.filename() == androidDirName && fs::is_regular_file(path.parent_path() / descriptorName, ec);
}

std::vector<editor::NativePluginInfo> editor::NativePlugins::scan(const fs::path& projectPath) {
    std::vector<NativePluginInfo> plugins;

    std::error_code ec;
    if (projectPath.empty() || !fs::is_directory(projectPath, ec)) return plugins;

    if (fs::is_regular_file(projectPath / descriptorName, ec)) {
        plugins.push_back(load(projectPath));
    }

    auto it = fs::recursive_directory_iterator(projectPath, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_directory(ec)) continue;

        const fs::path& dir = it->path();
        if (isSkippedDir(dir) || isPlatformDir(dir)) {
            it.disable_recursion_pending();
            continue;
        }
        if (fs::is_regular_file(dir / descriptorName, ec)) {
            plugins.push_back(load(dir));
        }
    }

    std::sort(plugins.begin(), plugins.end(), [](const NativePluginInfo& a, const NativePluginInfo& b) {
        return (a.name != b.name) ? a.name < b.name : a.dir < b.dir;
    });

    // The name is how the game calls a plugin, so it can't repeat
    std::map<std::string, fs::path> names;
    for (NativePluginInfo& plugin : plugins) {
        if (!plugin.error.empty()) continue;
        auto [found, inserted] = names.emplace(plugin.name, plugin.dir);
        if (!inserted) {
            plugin.error = "has the name of the plugin in " + FileUtils::pathToGenericUtf8(fs::relative(found->second, projectPath, ec));
        }
    }

    return plugins;
}

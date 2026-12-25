// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "NativePlugins.h"

#include "EditorVersion.h"
#include "FileUtils.h"
#include "yaml-cpp/yaml.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <initializer_list>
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

    // Identifiers between separators, at least minParts of them
    bool isQualifiedName(const std::string& value, const std::string& separator, int minParts) {
        if (value.empty()) return false;
        size_t start = 0;
        int parts = 0;
        while (true) {
            const size_t next = value.find(separator, start);
            const size_t end = (next == std::string::npos) ? value.size() : next;
            if (!isIdentifier(value, start, end)) return false;
            parts++;
            if (next == std::string::npos) break;
            start = next + separator.size();
        }
        return parts >= minParts;
    }

    bool isJavaName(const std::string& value) {
        return isQualifiedName(value, ".", 2);
    }

    // An Objective-C class, or a Swift one with its module
    bool isAppleClassName(const std::string& value) {
        return isQualifiedName(value, ".", 1) && std::count(value.begin(), value.end(), '.') <= 1;
    }

    bool isCppClassName(const std::string& value) {
        return isQualifiedName(value, "::", 1);
    }

    bool isJavaScriptName(const std::string& value) {
        if (value.empty() || std::isdigit(static_cast<unsigned char>(value[0]))) return false;
        return std::all_of(value.begin(), value.end(), [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
        });
    }

    // Written into build files as is, so nothing that ends a string
    bool isPlain(const std::string& value, const std::string& extra) {
        if (value.empty()) return false;
        for (char c : value) {
            if (!std::isalnum(static_cast<unsigned char>(c)) && extra.find(c) == std::string::npos) return false;
        }
        return true;
    }

    // group:artifact:version, with what Gradle allows in versions and classifiers
    bool isDependency(const std::string& value) {
        return isPlain(value, "._-:+@[](),") && std::count(value.begin(), value.end(), ':') >= 2;
    }

    bool isRepository(const std::string& value) {
        return value.rfind("https://", 0) == 0 && isPlain(value, "._-:/~%?=&+@");
    }

    bool isFrameworkName(const std::string& value) {
        return isPlain(value, "_+-.");
    }

    bool isProductName(const std::string& value) {
        return isPlain(value, "_-.");
    }

    // One to three numbers, as Swift package versions are compared
    bool isVersion(const std::string& value) {
        if (value.empty() || value.front() == '.' || value.back() == '.' || value.find("..") != std::string::npos) return false;
        return isPlain(value, ".") && std::count(value.begin(), value.end(), '.') <= 2
            && std::all_of(value.begin(), value.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '.'; });
    }

    // 1.2.0 as numbers, the missing ones as zero
    std::vector<long> versionNumbers(const std::string& value) {
        std::vector<long> numbers(3, 0);
        size_t index = 0;
        for (char c : value) {
            if (c == '.') index++;
            else if (index < numbers.size() && numbers[index] < 100000000) numbers[index] = numbers[index] * 10 + (c - '0');
        }
        return numbers;
    }

    // Inside its folder: relative, without ..
    bool isInnerPath(const std::string& value) {
        if (value.empty()) return false;
        const fs::path path = editor::FileUtils::pathFromUtf8(value);
        if (path.is_absolute() || path.has_root_name()) return false;
        for (const fs::path& part : path) {
            if (part == "..") return false;
        }
        return true;
    }

    std::string toLower(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return std::tolower(c); });
        return value;
    }

    std::string scalar(const YAML::Node& node) {
        return (node && node.IsScalar()) ? node.Scalar() : std::string();
    }

    // Windows finds Cpp as cpp; Linux and exported builds don't
    std::string findMiscasedPartDir(const fs::path& dir) {
        static const char* const parts[] = {editor::NativePlugins::androidDirName, editor::NativePlugins::iosDirName,
            editor::NativePlugins::macosDirName, editor::NativePlugins::webDirName, editor::NativePlugins::cppDirName,
            editor::NativePlugins::editorDirName, editor::NativePlugins::luaDirName};
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_directory(ec)) continue;
            const std::string name = editor::FileUtils::pathToUtf8(it->path().filename());
            for (const char* part : parts) {
                if (name != part && toLower(name) == part) return name;
            }
        }
        return std::string();
    }

    // Keeps the first error, the one the descriptor shows first
    struct Reader {
        std::string& error;
        std::vector<std::string>& warnings;

        bool fail(const std::string& message) {
            if (error.empty()) error = message;
            return false;
        }

        // A key nothing reads, as a misspelled one, would leave its setting out unseen
        void keys(const YAML::Node& node, const std::string& prefix, std::initializer_list<const char*> known) {
            if (!node || !node.IsMap()) return;
            for (const auto& entry : node) {
                const std::string key = scalar(entry.first);
                if (std::none_of(known.begin(), known.end(), [&](const char* name) { return key == name; })) {
                    warnings.push_back("ignores " + prefix + key + ", which is not one of its keys");
                }
            }
        }

        bool section(const YAML::Node& node, const std::string& name) {
            if (node && !node.IsMap() && !node.IsNull()) return fail(name + " must be a map");
            return true;
        }

        bool list(const YAML::Node& node, const std::string& key, bool (*valid)(const std::string&),
                  std::vector<std::string>& out) {
            if (!node) return true;
            if (!node.IsSequence()) return fail(key + " must be a list");
            for (const auto& item : node) {
                const std::string value = scalar(item);
                if (!valid(value)) return fail(key + " has an invalid entry: \"" + value + "\"");
                if (std::find(out.begin(), out.end(), value) == out.end()) out.push_back(value);
            }
            return true;
        }
    };

    bool isPlistInteger(const std::string& text) {
        size_t start = (!text.empty() && (text[0] == '-' || text[0] == '+')) ? 1 : 0;
        return start < text.size() && text.size() - start <= 18
            && std::all_of(text.begin() + start, text.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
    }

    bool isPlistReal(const std::string& text) {
        if (text.empty() || text.find_first_not_of("+-.0123456789eE") != std::string::npos) return false;
        try {
            size_t used = 0;
            (void)std::stod(text, &used);
            return used == text.size();
        } catch (...) {
            return false;
        }
    }

    // Quoted text is a string; plain text can also be a boolean or a number
    bool readPlistValue(const YAML::Node& node, editor::PluginPlistValue& value, int depth) {
        using Type = editor::PluginPlistValue::Type;
        if (depth > 16) return false;
        if (node.IsSequence()) {
            value.type = Type::Array;
            for (const auto& item : node) {
                editor::PluginPlistValue itemValue;
                if (!readPlistValue(item, itemValue, depth + 1)) return false;
                value.items.push_back(itemValue);
            }
            return true;
        }
        if (node.IsMap()) {
            value.type = Type::Dictionary;
            for (const auto& entry : node) {
                editor::PluginPlistValue itemValue;
                if (!entry.first.IsScalar() || !readPlistValue(entry.second, itemValue, depth + 1)) return false;
                value.keys.push_back(entry.first.Scalar());
                value.items.push_back(itemValue);
            }
            return true;
        }
        if (!node.IsScalar()) return false;

        value.text = node.Scalar();
        value.type = Type::String;
        if (node.Tag() == "?") {
            if (value.text == "true" || value.text == "false") value.type = Type::Boolean;
            else if (isPlistInteger(value.text)) value.type = Type::Integer;
            else if (isPlistReal(value.text)) value.type = Type::Real;
        }
        return true;
    }

    bool readApplePart(const YAML::Node& node, const std::string& key, const fs::path& partDir,
                       editor::PluginApplePart& part, Reader& reader) {
        std::error_code ec;
        part.present = fs::is_directory(partDir, ec) || node;
        if (!reader.section(node, key) || !node || !node.IsMap()) return reader.error.empty();
        reader.keys(node, key + ".", {"class", "frameworks", "embed", "packages", "plist"});

        if (node["class"]) {
            part.className = scalar(node["class"]);
            if (!isAppleClassName(part.className)) {
                return reader.fail(key + ".class must be an Objective-C class, or a Swift one as Module.Class");
            }
        }

        std::vector<std::string> frameworks;
        if (!reader.list(node["frameworks"], key + ".frameworks", isFrameworkName, frameworks)) return false;
        for (std::string framework : frameworks) {
            const std::string suffix = ".framework";
            if (framework.size() > suffix.size() && framework.compare(framework.size() - suffix.size(), suffix.size(), suffix) == 0) {
                framework.resize(framework.size() - suffix.size());
            }
            if (std::find(part.frameworks.begin(), part.frameworks.end(), framework) == part.frameworks.end()) {
                part.frameworks.push_back(framework);
            }
        }

        if (!reader.list(node["embed"], key + ".embed", [](const std::string& value) {
                return isInnerPath(value) && isPlain(value, "_+-./ ");
            }, part.embed)) return false;
        for (std::string& embed : part.embed) {
            // ./Frameworks//A.xcframework/ is Frameworks/A.xcframework
            embed = editor::FileUtils::pathToGenericUtf8(editor::FileUtils::pathFromUtf8(embed).lexically_normal());
            while (embed.size() > 1 && embed.back() == '/') embed.pop_back();
            const fs::path bundle = editor::FileUtils::pathFromUtf8(embed);
            if (bundle.extension() != ".framework" && bundle.extension() != ".xcframework") {
                return reader.fail(key + ".embed takes .framework and .xcframework folders: \"" + embed + "\"");
            }
            if (!fs::is_directory(partDir / bundle, ec)) {
                return reader.fail(key + ".embed names " + embed + ", which is not in the " + key + " folder");
            }
        }

        const YAML::Node packages = node["packages"];
        if (packages && !packages.IsSequence()) return reader.fail(key + ".packages must be a list");
        for (const auto& item : packages ? packages : YAML::Node(YAML::NodeType::Sequence)) {
            if (!item.IsMap()) return reader.fail(key + ".packages takes maps with url, version and products");
            reader.keys(item, key + ".packages.", {"url", "version", "products"});
            editor::PluginSwiftPackage package;
            package.url = scalar(item["url"]);
            package.version = scalar(item["version"]);
            if (!isRepository(package.url)) return reader.fail(key + ".packages has an invalid url: \"" + package.url + "\"");
            if (!isVersion(package.version)) {
                return reader.fail(key + ".packages needs a version like 1.2.0 for " + package.url);
            }
            if (!reader.list(item["products"], key + ".packages products", isProductName, package.products)) return false;
            if (package.products.empty()) return reader.fail(key + ".packages names no products of " + package.url);
            part.packages.push_back(package);
        }

        const YAML::Node plist = node["plist"];
        if (plist && !plist.IsMap()) return reader.fail(key + ".plist must be a map of Info.plist keys");
        // The export writes these itself
        static const std::set<std::string> reserved = {"CFBundleIdentifier", "CFBundleShortVersionString", "CFBundleVersion",
            "CFBundleDisplayName", "CFBundleName", "CFBundleExecutable", "CFBundlePackageType", "DoriaxPlugins"};
        for (const auto& entry : plist ? plist : YAML::Node(YAML::NodeType::Map)) {
            const std::string plistKey = scalar(entry.first);
            if (plistKey.empty()) return reader.fail(key + ".plist has an empty key");
            if (reserved.count(plistKey)) return reader.fail(key + ".plist cannot set " + plistKey + ", which the export writes");
            editor::PluginPlistValue value;
            if (!readPlistValue(entry.second, value, 0)) {
                return reader.fail(key + ".plist " + plistKey + " must be a string, boolean, number, list or map");
            }
            part.plist.emplace_back(plistKey, value);
        }
        return true;
    }

    editor::NativePluginInfo load(const fs::path& dir) {
        editor::NativePluginInfo plugin;
        plugin.dir = dir;

        std::error_code ec;
        plugin.hasAndroid = fs::is_directory(plugin.getAndroidDir(), ec);
        plugin.hasWeb = fs::is_directory(plugin.getWebDir(), ec);
        plugin.hasCpp = fs::is_directory(plugin.getCppDir(), ec);
        plugin.hasEditor = fs::is_directory(plugin.getEditorDir(), ec);
        plugin.hasLua = fs::is_directory(plugin.getLuaDir(), ec);

        const std::string folderName = editor::FileUtils::pathToUtf8(dir.filename());
        Reader reader{plugin.error, plugin.warnings};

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
            // lua and editor parts are their folders alone
            reader.keys(root, "", {"name", "version", "minDoriax", "android", "ios", "macos", "web", "cpp"});
            if (root["version"]) {
                plugin.version = scalar(root["version"]);
                if (!isVersion(plugin.version)) {
                    reader.fail("version must be like 1.2.0");
                    return plugin;
                }
            }
            if (root["minDoriax"]) {
                const std::string minDoriax = scalar(root["minDoriax"]);
                if (!isVersion(minDoriax)) {
                    reader.fail("minDoriax must be like 0.9 or 1.2.0");
                    return plugin;
                }
                if (!editor::NativePlugins::meetsMinVersion(DORIAX_EDITOR_VERSION, minDoriax)) {
                    reader.fail("asks for Doriax " + minDoriax + " or later, and this is " DORIAX_EDITOR_VERSION);
                    return plugin;
                }
            }
            const std::string miscased = findMiscasedPartDir(dir);
            if (!miscased.empty()) {
                reader.fail("the " + miscased + " folder must be named " + toLower(miscased));
                return plugin;
            }

            const YAML::Node android = root["android"];
            if (!reader.section(android, "android")) return plugin;
            if (android) plugin.hasAndroid = true;

            plugin.androidNamespace = "org.doriaxengine.plugins." + toLower(plugin.name);
            reader.keys(android, "android.", {"class", "namespace", "minSdk", "dependencies", "repositories"});
            if (android && android.IsMap()) {
                if (android["class"]) {
                    plugin.androidClass = scalar(android["class"]);
                    if (!isJavaName(plugin.androidClass)) {
                        reader.fail("android.class must be a Java class with its package, like com.company.MyPlugin");
                        return plugin;
                    }
                }
                if (android["namespace"]) {
                    plugin.androidNamespace = scalar(android["namespace"]);
                    if (!isJavaName(plugin.androidNamespace)) {
                        reader.fail("android.namespace must be a Java package, like com.company.myplugin");
                        return plugin;
                    }
                }
                if (android["minSdk"]) {
                    const std::string text = scalar(android["minSdk"]);
                    const bool number = !text.empty() && text.size() <= 4
                        && std::all_of(text.begin(), text.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
                    const int minSdk = number ? std::stoi(text) : 0;
                    if (minSdk < 1 || minSdk > 1000) {
                        reader.fail("android.minSdk must be an Android API level");
                        return plugin;
                    }
                    plugin.androidMinSdk = static_cast<unsigned int>(minSdk);
                }
                if (!reader.list(android["dependencies"], "android.dependencies", isDependency, plugin.androidDependencies)) return plugin;
                if (!reader.list(android["repositories"], "android.repositories", isRepository, plugin.androidRepositories)) return plugin;
            }

            if (!readApplePart(root["ios"], "ios", plugin.getIOSDir(), plugin.ios, reader)) return plugin;
            if (!readApplePart(root["macos"], "macos", plugin.getMacOSDir(), plugin.macos, reader)) return plugin;

            const YAML::Node web = root["web"];
            if (!reader.section(web, "web")) return plugin;
            if (web) plugin.hasWeb = true;
            reader.keys(web, "web.", {"class"});
            if (web && web.IsMap() && web["class"]) {
                plugin.webClass = scalar(web["class"]);
                if (!isJavaScriptName(plugin.webClass)) {
                    reader.fail("web.class must be a JavaScript class name");
                    return plugin;
                }
            }

            const YAML::Node cpp = root["cpp"];
            if (!reader.section(cpp, "cpp")) return plugin;
            if (cpp) plugin.hasCpp = true;
            reader.keys(cpp, "cpp.", {"class", "header", "platforms"});
            if (cpp && cpp.IsMap()) {
                if (cpp["class"]) {
                    plugin.cppClass = scalar(cpp["class"]);
                    if (!isCppClassName(plugin.cppClass)) {
                        reader.fail("cpp.class must be a C++ class, like MyPlugin or company::MyPlugin");
                        return plugin;
                    }
                    const size_t colons = plugin.cppClass.rfind("::");
                    plugin.cppHeader = (colons == std::string::npos ? plugin.cppClass : plugin.cppClass.substr(colons + 2)) + ".h";
                }
                if (cpp["header"]) {
                    plugin.cppHeader = scalar(cpp["header"]);
                    if (plugin.cppClass.empty() || !isInnerPath(plugin.cppHeader)) {
                        reader.fail("cpp.header must be a path in the cpp folder, with cpp.class");
                        return plugin;
                    }
                }
                if (!plugin.cppClass.empty() && !fs::is_regular_file(plugin.getCppDir() / editor::FileUtils::pathFromUtf8(plugin.cppHeader), ec)) {
                    reader.fail("cpp.header " + plugin.cppHeader + " is not in the cpp folder");
                    return plugin;
                }
                std::vector<std::string> platforms;
                if (!reader.list(cpp["platforms"], "cpp.platforms", [](const std::string& value) {
                        const auto& known = editor::NativePlugins::getPlatforms();
                        return std::find(known.begin(), known.end(), value) != known.end();
                    }, platforms)) {
                    plugin.error += "; it takes windows, linux, macos, ios, android and web";
                    return plugin;
                }
                plugin.cppPlatforms.insert(platforms.begin(), platforms.end());
                if (cpp["platforms"] && plugin.cppPlatforms.empty()) {
                    reader.fail("cpp.platforms is empty");
                    return plugin;
                }
            }

            if (plugin.hasEditor && !fs::is_regular_file(plugin.getEditorDir() / editor::NativePlugins::editorScriptName, ec)
                    && editor::NativePlugins::listFiles(plugin.getEditorDir(), editor::NativePlugins::getSourceExtensions()).empty()) {
                reader.fail(std::string("the editor folder has no ") + editor::NativePlugins::editorScriptName + " and no C++ sources");
                return plugin;
            }
        } catch (const YAML::Exception& e) {
            reader.fail(std::string("has an invalid value: ") + e.what());
        }

        return plugin;
    }

    // Hidden folders, build output and source exports hold no plugins
    bool isSkippedDir(const fs::path& dir) {
        const fs::path name = dir.filename();
        std::error_code ec;
        return name.empty() || name.native()[0] == '.' || name == "build" || fs::is_regular_file(dir / "doriax.py", ec);
    }

    // The plugins in folder and below; skip is left out, like the project
    void scanFolder(const fs::path& folder, const fs::path& skip, std::vector<editor::NativePluginInfo>& plugins) {
        const fs::path root = folder.has_filename() ? folder : folder.parent_path();
        std::error_code ec;
        if (!skip.empty() && fs::equivalent(root, skip, ec)) return;
        if (fs::is_regular_file(root / editor::NativePlugins::descriptorName, ec)) {
            plugins.push_back(load(root));
        }
        auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
        for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_directory(ec)) continue;

            const fs::path& dir = it->path();
            std::error_code equalEc;
            if (isSkippedDir(dir) || editor::NativePlugins::isPartDir(dir) || (!skip.empty() && fs::equivalent(dir, skip, equalEc))) {
                it.disable_recursion_pending();
                continue;
            }
            if (fs::is_regular_file(dir / editor::NativePlugins::descriptorName, ec)) {
                plugins.push_back(load(dir));
            }
        }
    }

}

fs::path editor::NativePluginInfo::getAndroidDir() const {
    return dir / NativePlugins::androidDirName;
}

fs::path editor::NativePluginInfo::getIOSDir() const {
    return dir / NativePlugins::iosDirName;
}

fs::path editor::NativePluginInfo::getMacOSDir() const {
    return dir / NativePlugins::macosDirName;
}

fs::path editor::NativePluginInfo::getWebDir() const {
    return dir / NativePlugins::webDirName;
}

fs::path editor::NativePluginInfo::getCppDir() const {
    return dir / NativePlugins::cppDirName;
}

fs::path editor::NativePluginInfo::getEditorDir() const {
    return dir / NativePlugins::editorDirName;
}

fs::path editor::NativePluginInfo::getLuaDir() const {
    return dir / NativePlugins::luaDirName;
}

bool editor::NativePluginInfo::isEditorTool() const {
    return hasEditor && !hasAndroid && !ios.present && !macos.present && !hasWeb && !hasCpp && !hasLua;
}

bool editor::NativePluginInfo::buildsCppFor(const std::string& platform) const {
    return hasCpp && (cppPlatforms.empty() || cppPlatforms.count(platform) > 0);
}

const std::vector<std::string>& editor::NativePlugins::getPlatforms() {
    static const std::vector<std::string> platforms = {"windows", "linux", "macos", "ios", "android", "web"};
    return platforms;
}

std::string editor::NativePlugins::getHostPlatform() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

bool editor::NativePlugins::isNameValid(const std::string& name) {
    return !name.empty() && name.size() <= 64 && std::isalpha(static_cast<unsigned char>(name[0]))
        && isIdentifier(name, 0, name.size());
}

// Only a release like v0.9.1 is compared; development builds run every plugin
bool editor::NativePlugins::meetsMinVersion(const std::string& editorVersion, const std::string& minVersion) {
    const std::string release = (!editorVersion.empty() && editorVersion[0] == 'v') ? editorVersion.substr(1) : editorVersion;
    if (!isVersion(release) || !isVersion(minVersion)) return true;
    return versionNumbers(release) >= versionNumbers(minVersion);
}

bool editor::NativePlugins::isDescriptor(const fs::path& path) {
    return path.filename() == descriptorName;
}

bool editor::NativePlugins::isPartDir(const fs::path& path) {
    const fs::path name = path.filename();
    if (name != androidDirName && name != iosDirName && name != macosDirName && name != webDirName
            && name != cppDirName && name != editorDirName && name != luaDirName) {
        return false;
    }
    std::error_code ec;
    return fs::is_regular_file(path.parent_path() / descriptorName, ec);
}

std::string editor::NativePlugins::getPreprocessorCondition(const std::set<std::string>& platforms) {
    if (platforms.empty() || platforms.size() == getPlatforms().size()) return "1";

    static const std::map<std::string, std::string> conditions = {
        {"windows", "defined(_WIN32)"},
        {"linux", "((defined(__linux__) || defined(__FreeBSD__)) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__))"},
        {"macos", "(defined(__APPLE__) && !TARGET_OS_IPHONE)"},
        {"ios", "(defined(__APPLE__) && TARGET_OS_IPHONE)"},
        {"android", "defined(__ANDROID__)"},
        {"web", "defined(__EMSCRIPTEN__)"}};
    std::string condition;
    for (const std::string& platform : platforms) {
        if (!condition.empty()) condition += " || ";
        condition += conditions.at(platform);
    }
    return condition;
}

std::string editor::NativePlugins::getCMakeCondition(const std::set<std::string>& platforms) {
    if (platforms.empty() || platforms.size() == getPlatforms().size()) return "TRUE";

    static const std::map<std::string, std::string> systems = {
        {"windows", "Windows"}, {"linux", "Linux|FreeBSD"}, {"macos", "Darwin"},
        {"ios", "iOS"}, {"android", "Android"}, {"web", "Emscripten"}};
    std::string names;
    for (const std::string& platform : platforms) {
        if (!names.empty()) names += "|";
        names += systems.at(platform);
    }
    return "CMAKE_SYSTEM_NAME MATCHES \"^(" + names + ")$\"";
}

const std::set<std::string>& editor::NativePlugins::getSourceExtensions() {
    static const std::set<std::string> extensions = {".c", ".cc", ".cpp", ".cxx"};
    return extensions;
}

std::vector<fs::path> editor::NativePlugins::listFiles(const fs::path& dir, const std::set<std::string>& extensions) {
    std::vector<fs::path> files;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return files;

    auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::path name = it->path().filename();
        if (name.empty() || name.native()[0] == '.') {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        if (extensions.empty() || extensions.count(toLower(FileUtils::pathToUtf8(it->path().extension())))) {
            files.push_back(it->path().lexically_relative(dir));
        }
    }
    std::sort(files.begin(), files.end(), [](const fs::path& a, const fs::path& b) {
        return a.generic_string() < b.generic_string();
    });
    return files;
}

fs::path editor::NativePlugins::getProjectRelativePath(const fs::path& path, const fs::path& projectPath) {
    const fs::path relative = path.lexically_relative(projectPath);
    return relative.empty() ? path : relative;
}

std::vector<editor::NativePluginInfo> editor::NativePlugins::scan(const fs::path& projectPath, const std::vector<fs::path>& libraryFolders,
                                                                  std::vector<std::string>* folderErrors) {
    if (folderErrors) folderErrors->assign(libraryFolders.size(), std::string());

    // in path order, whatever order the disk lists them in
    auto sortByDir = [](std::vector<NativePluginInfo>& plugins) {
        std::sort(plugins.begin(), plugins.end(), [](const NativePluginInfo& a, const NativePluginInfo& b) {
            return a.dir < b.dir;
        });
    };
    // Scripts call plugins by name, so it can't repeat, in any case;
    // the first valid one keeps it, and comes first of that name
    auto checkNames = [&](std::vector<NativePluginInfo>& plugins) {
        std::stable_sort(plugins.begin(), plugins.end(), [](const NativePluginInfo& a, const NativePluginInfo& b) {
            const std::string aName = toLower(a.name), bName = toLower(b.name);
            return (aName != bName) ? aName < bName : a.error.empty() && !b.error.empty();
        });
        std::map<std::string, const NativePluginInfo*> names;
        for (NativePluginInfo& plugin : plugins) {
            if (!plugin.error.empty()) continue;
            auto [found, inserted] = names.emplace(toLower(plugin.name), &plugin);
            if (!inserted) {
                const NativePluginInfo& first = *found->second;
                const fs::path other = plugin.library ? first.dir : getProjectRelativePath(first.dir, projectPath);
                plugin.error = "has the name of the plugin in " + FileUtils::pathToGenericUtf8(other)
                    + (first.name == plugin.name ? "" : ", ignoring letter case");
            }
        }
    };

    std::vector<NativePluginInfo> plugins;
    std::error_code ec;
    if (!projectPath.empty() && fs::is_directory(projectPath, ec)) {
        scanFolder(projectPath, fs::path(), plugins);
        sortByDir(plugins);
        checkNames(plugins);
    }

    // a folder reached twice, as through overlapping folders, counts once
    std::set<fs::path> seen;
    auto firstVisit = [&](const fs::path& dir) {
        std::error_code canonicalEc;
        const fs::path canonical = fs::weakly_canonical(dir, canonicalEc);
        return seen.insert(canonicalEc ? dir.lexically_normal() : canonical).second;
    };
    for (const NativePluginInfo& plugin : plugins) firstVisit(plugin.dir);

    // an earlier folder wins a name, the library folder first
    std::vector<NativePluginInfo> library;
    for (size_t i = 0; i < libraryFolders.size(); i++) {
        const fs::path& folder = libraryFolders[i];
        if (!fs::is_directory(folder, ec)) {
            if (folderErrors) (*folderErrors)[i] = "was not found";
            continue;
        }
        // the project, inside a library folder, has its plugins already
        std::vector<NativePluginInfo> found;
        scanFolder(folder, projectPath, found);
        sortByDir(found);
        for (NativePluginInfo& plugin : found) {
            if (firstVisit(plugin.dir)) library.push_back(std::move(plugin));
        }
    }
    for (NativePluginInfo& plugin : library) plugin.library = true;
    checkNames(library);

    plugins.insert(plugins.end(), library.begin(), library.end());
    return plugins;
}

std::vector<editor::NativePluginInfo> editor::NativePlugins::select(const std::vector<NativePluginInfo>& plugins, const std::set<std::string>& disabled,
                                                                    const std::map<std::string, std::string>& libraryPlugins,
                                                                    std::vector<std::string>* missing) {
    std::vector<NativePluginInfo> selected;
    std::set<std::string> projectNames;
    for (const NativePluginInfo& plugin : plugins) {
        if (plugin.library) continue;
        projectNames.insert(toLower(plugin.name));
        if (!disabled.count(plugin.name)) selected.push_back(plugin);
    }

    std::set<std::string> found, taken;
    for (const NativePluginInfo& plugin : plugins) {
        if (!plugin.library || projectNames.count(toLower(plugin.name))) continue;
        // the library's first of a name is the one used
        if (!taken.insert(toLower(plugin.name)).second) continue;
        found.insert(plugin.name);
        // nothing of an editor tool ships, so it runs in every project
        if (libraryPlugins.count(plugin.name) || (plugin.error.empty() && plugin.isEditorTool() && !disabled.count(plugin.name))) {
            selected.push_back(plugin);
        }
    }

    if (missing) {
        missing->clear();
        for (const auto& [name, version] : libraryPlugins) {
            if (!found.count(name) && !projectNames.count(toLower(name))) missing->push_back(name);
        }
    }
    return selected;
}

std::string editor::NativePlugins::getPartNames(const NativePluginInfo& plugin) {
    std::string text;
    auto add = [&](bool present, const char* part) {
        if (!present) return;
        if (!text.empty()) text += " \xc2\xb7 ";
        text += part;
    };
    add(plugin.hasAndroid, "Android");
    add(plugin.ios.present, "iOS");
    add(plugin.macos.present, "macOS");
    add(plugin.hasWeb, "Web");
    add(plugin.hasCpp, "C++");
    add(plugin.hasLua, "Lua");
    add(plugin.hasEditor, "Editor");
    return text.empty() ? "No parts" : text;
}

std::string editor::NativePlugins::getHeaderInclude(const NativePluginInfo& plugin, const fs::path& projectPath) {
    const fs::path header = plugin.getCppDir() / FileUtils::pathFromUtf8(plugin.cppHeader);
    // absolute for the library's: .doriax belongs to this computer
    return FileUtils::pathToGenericUtf8(plugin.library ? header : getProjectRelativePath(header, projectPath));
}

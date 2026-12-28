// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "PluginImports.h"

#include "util/FileUtils.h"
#include "ai/AiTypes.h"

#include <algorithm>
#include <fstream>

using namespace doriax;

namespace fs = std::filesystem;
using Json = editor::ai::Json;

namespace {

    fs::path getRecordPath(const fs::path& projectPath) {
        return projectPath / ".doriax" / "plugin-imports.json";
    }

}

namespace {

    // The record is a project file, which may come from anyone:
    // nothing in it names a place outside the folders it is about
    bool isInnerPath(const std::string& text) {
        const fs::path path = editor::FileUtils::pathFromUtf8(text);
        if (text.empty() || path.is_absolute() || path.has_root_name() || text.find('\\') != std::string::npos) return false;
        for (const fs::path& part : path) {
            if (part == ".." || part == ".") return false;
        }
        return true;
    }

    bool isFileName(const std::string& text) {
        return isInnerPath(text) && text.find('/') == std::string::npos;
    }

    std::string textOf(const Json& entry, const char* key) {
        const auto found = entry.find(key);
        return found != entry.end() && found->is_string() ? found->get<std::string>() : std::string();
    }

}

editor::PluginImports::Record editor::PluginImports::read(const fs::path& projectPath) {
    Record record;
    std::ifstream in(getRecordPath(projectPath), std::ios::binary);
    if (!in) return record;
    const Json json = Json::parse(in, nullptr, false);
    if (!json.is_object()) return record;
    const auto imports = json.find("imports");
    if (imports != json.end() && imports->is_object()) {
        for (auto it = imports->begin(); it != imports->end(); ++it) {
            if (!it.value().is_object() || !isInnerPath(it.key())) continue;
            const Json& entry = it.value();
            Stamp stamp;
            stamp.plugin = textOf(entry, "plugin");
            stamp.version = textOf(entry, "version");
            stamp.hash = textOf(entry, "hash");
            const auto time = entry.find("time");
            if (time != entry.end() && time->is_number_integer()) stamp.time = time->get<long long>();
            const auto shipSource = entry.find("shipSource");
            stamp.shipSource = shipSource != entry.end() && shipSource->is_boolean() && shipSource->get<bool>();
            const auto files = entry.find("files");
            bool valid = true;
            if (files != entry.end() && files->is_array()) {
                stamp.listed = true;
                for (const Json& file : *files) {
                    if (!file.is_string() || !isFileName(file.get<std::string>())) {
                        valid = false;
                        break;
                    }
                    stamp.files.push_back(file.get<std::string>());
                }
            }
            if (valid) record.imports[it.key()] = stamp;
        }
    }
    const auto thumbnails = json.find("thumbnails");
    if (thumbnails != json.end() && thumbnails->is_object()) {
        for (auto it = thumbnails->begin(); it != thumbnails->end(); ++it) {
            if (it.value().is_string() && isInnerPath(it.key()) && isInnerPath(it.value().get<std::string>())) {
                record.thumbnails[it.key()] = it.value().get<std::string>();
            }
        }
    }
    const auto scripts = json.find("scripts");
    if (scripts != json.end() && scripts->is_object()) {
        for (const auto& [plugin, targets] : scripts->items()) {
            if (!isFileName(plugin) || !targets.is_object()) continue;
            for (const auto& [extension, target] : targets.items()) {
                if (target.is_string()) record.scripts[plugin][extension] = target.get<std::string>();
            }
        }
    }
    return record;
}

bool editor::PluginImports::write(const fs::path& projectPath, const Record& record) {
    const fs::path path = getRecordPath(projectPath);
    std::error_code ec;
    if (record.imports.empty() && record.thumbnails.empty() && record.scripts.empty()) {
        fs::remove(path, ec);
        return !ec;
    }
    Json json = Json::object();
    Json imports = Json::object();
    for (const auto& [asset, stamp] : record.imports) {
        imports[asset] = {{"plugin", stamp.plugin}, {"version", stamp.version}, {"time", stamp.time}, {"hash", stamp.hash}, {"files", stamp.files}, {"shipSource", stamp.shipSource}};
    }
    json["imports"] = imports;
    Json thumbnails = Json::object();
    for (const auto& [asset, image] : record.thumbnails) thumbnails[asset] = image;
    json["thumbnails"] = thumbnails;
    json["scripts"] = record.scripts;
    fs::create_directories(path.parent_path(), ec);
    // replaced at once: an export reads it from another thread
    return FileUtils::writeFileReplacing(path, json.dump(4, ' ', false, Json::error_handler_t::replace) + "\n");
}

std::vector<fs::path> editor::PluginImports::listOutputs(const fs::path& importPath, const std::string& asset, const Record& record) {
    std::vector<fs::path> outputs;
    const fs::path assetPath = FileUtils::pathFromUtf8(asset);
    const auto found = record.imports.find(asset);
    if (found != record.imports.end() && found->second.listed) {
        const fs::path folder = (importPath / assetPath).parent_path();
        for (const std::string& file : found->second.files) outputs.push_back(folder / FileUtils::pathFromUtf8(file));
        return outputs;
    }
    const fs::path source = importPath / assetPath;
    const std::string prefix = FileUtils::pathToUtf8(assetPath.filename()) + ".";
    std::vector<std::string> longer;
    for (const auto& [other, stamp] : record.imports) {
        const fs::path otherPath = FileUtils::pathFromUtf8(other);
        const std::string name = FileUtils::pathToUtf8(otherPath.filename());
        if (otherPath.parent_path() == assetPath.parent_path() && name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0) {
            longer.push_back(name + ".");
        }
    }
    std::error_code ec;
    for (fs::directory_iterator it(source.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fileEc;
        if (!it->is_regular_file(fileEc)) continue;
        const std::string name = FileUtils::pathToUtf8(it->path().filename());
        if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) continue;
        const bool another = std::any_of(longer.begin(), longer.end(), [&name](const std::string& other) {
            return name.compare(0, other.size(), other) == 0;
        });
        if (!another) outputs.push_back(it->path());
    }
    return outputs;
}

bool editor::PluginImports::hasOutputs(const fs::path& importPath, const std::string& asset, const Stamp& stamp) {
    const fs::path folder = (importPath / FileUtils::pathFromUtf8(asset)).parent_path();
    std::error_code ec;
    return std::all_of(stamp.files.begin(), stamp.files.end(), [&](const std::string& file) {
        return fs::is_regular_file(fs::symlink_status(folder / FileUtils::pathFromUtf8(file), ec));
    });
}

void editor::PluginImports::removeOutputs(const fs::path& importPath, const std::string& asset, const Record& record) {
    std::error_code ec;
    for (const fs::path& output : listOutputs(importPath, asset, record)) fs::remove(output, ec);
    fs::path folder = (importPath / FileUtils::pathFromUtf8(asset)).parent_path();
    const fs::path root = importPath.lexically_normal();
    while (folder.lexically_normal() != root && FileUtils::isWithin(folder, root)
            && fs::is_empty(folder, ec) && !ec) {
        fs::remove(folder, ec);
        folder = folder.parent_path();
    }
}

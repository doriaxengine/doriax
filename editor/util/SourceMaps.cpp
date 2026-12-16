// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "SourceMaps.h"

#include "util/FileUtils.h"

#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>

using namespace doriax;
namespace fs = std::filesystem;

namespace {

    int base64Value(char c) {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    }

    bool readVlq(const std::string& text, size_t& at, int& value) {
        long long result = 0;
        int shift = 0;
        while (at < text.size() && shift <= 30) {
            const int digit = base64Value(text[at++]);
            if (digit < 0) return false;
            result += static_cast<long long>(digit & 31) << shift;
            if (!(digit & 32)) {
                value = static_cast<int>((result & 1) ? -(result >> 1) : (result >> 1));
                return true;
            }
            shift += 5;
        }
        return false;
    }

    std::string decodeBase64(const std::string& text) {
        std::string out;
        int bits = 0;
        int buffer = 0;
        for (char c : text) {
            const int value = base64Value(c);
            if (value < 0) continue;
            buffer = (buffer << 6) | value;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
            }
        }
        return out;
    }

    bool readFile(const fs::path& file, std::string& text) {
        std::ifstream stream(file, std::ios::binary);
        if (!stream) return false;
        std::stringstream buffer;
        buffer << stream.rdbuf();
        text = buffer.str();
        return true;
    }

    bool endsWith(const std::string& text, const std::string& end) {
        return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
    }

    fs::path pathFromUrl(std::string url) {
        const bool fileUrl = url.rfind("file://", 0) == 0;
        if (fileUrl) url.erase(0, 7);
        std::string decoded;
        for (size_t i = 0; i < url.size(); i++) {
            const int high = i + 2 < url.size() && url[i] == '%' ? std::isxdigit(static_cast<unsigned char>(url[i + 1])) : 0;
            if (high && std::isxdigit(static_cast<unsigned char>(url[i + 2]))) {
                decoded.push_back(static_cast<char>(std::stoi(url.substr(i + 1, 2), nullptr, 16)));
                i += 2;
            } else {
                decoded.push_back(url[i]);
            }
        }
        // file:///C:/ on Windows
        if (fileUrl && decoded.size() > 2 && decoded[0] == '/' && decoded[2] == ':') decoded.erase(0, 1);
        return editor::FileUtils::pathFromUtf8(decoded);
    }

    std::string mapUrl(const fs::path& script) {
        std::ifstream stream(script, std::ios::binary | std::ios::ate);
        if (!stream) return "";
        std::streamoff position = stream.tellg();
        // the last line, from its end back
        std::vector<std::string> parts;
        bool found = false;
        size_t start = 0;
        while (position > 0) {
            const std::streamoff size = std::min<std::streamoff>(position, 4096);
            position -= size;
            std::string part(static_cast<size_t>(size), '\0');
            stream.seekg(position);
            stream.read(&part[0], size);
            if (stream.gcount() != size) return "";
            bool begins = false;
            for (size_t i = part.size(); i-- > 0;) {
                const bool blank = part[i] == ' ' || part[i] == '\t' || part[i] == '\r' || part[i] == '\n';
                if (!found) {
                    found = !blank;
                } else if (part[i] == '\n') {
                    start = i + 1;
                    begins = true;
                    break;
                }
            }
            parts.push_back(std::move(part));
            if (begins) break;
        }
        if (!found) return "";
        std::string line = parts.back().substr(start);
        for (size_t i = parts.size() - 1; i-- > 0;) line += parts[i];
        line.erase(line.find_last_not_of(" \t\r\n") + 1);
        line.erase(0, line.find_first_not_of(" \t"));
        for (const char* mark : {"--# sourceMappingURL=", "--@ sourceMappingURL="}) {
            if (line.rfind(mark, 0) == 0) return line.substr(std::strlen(mark));
        }
        return "";
    }

}

std::string editor::SourceMaps::sourceKey(const fs::path& file) {
    std::error_code ec;
    const fs::path whole = fs::weakly_canonical(file, ec);
    return FileUtils::pathToGenericUtf8(ec ? file.lexically_normal() : whole);
}

void editor::SourceMaps::setRoots(const std::vector<fs::path>& roots) {
    if (roots != this->roots) {
        this->roots = roots;
        forget();
    }
}

void editor::SourceMaps::forget() {
    maps.clear();
    unmapped.clear();
    sourceChunks.clear();
    scanned = false;
}

bool editor::SourceMaps::load(const fs::path& file, const std::string& text, Map& map) {
    const nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
    if (!json.is_object() || json.value("version", 0) != 3 || !json.contains("mappings") || !json["mappings"].is_string()) {
        return false;
    }
    // sources start at the map's folder, then at its sourceRoot
    const nlohmann::json root = json.contains("sourceRoot") ? json["sourceRoot"] : nlohmann::json();
    const fs::path base = file.parent_path() / pathFromUrl(root.is_string() ? root.get<std::string>() : "");
    const nlohmann::json sources = json.contains("sources") ? json["sources"] : nlohmann::json();
    for (const nlohmann::json& source : sources.is_array() ? sources : nlohmann::json::array()) {
        const fs::path path = pathFromUrl(source.is_string() ? source.get<std::string>() : "");
        map.sources.push_back(sourceKey(path.is_absolute() ? path : base / path));
    }
    map.generated.resize(map.sources.size());

    const std::string mappings = json["mappings"].get<std::string>();
    int line = 0;
    int column = 0;
    int best = -1;
    int source = 0;
    int sourceLine = 0;
    int sourceColumn = 0;
    int name = 0;
    size_t at = 0;
    map.lines.assign(1, {-1, -1});
    while (at < mappings.size()) {
        const char c = mappings[at];
        if (c == ';') {
            at++;
            line++;
            column = 0;
            best = -1;
            map.lines.push_back({-1, -1});
            continue;
        }
        if (c == ',') {
            at++;
            continue;
        }
        int fields[5] = {0, 0, 0, 0, 0};
        int count = 0;
        while (at < mappings.size() && mappings[at] != ',' && mappings[at] != ';') {
            if (count == 5 || !readVlq(mappings, at, fields[count])) return false;
            count++;
        }
        column += fields[0];
        if (count < 4) continue;
        source += fields[1];
        sourceLine += fields[2];
        sourceColumn += fields[3];
        if (count == 5) name += fields[4];
        if (source < 0 || source >= static_cast<int>(map.sources.size()) || sourceLine < 0) continue;
        // the first column of a line says where it comes from
        if (best < 0 || column < best) {
            best = column;
            map.lines[line] = {source, sourceLine};
        }
        auto& lines = map.generated[source];
        const auto known = lines.find(sourceLine);
        if (known == lines.end() || line < known->second) lines[sourceLine] = line;
    }
    return true;
}

const editor::SourceMaps::Map* editor::SourceMaps::find(const std::string& chunk) {
    const auto known = maps.find(chunk);
    if (known != maps.end()) return &known->second;
    if (unmapped.count(chunk)) return nullptr;
    unmapped.insert(chunk);

    std::error_code ec;
    for (const fs::path& root : roots) {
        const fs::path script = root / FileUtils::pathFromUtf8(chunk);
        if (!fs::is_regular_file(script, ec)) continue;
        // the engine loads the first one it finds
        fs::path file = fs::path(script).concat(".map");
        std::string text;
        if (!fs::is_regular_file(file, ec)) {
            // or the script names it at its end
            const std::string url = mapUrl(script);
            const size_t data = url.find(";base64,");
            if (url.empty()) return nullptr;
            if (url.rfind("data:", 0) == 0 && data != std::string::npos) {
                text = decodeBase64(url.substr(data + 8));
                file = script;
            } else {
                const fs::path path = pathFromUrl(url);
                file = path.is_absolute() ? path : script.parent_path() / path;
            }
        }
        if (text.empty() && !readFile(file, text)) return nullptr;
        Map map;
        if (!load(file, text, map)) return nullptr;
        unmapped.erase(chunk);
        return &(maps[chunk] = std::move(map));
    }
    return nullptr;
}

void editor::SourceMaps::scan() {
    scanned = true;
    std::error_code ec;
    for (size_t r = 0; r < roots.size(); r++) {
        for (auto it = fs::recursive_directory_iterator(roots[r], fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const std::string name = FileUtils::pathToUtf8(it->path().filename());
            if (it->is_directory(ec)) {
                if (name.empty() || name[0] == '.' || name == "node_modules" || (it.depth() == 0 && name == "build")) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (!endsWith(name, ".lua")) continue;
            const std::string chunk = FileUtils::pathToGenericUtf8(it->path().lexically_relative(roots[r]));
            const Map* map = find(chunk);
            if (!map) continue;
            for (const std::string& source : map->sources) sourceChunks[source].insert(chunk);
        }
        ec.clear();
    }
}

bool editor::SourceMaps::toSource(const std::string& chunk, int line, std::string& source, int& sourceLine) {
    const Map* map = find(chunk);
    if (!map || line < 1) return false;
    // a line made with no mapping belongs to the one above
    for (int i = std::min(line, static_cast<int>(map->lines.size())) - 1; i >= 0; i--) {
        if (map->lines[i].first < 0) continue;
        source = map->sources[map->lines[i].first];
        sourceLine = map->lines[i].second + 1;
        return true;
    }
    return false;
}

std::map<std::string, std::set<int>> editor::SourceMaps::toChunks(const std::string& source, const std::set<int>& lines, std::map<int, int>* moved) {
    if (!scanned) scan();
    std::map<std::string, std::set<int>> chunks;
    const auto found = sourceChunks.find(source);
    if (found == sourceChunks.end()) return chunks;
    for (const std::string& chunk : found->second) {
        const Map* map = find(chunk);
        if (!map) continue;
        for (size_t s = 0; s < map->sources.size(); s++) {
            if (map->sources[s] != source) continue;
            for (int line : lines) {
                const auto next = map->generated[s].lower_bound(line - 1);
                if (next == map->generated[s].end()) continue;
                chunks[chunk].insert(next->second + 1);
                if (moved) (*moved)[line] = next->first + 1;
            }
        }
    }
    return chunks;
}

bool editor::SourceMaps::isSource(const std::string& source) {
    if (!scanned) scan();
    return sourceChunks.count(source) > 0;
}

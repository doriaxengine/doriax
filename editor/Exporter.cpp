// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "Exporter.h"
#include "AppSettings.h"
#include "EditorHost.h"
#include "Factory.h"
#include "Generator.h"
#include "Out.h"
#include "Stream.h"
#include "util/Base64.h"
#include "util/FbxImporter.h"
#include "util/FileUtils.h"
#include "util/ImageFile.h"
#include "util/NativePlugins.h"
#include "util/PluginImports.h"
#include "util/PluginScripts.h"
#include "util/ProjectUtils.h"
#include "util/Util.h"
#include "util/MsBuildProgress.h"
#include "util/ShaderHeaderBuilder.h"
#include "pool/ShaderPool.h"
#include "subsystem/RenderSystem.h"
#include "thread/ParallelLoop.h"
#include "resources/icons/doriax-favicon_png.h"

#include "stb_image_resize2.h"
#include "stb_image_write.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <future>
#include <map>
#include <sstream>
#include <vector>

using namespace doriax;

namespace {
    constexpr float BUILD_PROGRESS_START = 0.6f;
    constexpr float BUILD_PROGRESS_END = 0.95f;
    constexpr float MSBUILD_COMPILE_END = 0.9f;
    constexpr char RESOURCE_PACK_MAGIC[] = {'D', 'X', 'P', 'K', '1'};
    constexpr const char* RESOURCE_PACK_FILENAME = "resources.pak";
    constexpr const char* RESOURCE_PACK_TEMP_FILENAME = "resources.pak.tmp";
    // The reader seeks with off_t, still 32-bit on the armeabi-v7a and x86 ABIs
    constexpr uint64_t MAX_RESOURCE_PACK_SIZE = INT32_MAX;

    struct ResourcePackBuildEntry {
        std::string path;      // key inside the pack, relative to the export root
        fs::path source;
        uint64_t size = 0;
        uint64_t offset = 0;
        uint8_t key = 0;
        uint32_t shift = 0;
    };

    // Parses make-style "[ 47%]" and ninja-style "[123/456]" build-line prefixes
    // into a 0..1 fraction so the compile step can drive the progress bar.
    bool parseBuildProgress(const std::string& line, float& fraction) {
        if (line.empty() || line[0] != '[') return false;
        size_t close = line.find(']');
        if (close == std::string::npos || close > 16) return false;
        std::string inner = line.substr(1, close - 1);
        try {
            size_t slash = inner.find('/');
            if (slash != std::string::npos) {
                int current = std::stoi(inner.substr(0, slash));
                int total = std::stoi(inner.substr(slash + 1));
                if (total <= 0 || current < 0 || current > total) return false;
                fraction = (float)current / (float)total;
                return true;
            }
            size_t percent = inner.find('%');
            if (percent == std::string::npos) return false;
            int value = std::stoi(inner.substr(0, percent));
            if (value < 0 || value > 100) return false;
            fraction = value / 100.0f;
            return true;
        } catch (...) {
            return false;
        }
    }

    void writeU8(std::ofstream& out, uint8_t value) {
        out.put(static_cast<char>(value));
    }

    void writeU16(std::ofstream& out, uint16_t value) {
        out.put(static_cast<char>(value & 0xff));
        out.put(static_cast<char>((value >> 8) & 0xff));
    }

    void writeU32(std::ofstream& out, uint32_t value) {
        for (int i = 0; i < 4; i++) {
            out.put(static_cast<char>((value >> (i * 8)) & 0xff));
        }
    }

    void writeU64(std::ofstream& out, uint64_t value) {
        for (int i = 0; i < 8; i++) {
            out.put(static_cast<char>((value >> (i * 8)) & 0xff));
        }
    }

    // Undone by ResourcePack::deobfuscate. Not encryption: the key is in the header.
    void obfuscate(std::vector<unsigned char>& data, uint8_t key, uint32_t shift) {
        if (data.empty()) return;

        shift %= data.size();
        if (shift > 0) {
            std::rotate(data.begin(), data.end() - shift, data.end());
        }

        for (unsigned char& byte : data) {
            byte ^= key;
        }
    }

    bool isInsidePath(const fs::path& path, const fs::path& dir) {
        auto part = path.begin();
        for (const fs::path& dirPart : dir) {
            if (part == path.end() || *part != dirPart) return false;
            ++part;
        }
        return true;
    }

    // Where path sits below root by its own name, not where a link
    // leads; empty when it isn't below root
    fs::path pathBelow(const fs::path& path, const fs::path& root) {
        const fs::path relative = path.lexically_relative(root);
        return (relative.empty() || *relative.begin() == "..") ? fs::path() : relative;
    }

    // '*' and '?' within a name, with no backtracking blowup
    bool globName(const std::string& pattern, const std::string& text) {
        size_t p = 0, t = 0, star = std::string::npos, mark = 0;
        while (t < text.size()) {
            if (p < pattern.size() && pattern[p] != '*' && (pattern[p] == '?' || pattern[p] == text[t])) {
                p++;
                t++;
            } else if (p < pattern.size() && pattern[p] == '*') {
                star = p++;
                mark = t;
            } else if (star != std::string::npos) {
                p = star + 1;
                t = ++mark;
            } else {
                return false;
            }
        }
        while (p < pattern.size() && pattern[p] == '*') p++;
        return p == pattern.size();
    }

    // each part between '/' on its own, so '*' never takes a '/'
    bool globMatch(const std::string& pattern, const std::string& text) {
        size_t p = 0, t = 0;
        while (true) {
            const size_t pEnd = pattern.find('/', p);
            const size_t tEnd = text.find('/', t);
            if (!globName(pattern.substr(p, pEnd - p), text.substr(t, tEnd - t))) return false;
            if (pEnd == std::string::npos || tEnd == std::string::npos) return pEnd == tEnd;
            p = pEnd + 1;
            t = tEnd + 1;
        }
    }

    // names match at any depth, paths and "/name" from the project
    bool matchesExclusion(const std::string& pattern, const std::string& relative) {
        const bool anchored = !pattern.empty() && pattern[0] == '/';
        const std::string clean = anchored ? pattern.substr(1) : pattern;
        const bool name = !anchored && clean.find('/') == std::string::npos;
        size_t start = 0;
        while (true) {
            const size_t end = relative.find('/', start);
            const std::string part = name ? relative.substr(start, end - start) : relative.substr(0, end);
            if (globMatch(clean, part)) return true;
            if (end == std::string::npos) return false;
            start = end + 1;
        }
    }

    bool sameFileContents(const fs::path& a, const fs::path& b) {
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(b, ec)) || fs::file_size(a, ec) != fs::file_size(b, ec)) return false;
        std::ifstream fa(a, std::ios::binary);
        std::ifstream fb(b, std::ios::binary);
        if (!fa || !fb) return false;
        std::vector<char> bufferA(1 << 16), bufferB(1 << 16);
        while (true) {
            fa.read(bufferA.data(), bufferA.size());
            fb.read(bufferB.data(), bufferB.size());
            if (fa.gcount() != fb.gcount()) return false;
            if (fa.gcount() == 0) return true;
            if (std::memcmp(bufferA.data(), bufferB.data(), static_cast<size_t>(fa.gcount())) != 0) return false;
        }
    }

    // Mirrors src into dst with its links, which frameworks need
    void syncPluginTree(const fs::path& src, const fs::path& dst, std::error_code& ec) {
        fs::create_directories(dst, ec);
        if (ec) return;

        for (auto it = fs::recursive_directory_iterator(src, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const fs::path target = dst / it->path().lexically_relative(src);
            std::error_code statusEc;
            const fs::file_status status = it->symlink_status(statusEc);
            const fs::file_status targetStatus = fs::symlink_status(target, statusEc);
            if (fs::is_symlink(status)) {
                const fs::path link = fs::read_symlink(it->path(), ec);
                if (ec) return;
                if (fs::is_symlink(targetStatus) && fs::read_symlink(target, statusEc) == link) continue;
                fs::remove_all(target, statusEc);
                std::error_code linkEc;
                // Windows tells links to folders apart
                if (fs::is_directory(it->path(), statusEc)) fs::create_directory_symlink(link, target, linkEc);
                else fs::create_symlink(link, target, linkEc);
                if (linkEc) {
                    // a link the system can't make goes as its target
                    fs::copy(it->path(), target, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
                    if (ec) return;
                }
            } else if (fs::is_directory(status)) {
                if (!fs::is_directory(targetStatus)) {
                    fs::remove_all(target, statusEc);
                    fs::create_directories(target, ec);
                    if (ec) return;
                }
            } else if (fs::is_regular_file(status)) {
                if (sameFileContents(it->path(), target)) continue;
                if (fs::is_symlink(targetStatus) || fs::is_directory(targetStatus)) fs::remove_all(target, statusEc);
                fs::copy_file(it->path(), target, fs::copy_options::overwrite_existing, ec);
                if (ec) return;
            }
        }
        if (ec) return;

        std::vector<fs::path> stale;
        for (auto it = fs::recursive_directory_iterator(dst, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            std::error_code statusEc;
            if (!fs::exists(fs::symlink_status(src / it->path().lexically_relative(dst), statusEc))) {
                stale.push_back(it->path());
                it.disable_recursion_pending();
            }
        }
        for (const fs::path& path : stale) {
            fs::remove_all(path, ec);
            if (ec) return;
        }
    }

    // The app on platform/apple, which plain macOS builds don't use
    std::string applePartCMakeCondition(bool ios) {
        if (ios) return "CMAKE_SYSTEM_NAME STREQUAL \"iOS\"";
        return "CMAKE_SYSTEM_NAME STREQUAL \"Darwin\" AND APP_BACKEND STREQUAL \"apple\" "
               "AND GRAPHIC_BACKEND STREQUAL \"metal\" AND CMAKE_GENERATOR STREQUAL \"Xcode\"";
    }

    std::vector<fs::path> appleSourceFiles(const fs::path& dir, const std::set<std::string>& extensions) {
        std::vector<fs::path> files;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const fs::path relative = it->path().lexically_relative(dir);
            std::string extension = it->path().extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return std::tolower(c); });
            std::error_code typeEc;
            if (it->is_directory(typeEc)) {
                const std::string name = it->path().filename().string();
                if (name.empty() || name[0] == '.' || relative == "Resources" || extension == ".framework"
                        || extension == ".xcframework" || extension == ".bundle" || extension == ".xcassets") {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (it->is_regular_file(typeEc) && extensions.count(extension) && it->path().filename().string()[0] != '.') {
                files.push_back(relative);
            }
        }
        std::sort(files.begin(), files.end(), [](const fs::path& a, const fs::path& b) {
            return a.generic_string() < b.generic_string();
        });
        return files;
    }

    // what Android Studio or Xcode leave in a workspace they build
    bool isIdeOutput(const fs::path& path) {
        static const std::set<std::string> names = {".gradle", ".idea", ".cxx", ".externalNativeBuild", "build",
            "captures", "local.properties", "xcuserdata", "DerivedData", ".DS_Store"};
        return names.count(path.filename().string()) > 0 || path.extension() == ".iml";
    }

    bool isReservedPackName(std::string name) {
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        return name == RESOURCE_PACK_FILENAME || name == RESOURCE_PACK_TEMP_FILENAME;
    }

    // From what the header already carries, so both passes agree without the bytes
    void deriveObfuscation(ResourcePackBuildEntry& entry) {
        const size_t hash = std::hash<std::string>{}(entry.path) ^ (static_cast<size_t>(entry.size) << 1);
        entry.key = static_cast<uint8_t>((hash % 255) + 1);
        entry.shift = entry.size == 0 ? 0 : static_cast<uint32_t>(hash % entry.size);
    }

    bool readWholeFile(const fs::path& path, std::vector<unsigned char>& data) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        in.seekg(0, std::ios::end);
        std::streamoff size = in.tellg();
        if (size < 0) return false;
        in.seekg(0, std::ios::beg);
        data.resize(static_cast<size_t>(size));
        return data.empty() || static_cast<bool>(in.read(reinterpret_cast<char*>(data.data()), size));
    }

    void replaceAll(std::string& value, const std::string& from, const std::string& to) {
        if (from.empty()) return;

        size_t pos = 0;
        while ((pos = value.find(from, pos)) != std::string::npos) {
            value.replace(pos, from.size(), to);
            pos += to.size();
        }
    }

    // Windows CI checkouts and the shipped editor artifact use CRLF. Template
    // patches match LF-only snippets, so normalize before searching/replacing.
    void normalizeNewlines(std::string& text) {
        std::string out;
        out.reserve(text.size());
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\r') {
                out.push_back('\n');
                if (i + 1 < text.size() && text[i + 1] == '\n') {
                    ++i;
                }
            } else {
                out.push_back(text[i]);
            }
        }
        text.swap(out);
    }

    std::string escapeGradleString(const std::string& value) {
        std::string out;
        out.reserve(value.size());
        for (char c : value) {
            if (c == '\\' || c == '"' || c == '$') {
                out += '\\';
                out += c;
            } else if (c == '\n') {
                out += "\\n";
            } else if (c == '\r') {
                out += "\\r";
            } else if (c == '\t') {
                out += "\\t";
            } else {
                out += c;
            }
        }
        return out;
    }

    // A value that becomes a C string literal through add_definitions crosses two quoting
    // layers: escape for C first, then for the CMake string ($ stops variable expansion).
    // ; and # become octal escapes: ; splits the define in two and CMake drops defines with #.
    std::string escapeCMakeCString(const std::string& value) {
        std::string cValue;
        for (char c : value) {
            if (c == ';') {
                cValue += "\\073";
            } else if (c == '#') {
                cValue += "\\043";
            } else {
                if (c == '\\' || c == '"') cValue += '\\';
                cValue += c;
            }
        }
        std::string out;
        for (char c : cValue) {
            if (c == '\\' || c == '"' || c == '$') out += '\\';
            out += c;
        }
        return out;
    }

    // Bytes other than ASCII letters, digits, . and - become _XX: safe in a define, still unique
    std::string toStorageId(const std::string& value) {
        static const char hex[] = "0123456789ABCDEF";
        std::string out;
        for (unsigned char c : value) {
            if (c < 0x80 && (std::isalnum(c) || c == '.' || c == '-')) {
                out += static_cast<char>(c);
            } else {
                out += '_';
                out += hex[c >> 4];
                out += hex[c & 0xF];
            }
        }
        return out;
    }

    std::string escapeXmlAttribute(const std::string& value) {
        std::string out;
        out.reserve(value.size());
        for (char c : value) {
            switch (c) {
                case '&': out += "&amp;"; break;
                case '<': out += "&lt;"; break;
                case '>': out += "&gt;"; break;
                case '"': out += "&quot;"; break;
                case '\'': out += "&apos;"; break;
                default: out += c; break;
            }
        }
        return out;
    }

    // Android parses string-resource escapes after decoding XML entities.
    // Quoting preserves whitespace and literal @/? prefixes in application names.
    std::string escapeAndroidStringResource(const std::string& value) {
        std::string out = "\"";
        for (char c : value) {
            switch (c) {
                case '\\': out += "\\\\"; break;
                case '"': out += "\\\""; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default: out += c; break;
            }
        }
        return escapeXmlAttribute(out + '"');
    }

    std::string androidOrientationManifestValue(editor::AndroidOrientation orientation) {
        switch (orientation) {
            case editor::AndroidOrientation::Portrait: return "portrait";
            case editor::AndroidOrientation::Landscape: return "landscape";
            case editor::AndroidOrientation::SensorPortrait: return "sensorPortrait";
            case editor::AndroidOrientation::SensorLandscape: return "sensorLandscape";
            case editor::AndroidOrientation::FullSensor: return "fullSensor";
            case editor::AndroidOrientation::Unspecified:
            default: return "";
        }
    }

    const char* androidPermissionManifestName(const std::string& key) {
        struct PermissionMap {
            const char* key;
            const char* manifestName;
        };
        static const PermissionMap permissions[] = {
            { "internet", "INTERNET" },
            { "access_network_state", "ACCESS_NETWORK_STATE" },
            { "access_wifi_state", "ACCESS_WIFI_STATE" },
            { "change_network_state", "CHANGE_NETWORK_STATE" },
            { "change_wifi_state", "CHANGE_WIFI_STATE" },
            { "vibrate", "VIBRATE" },
            { "wake_lock", "WAKE_LOCK" },
            { "post_notifications", "POST_NOTIFICATIONS" },
            { "camera", "CAMERA" },
            { "record_audio", "RECORD_AUDIO" },
            { "access_coarse_location", "ACCESS_COARSE_LOCATION" },
            { "access_fine_location", "ACCESS_FINE_LOCATION" },
            { "access_location_extra_commands", "ACCESS_LOCATION_EXTRA_COMMANDS" },
            { "access_media_location", "ACCESS_MEDIA_LOCATION" },
            { "read_external_storage", "READ_EXTERNAL_STORAGE" },
            { "write_external_storage", "WRITE_EXTERNAL_STORAGE" },
            { "manage_external_storage", "MANAGE_EXTERNAL_STORAGE" },
            { "read_media_audio", "READ_MEDIA_AUDIO" },
            { "read_media_images", "READ_MEDIA_IMAGES" },
            { "read_media_video", "READ_MEDIA_VIDEO" },
            { "read_media_visual_user_selected", "READ_MEDIA_VISUAL_USER_SELECTED" },
            { "bluetooth", "BLUETOOTH" },
            { "bluetooth_admin", "BLUETOOTH_ADMIN" },
            { "bluetooth_connect", "BLUETOOTH_CONNECT" },
            { "bluetooth_scan", "BLUETOOTH_SCAN" },
            { "nfc", "NFC" },
            { "transmit_ir", "TRANSMIT_IR" },
            { "use_biometric", "USE_BIOMETRIC" },
            { "use_fingerprint", "USE_FINGERPRINT" },
            { "read_contacts", "READ_CONTACTS" },
            { "write_contacts", "WRITE_CONTACTS" },
            { "get_accounts", "GET_ACCOUNTS" },
            { "read_calendar", "READ_CALENDAR" },
            { "write_calendar", "WRITE_CALENDAR" },
            { "read_call_log", "READ_CALL_LOG" },
            { "write_call_log", "WRITE_CALL_LOG" },
            { "read_phone_state", "READ_PHONE_STATE" },
            { "call_phone", "CALL_PHONE" },
            { "read_sms", "READ_SMS" },
            { "write_sms", "WRITE_SMS" },
            { "send_sms", "SEND_SMS" },
            { "receive_sms", "RECEIVE_SMS" },
            { "receive_mms", "RECEIVE_MMS" },
            { "receive_wap_push", "RECEIVE_WAP_PUSH" },
            { "receive_boot_completed", "RECEIVE_BOOT_COMPLETED" },
            { "kill_background_processes", "KILL_BACKGROUND_PROCESSES" },
            { "modify_audio_settings", "MODIFY_AUDIO_SETTINGS" },
            { "set_wallpaper", "SET_WALLPAPER" },
            { "set_wallpaper_hints", "SET_WALLPAPER_HINTS" },
            { "write_settings", "WRITE_SETTINGS" },
        };
        for (const PermissionMap& permission : permissions) {
            if (key == permission.key) return permission.manifestName;
        }
        return nullptr;
    }

    fs::path resolveProjectFile(editor::Project* project, const fs::path& path) {
        if (path.empty() || path.is_absolute()) return path;
        return project->getProjectPath() / path;
    }

    // Copies an image to a .png, converted when it has another format
    bool copyAsPng(const fs::path& source, const fs::path& target, std::string& error) {
        const std::vector<unsigned char> bytes = editor::ImageFile::readBytes(source);
        if (bytes.size() >= 4 && std::memcmp(bytes.data(), "\x89PNG", 4) != 0) {
            int width = 0, height = 0;
            const editor::ImageFile::Pixels pixels = editor::ImageFile::decode(bytes, width, height);
            if (pixels && editor::ImageFile::writePng(target, pixels.get(), width, height)) return true;
            error = "Icon could not be converted to PNG: " + source.string();
            return false;
        }

        std::error_code ec;
        fs::copy_file(source, target, fs::copy_options::overwrite_existing, ec);
        if (ec) error = "Failed to copy icon " + source.string() + ": " + ec.message();
        return !ec;
    }

    bool copyAndroidResourceFile(editor::Project* project, const fs::path& sourcePath, const fs::path& targetPath, std::string& error) {
        if (sourcePath.empty()) return true;

        std::error_code ec;
        fs::create_directories(targetPath.parent_path(), ec);
        if (ec) {
            error = "Failed to create Android resource directory: " + ec.message();
            return false;
        }

        return copyAsPng(resolveProjectFile(project, sourcePath), targetPath, error);
    }

    std::string stripDesktopEntryControlChars(const std::string& value) {
        std::string out;
        out.reserve(value.size());
        for (char c : value) {
            out += (c == '\n' || c == '\r') ? ' ' : c;
        }
        return out;
    }

    void replacePlistStringValue(std::string& plist, const std::string& key, const std::string& value) {
        const std::string keyTag = "\t<key>" + key + "</key>";
        size_t keyPos = plist.find(keyTag);
        if (keyPos == std::string::npos) {
            const size_t dictEnd = plist.rfind("</dict>");
            if (dictEnd == std::string::npos) return;
            plist.insert(dictEnd, "\t<key>" + key + "</key>\n\t<string>" + escapeXmlAttribute(value) + "</string>\n");
            return;
        }

        size_t stringStart = plist.find("<string>", keyPos);
        size_t stringEnd = plist.find("</string>", stringStart);
        if (stringStart == std::string::npos || stringEnd == std::string::npos) return;
        stringStart += std::string("<string>").size();
        plist.replace(stringStart, stringEnd - stringStart, escapeXmlAttribute(value));
    }

    // Removes a top-level key holding a string, if present
    void removePlistStringValue(std::string& plist, const std::string& key) {
        const std::string keyTag = "\t<key>" + key + "</key>";
        const size_t keyPos = plist.find(keyTag);
        if (keyPos == std::string::npos) return;

        const size_t valueStart = plist.find_first_not_of(" \t\r\n", keyPos + keyTag.size());
        if (valueStart == std::string::npos || plist.compare(valueStart, 8, "<string>") != 0) return;
        const size_t valueEnd = plist.find("</string>", valueStart);
        if (valueEnd == std::string::npos) return;

        size_t eraseEnd = valueEnd + std::string("</string>").size();
        if (eraseEnd < plist.size() && plist[eraseEnd] == '\n') eraseEnd++;
        plist.erase(keyPos, eraseEnd - keyPos);
    }

    void replacePlistBoolValue(std::string& plist, const std::string& key, bool value) {
        const std::string keyTag = "\t<key>" + key + "</key>";
        const std::string boolTag = value ? "\t<true/>\n" : "\t<false/>\n";
        size_t keyPos = plist.find(keyTag);
        if (keyPos == std::string::npos) {
            const size_t dictEnd = plist.rfind("</dict>");
            if (dictEnd == std::string::npos) return;
            plist.insert(dictEnd, keyTag + "\n" + boolTag);
            return;
        }

        size_t valueStart = plist.find_first_not_of(" \t\r\n", keyPos + keyTag.size());
        if (valueStart == std::string::npos) return;
        if (plist.compare(valueStart, 7, "<true/>") == 0) {
            plist.replace(valueStart, 7, value ? "<true/>" : "<false/>");
        } else if (plist.compare(valueStart, 8, "<false/>") == 0) {
            plist.replace(valueStart, 8, value ? "<true/>" : "<false/>");
        }
    }

    std::array<int, 4> parseWindowsVersion(const std::string& value) {
        std::array<int, 4> parts{1, 0, 0, 0};
        size_t start = 0;
        for (int i = 0; i < 4 && start <= value.size(); i++) {
            size_t dot = value.find('.', start);
            std::string token = value.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
            try {
                parts[i] = std::clamp(std::stoi(token), 0, 65535);
            } catch (...) {
                parts[i] = 0;
            }
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        return parts;
    }

    std::string escapeWindowsRcString(const std::string& value) {
        std::string out;
        out.reserve(value.size());
        for (char c : value) {
            if (c == '\\' || c == '"') out += '\\';
            if (c == '\n' || c == '\r') out += ' ';
            else out += c;
        }
        return out;
    }

    // 24 hex digits like Xcode's ids. FNV-1a, since std::hash differs between standard libraries.
    std::string xcodeObjectId(const std::string& key) {
        uint64_t hash = 1469598103934665603ull;
        uint32_t extra = 2166136261u;
        for (unsigned char c : key) {
            hash ^= c;
            hash *= 1099511628211ull;
            extra ^= c;
            extra *= 16777619u;
        }
        char id[25];
        snprintf(id, sizeof(id), "%016llX%08X", static_cast<unsigned long long>(hash), static_cast<unsigned int>(extra));
        return id;
    }

    // Quoted unless Xcode would write it bare
    std::string pbxString(const std::string& value) {
        const bool bare = !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char c) {
            return c < 0x80 && (std::isalnum(c) || c == '_' || c == '$' || c == '.' || c == '/');
        });
        if (bare) return value;
        std::string out = "\"";
        for (char c : value) {
            if (c == '"' || c == '\\') out += '\\';
            out += c;
        }
        return out + "\"";
    }

    struct PbxRange {
        size_t start = std::string::npos;
        size_t end = std::string::npos;
        bool found() const { return start != std::string::npos; }
    };

    // An object starts on a line indented by two tabs and ends with "\t\t};"
    PbxRange pbxObjectAt(const std::string& pbx, size_t start) {
        const size_t end = pbx.find("\n\t\t};\n", start);
        return end == std::string::npos ? PbxRange{} : PbxRange{start, end + 6};
    }

    PbxRange findPbxObject(const std::string& pbx, const std::string& id) {
        const size_t start = pbx.find("\n\t\t" + id + " ");
        return start == std::string::npos ? PbxRange{} : pbxObjectAt(pbx, start + 1);
    }

    PbxRange findPbxObjectContaining(const std::string& pbx, const std::string& section, const std::string& text) {
        const size_t match = pbx.find(text, pbx.find("/* Begin " + section + " section */"));
        if (match >= pbx.find("/* End " + section + " section */")) return {};
        size_t start = pbx.rfind('\n', match);
        while (start != std::string::npos && pbx.compare(start + 1, 3, "\t\t\t") == 0) {
            start = pbx.rfind('\n', start - 1);
        }
        return start == std::string::npos ? PbxRange{} : pbxObjectAt(pbx, start + 1);
    }

    // The id in "key = <id> /* name */;" inside range
    std::string pbxValueId(const std::string& pbx, PbxRange range, const std::string& key) {
        const size_t start = pbx.find("\t" + key + " = ", range.start);
        if (start >= range.end) return {};
        const size_t value = start + key.size() + 4;
        return pbx.substr(value, pbx.find_first_of(" ;", value) - value);
    }

    // The entry lines of the list "key = (" inside range; indent is the key's
    PbxRange findPbxList(const std::string& pbx, PbxRange range, const std::string& key, std::string& indent) {
        const size_t keyStart = pbx.find("\t" + key + " = (\n", range.start);
        if (keyStart >= range.end) return {};
        const size_t lineStart = pbx.rfind('\n', keyStart) + 1;
        indent = pbx.substr(lineStart, keyStart + 1 - lineStart);
        const size_t start = pbx.find('\n', keyStart) + 1;
        const size_t end = pbx.find("\n" + indent + ");", start - 1);
        return end >= range.end ? PbxRange{} : PbxRange{start, end + 1};
    }

    std::vector<std::string> pbxListIds(const std::string& pbx, PbxRange range, const std::string& key) {
        std::string indent;
        const PbxRange list = findPbxList(pbx, range, key, indent);
        std::vector<std::string> ids;
        for (size_t line = list.start; line < list.end; line = pbx.find('\n', line) + 1) {
            const size_t id = line + indent.size() + 1;
            ids.push_back(pbx.substr(id, pbx.find_first_of(" ,", id) - id));
        }
        return ids;
    }

    // Adds the entries the list lacks; false when range has no list "key = ("
    bool addPbxListEntries(std::string& pbx, PbxRange range, const std::string& key, const std::vector<std::string>& entries) {
        std::string indent;
        const PbxRange list = findPbxList(pbx, range, key, indent);
        if (!list.found()) return false;
        std::set<std::string> lines;
        for (size_t line = list.start; line < list.end; line = pbx.find('\n', line) + 1) {
            lines.insert(pbx.substr(line, pbx.find('\n', line) + 1 - line));
        }
        std::string added;
        for (const std::string& entry : entries) {
            const std::string line = indent + "\t" + entry + ",\n";
            if (lines.insert(line).second) added += line;
        }
        pbx.insert(list.end, added);
        return true;
    }

    PbxRange findPbxBuildSettings(const std::string& pbx, const std::string& configurationId) {
        const PbxRange configuration = findPbxObject(pbx, configurationId);
        const size_t start = pbx.find("\t\t\tbuildSettings = {\n", configuration.start);
        const size_t end = pbx.find("\n\t\t\t};\n", start);
        return end >= configuration.end ? PbxRange{} : PbxRange{start, end + 1};
    }

    // By name, as ids drift whenever the workspace is edited in Xcode
    bool findXcodeTarget(const std::string& pbx, const std::string& name, std::string& sourcesPhaseId,
                         std::vector<std::string>& configurationIds) {
        const PbxRange target = findPbxObjectContaining(pbx, "PBXNativeTarget", "\n\t\t\tname = " + pbxString(name) + ";\n");
        for (const std::string& phaseId : pbxListIds(pbx, target, "buildPhases")) {
            const PbxRange phase = findPbxObject(pbx, phaseId);
            if (pbx.find("\t\t\tisa = PBXSourcesBuildPhase;\n", phase.start) < phase.end) sourcesPhaseId = phaseId;
        }
        const PbxRange configurationList = findPbxObject(pbx, pbxValueId(pbx, target, "buildConfigurationList"));
        configurationIds = pbxListIds(pbx, configurationList, "buildConfigurations");
        return !sourcesPhaseId.empty() && !configurationIds.empty();
    }

    // The build phase of a target with this isa, empty when it has none
    std::string findXcodeTargetPhase(const std::string& pbx, PbxRange target, const std::string& isa, const std::string& extra = "") {
        for (const std::string& phaseId : pbxListIds(pbx, target, "buildPhases")) {
            const PbxRange phase = findPbxObject(pbx, phaseId);
            if (pbx.find("\t\t\tisa = " + isa + ";\n", phase.start) < phase.end
                    && (extra.empty() || pbx.find(extra, phase.start) < phase.end)) {
                return phaseId;
            }
        }
        return {};
    }

    // Ids from keys, so re-exports match. A taken id is skipped, unless an
    // earlier run of the patch left the same object there.
    class PbxObjectIds {
    public:
        explicit PbxObjectIds(const std::string& pbx): pbx(pbx) {
            for (size_t start = pbx.find_first_of("0123456789ABCDEF"); start != std::string::npos;) {
                const size_t end = std::min(pbx.find_first_not_of("0123456789ABCDEF", start), pbx.size());
                if (end - start == 24) usedIds.insert(pbx.substr(start, 24));
                start = pbx.find_first_of("0123456789ABCDEF", end);
            }
        }

        template<typename Define>
        std::string add(const std::string& key, std::string& objects, Define&& define) {
            for (int attempt = 0;; attempt++) {
                const std::string id = xcodeObjectId(attempt == 0 ? key : key + "#" + std::to_string(attempt));
                const std::string object = define(id);
                if (usedIds.insert(id).second) {
                    objects += object;
                    return id;
                }
                if (pbx.find(object) != std::string::npos) return id;
            }
        }

    private:
        const std::string& pbx;
        std::set<std::string> usedIds;
    };

    // A path below the export root as Xcode settings take it
    std::string xcodeSettingPath(const std::string& exportPath) {
        std::string path = "$(SRCROOT)/../../" + exportPath;
        // Xcode splits a list item like a shell does. It writes a backslash as is into the
        // response file, where clang reads it as an escape, so backslashes are doubled again.
        if (path.find_first_of(" \t'\"\\") != std::string::npos) {
            std::string quoted = "\"";
            for (char c : path) {
                if (c == '\\') quoted += "\\\\\\\\";
                else if (c == '"') quoted += "\\\"";
                else quoted += c;
            }
            path = quoted + "\"";
        }
        return pbxString(path);
    }

    // Adds to a list setting, which starts with $(inherited) when it is new
    void addXcodeSettingList(std::string& pbx, const std::string& configurationId, const std::string& key,
                             const std::vector<std::string>& entries) {
        if (entries.empty()) return;
        PbxRange settings = findPbxBuildSettings(pbx, configurationId);
        // a single value becomes the list's first entry
        const std::string line = "\t\t\t\t" + key + " = ";
        const size_t start = pbx.find(line, settings.start);
        if (start < settings.end && pbx.compare(start + line.size(), 2, "(\n") != 0) {
            const size_t valueStart = start + line.size();
            const size_t valueEnd = pbx.find(";\n", valueStart);
            const std::string value = pbx.substr(valueStart, valueEnd - valueStart);
            pbx.replace(valueStart, valueEnd - valueStart, "(\n\t\t\t\t\t" + value + ",\n\t\t\t\t)");
            settings = findPbxBuildSettings(pbx, configurationId);
        }
        if (addPbxListEntries(pbx, settings, key, entries)) return;
        std::string list = "\t\t\t\t" + key + " = (\n\t\t\t\t\t\"$(inherited)\",\n";
        for (const std::string& entry : entries) list += "\t\t\t\t\t" + entry + ",\n";
        pbx.insert(settings.end, list + "\t\t\t\t);\n");
    }

    void setXcodeSetting(std::string& pbx, const std::string& configurationId, const std::string& key, const std::string& value) {
        const PbxRange settings = findPbxBuildSettings(pbx, configurationId);
        const std::string line = "\t\t\t\t" + key + " = ";
        const size_t start = pbx.find(line, settings.start);
        if (start < settings.end) {
            const size_t valueStart = start + line.size();
            pbx.replace(valueStart, pbx.find(";\n", valueStart) - valueStart, value);
        } else {
            pbx.insert(settings.end, line + value + ";\n");
        }
    }

    bool hasXcodeSetting(const std::string& pbx, const std::string& configurationId, const std::string& key) {
        const PbxRange settings = findPbxBuildSettings(pbx, configurationId);
        return pbx.find("\t\t\t\t" + key + " = ", settings.start) < settings.end;
    }

    // The list key of an object, made before beforeKey if missing
    PbxRange ensurePbxList(std::string& pbx, const std::string& objectId, const std::string& key, const std::string& beforeKey) {
        PbxRange object = findPbxObject(pbx, objectId);
        std::string indent;
        if (!findPbxList(pbx, object, key, indent).found()) {
            size_t at = pbx.find("\n\t\t\t" + beforeKey + " = ", object.start);
            at = (at < object.end) ? at + 1 : pbx.rfind("\t\t};", object.end);
            pbx.insert(at, "\t\t\t" + key + " = (\n\t\t\t);\n");
            object = findPbxObject(pbx, objectId);
        }
        return object;
    }

    // An empty section, placed after another one, when the project has none
    void ensurePbxSection(std::string& pbx, const std::string& section, const std::string& after) {
        if (pbx.find("/* Begin " + section + " section */") != std::string::npos) return;
        const std::string afterEnd = "/* End " + after + " section */\n";
        const size_t at = pbx.find(afterEnd);
        if (at == std::string::npos) return;
        pbx.insert(at + afterEnd.size(), "\n/* Begin " + section + " section */\n/* End " + section + " section */\n");
    }

    const char* xcodeFileType(const fs::path& path, bool directory) {
        static const std::map<std::string, const char*> types = {
            {".c", "sourcecode.c.c"}, {".cpp", "sourcecode.cpp.cpp"}, {".cc", "sourcecode.cpp.cpp"}, {".cxx", "sourcecode.cpp.cpp"},
            {".m", "sourcecode.c.objc"}, {".mm", "sourcecode.cpp.objcpp"}, {".swift", "sourcecode.swift"},
            {".framework", "wrapper.framework"}, {".xcframework", "wrapper.xcframework"}, {".a", "archive.ar"},
            {".bundle", "wrapper.plug-in"}, {".xcassets", "folder.assetcatalog"}, {".storyboard", "file.storyboard"},
            {".xib", "file.xib"}, {".plist", "text.plist.xml"}, {".json", "text.json"}, {".strings", "text.plist.strings"},
            {".png", "image.png"}, {".jpg", "image.jpeg"}, {".wav", "audio.wav"}, {".mp3", "audio.mp3"}};
        std::string extension = path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return std::tolower(c); });
        const auto it = types.find(extension);
        if (it != types.end()) return it->second;
        return directory ? "folder" : "file";
    }

    std::string plistValueXml(const editor::PluginPlistValue& value, const std::string& indent) {
        using Type = editor::PluginPlistValue::Type;
        switch (value.type) {
            case Type::Boolean: return indent + (value.text == "true" ? "<true/>" : "<false/>") + "\n";
            case Type::Integer: return indent + "<integer>" + value.text + "</integer>\n";
            case Type::Real: return indent + "<real>" + value.text + "</real>\n";
            case Type::Array: {
                std::string xml = indent + "<array>\n";
                for (const editor::PluginPlistValue& item : value.items) xml += plistValueXml(item, indent + "\t");
                return xml + indent + "</array>\n";
            }
            case Type::Dictionary: {
                std::string xml = indent + "<dict>\n";
                for (size_t i = 0; i < value.items.size(); i++) {
                    xml += indent + "\t<key>" + escapeXmlAttribute(value.keys[i]) + "</key>\n";
                    xml += plistValueXml(value.items[i], indent + "\t");
                }
                return xml + indent + "</dict>\n";
            }
            default: return indent + "<string>" + escapeXmlAttribute(value.text) + "</string>\n";
        }
    }

    // The last '>' of the element that starts at start
    size_t plistElementEnd(const std::string& plist, size_t start) {
        const size_t nameEnd = plist.find_first_of(" />", start + 1);
        if (nameEnd == std::string::npos) return std::string::npos;
        const std::string name = plist.substr(start + 1, nameEnd - start - 1);
        size_t end = plist.find('>', start);
        if (end == std::string::npos || plist[end - 1] == '/') return end;
        // nested arrays and dicts close at the depth they opened
        int depth = 1;
        while (depth > 0) {
            const size_t at = plist.find('<', end + 1);
            if (at == std::string::npos) return std::string::npos;
            end = plist.find('>', at);
            if (end == std::string::npos) return std::string::npos;
            const std::string tag = plist.substr(at, end + 1 - at);
            if (tag == "</" + name + ">") depth--;
            else if ((tag == "<" + name + ">" || tag.rfind("<" + name + " ", 0) == 0) && tag[tag.size() - 2] != '/') depth++;
        }
        return end;
    }

    // The value of a top-level key, from its '<' to its last '>'
    bool findPlistValue(const std::string& plist, const std::string& key, size_t& keyPos, size_t& valueStart, size_t& valueEnd) {
        const std::string keyTag = "\n\t<key>" + escapeXmlAttribute(key) + "</key>";
        keyPos = plist.find(keyTag);
        if (keyPos == std::string::npos) return false;
        valueStart = plist.find('<', keyPos + keyTag.size());
        if (valueStart == std::string::npos) return false;
        valueEnd = plistElementEnd(plist, valueStart);
        return valueEnd != std::string::npos;
    }

    // Removes a top-level key and its value, whatever its type
    void removePlistKey(std::string& plist, const std::string& key) {
        size_t keyPos = 0, valueStart = 0, valueEnd = 0;
        if (!findPlistValue(plist, key, keyPos, valueStart, valueEnd)) return;
        size_t eraseEnd = plist.find('\n', valueEnd);
        eraseEnd = (eraseEnd == std::string::npos) ? plist.size() : eraseEnd;
        plist.erase(keyPos, eraseEnd - keyPos);
    }

    // Whitespace between tags doesn't count
    std::string compactXml(const std::string& xml) {
        std::string out;
        for (size_t i = 0; i < xml.size();) {
            const size_t next = xml.find_first_not_of(" \t\r\n", i);
            if (next != i) {
                const bool betweenTags = (out.empty() || out.back() == '>') && (next == std::string::npos || xml[next] == '<');
                if (!betweenTags) out.append(xml, i, (next == std::string::npos ? xml.size() : next) - i);
                if (next == std::string::npos) break;
                i = next;
            }
            out += xml[i++];
        }
        return out;
    }

    // Adds what a top-level array lacks; false for no array
    bool appendPlistArray(std::string& plist, const std::string& key, const editor::PluginPlistValue& value) {
        size_t keyPos = 0, valueStart = 0, valueEnd = 0;
        if (!findPlistValue(plist, key, keyPos, valueStart, valueEnd) || plist.compare(valueStart, 7, "<array>") != 0) return false;
        const size_t closeStart = valueEnd + 1 - std::strlen("</array>");
        // the closing tag on a line of its own, as plists are written
        const size_t closeLine = plist.rfind('\n', closeStart) + 1;
        if (plist.find_first_not_of('\t', closeLine) != closeStart) return false;

        std::set<std::string> items;
        for (size_t at = plist.find('<', valueStart + 1); at < closeStart; at = plist.find('<', at + 1)) {
            const size_t end = plistElementEnd(plist, at);
            if (end == std::string::npos || end > closeStart) return false;
            items.insert(compactXml(plist.substr(at, end + 1 - at)));
            at = end;
        }
        std::string added;
        for (const editor::PluginPlistValue& item : value.items) {
            const std::string xml = plistValueXml(item, "\t\t");
            if (items.insert(compactXml(xml)).second) added += xml;
        }
        plist.insert(closeLine, added);
        return true;
    }

    void setPlistValue(std::string& plist, const std::string& key, const std::string& valueXml) {
        removePlistKey(plist, key);
        const size_t dictEnd = plist.rfind("</dict>");
        if (dictEnd == std::string::npos) return;
        plist.insert(dictEnd, "\t<key>" + escapeXmlAttribute(key) + "</key>\n" + valueXml);
    }

    // the folder chosen for an export event, and the kind
    std::vector<std::string> exportEventArgs(const editor::ExportConfig& config) {
        const fs::path& folder = (config.mode == editor::ExportMode::SourceCode) ? config.targetDir : config.destinationDir;
        const char* kind = (config.mode == editor::ExportMode::Desktop) ? "desktop" : (config.mode == editor::ExportMode::Web) ? "web" : "source";
        return {editor::FileUtils::pathToGenericUtf8(folder), kind};
    }

    // the level of a long bracket at text[at], as [[ or [==[; -1 for none
    int longBracket(const std::string& text, size_t at) {
        if (at >= text.size() || text[at] != '[') return -1;
        size_t i = at + 1;
        while (i < text.size() && text[i] == '=') i++;
        return i < text.size() && text[i] == '[' ? static_cast<int>(i - at - 1) : -1;
    }

    size_t skipLong(const std::string& text, size_t at, int level, std::string* inside = nullptr) {
        const std::string close = "]" + std::string(static_cast<size_t>(level), '=') + "]";
        const size_t begin = at + static_cast<size_t>(level) + 2;
        const size_t end = text.find(close, begin);
        if (inside && end != std::string::npos) *inside = text.substr(begin, end - begin);
        return end == std::string::npos ? text.size() : end + close.size();
    }

    size_t skipQuoted(const std::string& text, size_t at, std::string* inside = nullptr) {
        size_t i = at + 1;
        while (i < text.size() && text[i] != text[at] && text[i] != '\n') {
            if (text[i] == '\\') i++;
            i++;
        }
        if (inside && i < text.size() && text[i] == text[at]) *inside = text.substr(at + 1, i - at - 1);
        return i + 1;
    }

    // as require("ts.util"), not in comments or strings
    std::vector<std::string> requiredModules(const std::string& text) {
        std::vector<std::string> modules;
        size_t i = 0;
        while (i < text.size()) {
            const char c = text[i];
            if (c == '-' && i + 1 < text.size() && text[i + 1] == '-') {
                const int level = longBracket(text, i + 2);
                i = level >= 0 ? skipLong(text, i + 2, level) : text.find('\n', i);
                if (i == std::string::npos) break;
            } else if (c == '"' || c == '\'') {
                i = skipQuoted(text, i);
            } else if (c == '[' && longBracket(text, i) >= 0) {
                i = skipLong(text, i, longBracket(text, i));
            } else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
                const size_t start = i;
                while (i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_')) i++;
                const char before = start > 0 ? text[start - 1] : ' ';
                if (text.compare(start, i - start, "require") != 0 || before == '.' || before == ':') continue;
                size_t next = text.find_first_not_of(" \t\r\n", i);
                if (next != std::string::npos && text[next] == '(') next = text.find_first_not_of(" \t\r\n", next + 1);
                if (next == std::string::npos) break;
                std::string module;
                if (text[next] == '"' || text[next] == '\'') {
                    i = skipQuoted(text, next, &module);
                } else if (longBracket(text, next) >= 0) {
                    i = skipLong(text, next, longBracket(text, next), &module);
                }
                if (!module.empty() && module.size() < 256) modules.push_back(module);
            } else {
                i++;
            }
        }
        return modules;
    }

    bool takesProjectAssets(const editor::Project* project, fs::path assets) {
        if (assets.empty()) assets = project->getProjectPath();
        if (assets.is_relative()) assets = project->getProjectPath() / assets;
        std::error_code ec;
        std::error_code projectEc;
        const fs::path chosen = fs::weakly_canonical(assets, ec);
        const fs::path own = fs::weakly_canonical(project->getAssetsPath(), projectEc);
        return !ec && !projectEc && chosen == own;
    }

    // beforeExport may write files, imported next; both can stop
    std::string preparePlugins(const editor::Project* project, const editor::ExportConfig& config) {
        const std::string stopped = editor::getEditorHost().runPluginEvent("beforeExport", exportEventArgs(config));
        if (!stopped.empty() || !takesProjectAssets(project, config.assetsDir)) return stopped;
        return editor::getEditorHost().importPluginAssets();
    }

}

editor::Exporter::Exporter() {
}

editor::Exporter::~Exporter() {
    shutdown();
}

void editor::Exporter::shutdown() {
    cancelExport();
    if (exportThread.joinable()) {
        exportThread.join();
    }
}

void editor::Exporter::setProgress(const std::string& step, float value) {
    std::lock_guard<std::mutex> lock(progressMutex);
    progress.currentStep = step;
    progress.overallProgress = value * progressScale;
    progress.detailLine.clear();
}

void editor::Exporter::setProgressRaw(const std::string& step, float value) {
    std::lock_guard<std::mutex> lock(progressMutex);
    progress.currentStep = step;
    progress.overallProgress = value;
    progress.detailLine.clear();
}

void editor::Exporter::setDetail(const std::string& line) {
    std::lock_guard<std::mutex> lock(progressMutex);
    progress.detailLine = line;
}

void editor::Exporter::setError(const std::string& message) {
    std::lock_guard<std::mutex> lock(progressMutex);
    progress.failed = true;
    progress.errorMessage = message;
    if (isCancelled()) {
        Out::warning("Export cancelled");
    } else {
        Out::error("Export failed: %s", message.c_str());
    }
}

editor::ExportProgress editor::Exporter::getProgress() const {
    std::lock_guard<std::mutex> lock(progressMutex);
    return progress;
}

bool editor::Exporter::isRunning() const {
    std::lock_guard<std::mutex> lock(progressMutex);
    return progress.started && !progress.finished && !progress.failed;
}

void editor::Exporter::cancelExport() {
    cancelRequested.store(true);
    commandRunner.cancel();
}

bool editor::Exporter::isCancelled() const {
    return cancelRequested.load();
}

void editor::Exporter::startExport(Project* proj, const ExportConfig& cfg) {
    if (exportThread.joinable()) {
        exportThread.join();
    }

    const std::string stopped = preparePlugins(proj, cfg);
    pluginExclusions = getEditorHost().getExportExclusions();
    // as the copies walk it, through links and ".."
    std::error_code rootEc;
    pluginRoot = fs::weakly_canonical(proj->getProjectPath(), rootEc);
    if (rootEc) pluginRoot = proj->getProjectPath();

    this->project = proj;
    this->config = cfg;
    cancelRequested.store(false);
    commandRunner.resetCancel();
    {
        std::lock_guard<std::mutex> lock(progressMutex);
        this->progress = ExportProgress();
        this->progress.started = true;
    }
    if (!stopped.empty()) {
        setError(stopped);
        return;
    }

    // Launch export process in a separate thread so UI does not block
    exportThread = std::thread(&Exporter::runExport, this);
}

bool editor::Exporter::exportProject(Project* proj, const ExportConfig& cfg) {
    if (exportThread.joinable()) {
        exportThread.join();
    }

    const std::string stopped = preparePlugins(proj, cfg);
    pluginExclusions = getEditorHost().getExportExclusions();
    // as the copies walk it, through links and ".."
    std::error_code rootEc;
    pluginRoot = fs::weakly_canonical(proj->getProjectPath(), rootEc);
    if (rootEc) pluginRoot = proj->getProjectPath();

    this->project = proj;
    this->config = cfg;
    cancelRequested.store(false);
    commandRunner.resetCancel();
    {
        std::lock_guard<std::mutex> lock(progressMutex);
        this->progress = ExportProgress();
        this->progress.started = true;
    }
    if (!stopped.empty()) {
        setError(stopped);
        return false;
    }

    runExport();

    std::lock_guard<std::mutex> lock(progressMutex);
    return progress.finished && !progress.failed;
}

bool editor::Exporter::generateShaders(const ExportConfig& cfg) {
    if (exportThread.joinable()) {
        exportThread.join();
    }

    this->project = nullptr;
    this->config = cfg;
    cancelRequested.store(false);
    commandRunner.resetCancel();
    {
        std::lock_guard<std::mutex> lock(progressMutex);
        this->progress = ExportProgress();
        this->progress.started = true;
    }

    runExport();

    std::lock_guard<std::mutex> lock(progressMutex);
    return progress.finished && !progress.failed;
}

void editor::Exporter::runExport() {
    const bool shaderGenerationOnly = (project == nullptr);
    const bool buildMode = !shaderGenerationOnly && config.mode != ExportMode::SourceCode;

    // The scene sources describe the FBX imports that ship, so none may change mid-export
    struct FbxImportPause {
        Project* project;
        explicit FbxImportPause(Project* project): project(project) {
            if (project) project->setFbxImportsPaused(true);
        }
        ~FbxImportPause() {
            if (project) project->setFbxImportsPaused(false);
        }
    } fbxImportPause(project);

    // Generation steps report progress in the [0,1] SourceCode range; for build
    // modes they occupy the first half, leaving the rest for configure/build/collect.
    progressScale = buildMode ? 0.5f : 1.0f;

    if (buildMode) {
        if (!prepareCacheTarget()) return;
    } else {
        if (!checkTargetDir()) return;
    }
    if (isCancelled()) { setError("Export cancelled"); return; }

    if (shaderGenerationOnly) {
        if (!buildAndSaveShaders()) return;
        if (isCancelled()) { setError("Export cancelled"); return; }

        setProgress("Shader generation complete", 1.0f);
        {
            std::lock_guard<std::mutex> lock(progressMutex);
            progress.finished = true;
        }
        Out::info("Shaders generated successfully at: %s", config.targetDir.string().c_str());
        return;
    }

    setProgress("Checking plugins...", 0.03f);
    if (isCancelled()) { setError("Export cancelled"); return; }
    warnedLinks.clear();
    if (!collectPlugins()) return;
    if (!loadAndSaveAllScenes()) return;
    resolveShaderKeys();
    if (isCancelled()) { setError("Export cancelled"); return; }
    if (!copyGenerated()) return;
    if (isCancelled()) { setError("Export cancelled"); return; }
    // Lua before assets, which skips the sources the lua tree took
    collectLeftOutSources();
    if (!copyLua()) return;
    if (!copyPluginLua()) return;
    if (isCancelled()) { setError("Export cancelled"); return; }
    if (!copyAssets()) return;
    if (isCancelled()) { setError("Export cancelled"); return; }
    if (!compressImages()) return;
    if (isCancelled()) { setError("Export cancelled"); return; }
    if (!copyCppScripts()) return;
    if (isCancelled()) { setError("Export cancelled"); return; }
    if (!copyPlugins()) return;
    if (isCancelled()) { setError("Export cancelled"); return; }
    if (!copyEngine()) return;
    if (isCancelled()) { setError("Export cancelled"); return; }
    if (!buildAndSaveShaders()) return;
    if (config.mode == ExportMode::SourceCode) {
        if (isCancelled()) { setError("Export cancelled"); return; }
        if (!collectSourceResourcePack()) return;
    }

    if (buildMode) {
        if (isCancelled()) { setError("Export cancelled"); return; }
        if (!configureBuild()) return;
        if (isCancelled()) { setError("Export cancelled"); return; }
        if (!runBuild()) return;
        if (isCancelled()) { setError("Export cancelled"); return; }
        bool collected = (config.mode == ExportMode::Desktop)
            ? collectDesktopArtifacts()
            : collectWebArtifacts();
        if (!collected) return;
        if (isCancelled()) { setError("Export cancelled"); return; }

        setProgressRaw("Export complete", 1.0f);
        {
            std::lock_guard<std::mutex> lock(progressMutex);
            progress.finished = true;
        }
        Out::info("Project exported successfully to: %s", config.destinationDir.string().c_str());
        editor::getEditorHost().postPluginEvent("afterExport", exportEventArgs(config));
        return;
    }

    if (isCancelled()) { setError("Export cancelled"); return; }

    setProgress("Export complete", 1.0f);
    {
        std::lock_guard<std::mutex> lock(progressMutex);
        progress.finished = true;
    }
    Out::info("Project exported successfully to: %s", config.targetDir.string().c_str());
    editor::getEditorHost().postPluginEvent("afterExport", exportEventArgs(config));
}

// Runs after loadAndSaveAllScenes(): saving a scene refreshes its cached keys, so
// scenes that were closed or outdated have contributed before the overrides apply.
void editor::Exporter::resolveShaderKeys() {
    if (!project) {
        return;
    }

    std::set<ShaderKey> keys;
    if (!config.shaderKeysOverride.empty()) {
        for (ShaderKey key : config.shaderKeysOverride) {
            keys.insert(ShaderPool::normalizeKey(key));
        }
    } else {
        std::string staleScenes;
        for (const auto& sceneProject : project->getScenes()) {
            for (ShaderKey key : sceneProject.shaderKeys) {
                keys.insert(ShaderPool::normalizeKey(key));
            }
            if (sceneProject.shaderKeysStale) {
                staleScenes += (staleScenes.empty() ? "" : ", ") + sceneProject.name;
            }
        }
        if (!staleScenes.empty()) {
            Out::warning("Shader keys of %s may be out of date, and the exported project exits if it needs a missing shader. Open and save these scenes in the editor to update them.", staleScenes.c_str());
        }
    }
    for (ShaderKey key : config.shaderAdditions) {
        keys.insert(ShaderPool::normalizeKey(key));
    }
    for (ShaderKey key : config.shaderExclusions) {
        keys.erase(ShaderPool::normalizeKey(key));
    }

    config.selectedShaderKeys = std::move(keys);
}

fs::path editor::Exporter::getExportProjectRoot() const {
    return config.targetDir / "project";
}

fs::path editor::Exporter::getAssetsSourceDir() const {
    fs::path assetsSrc = config.assetsDir;
    if (assetsSrc.empty()) {
        assetsSrc = project->getProjectPath();
    }
    if (assetsSrc.is_relative()) {
        assetsSrc = project->getProjectPath() / assetsSrc;
    }

    std::error_code ec;
    return fs::weakly_canonical(assetsSrc, ec);
}

fs::path editor::Exporter::getLuaSourceDir() const {
    fs::path luaSrc = config.luaDir;
    if (luaSrc.empty()) {
        return {};
    }
    if (luaSrc.is_relative()) {
        luaSrc = project->getProjectPath() / luaSrc;
    }

    std::error_code ec;
    return fs::weakly_canonical(luaSrc, ec);
}

// This export's folders, or one another export left in the project
bool editor::Exporter::isExportDir(const fs::directory_entry& entry) const {
    std::error_code ec;
    if (!entry.is_directory(ec)) return false;

    const fs::path& dir = entry.path();
    if (fs::equivalent(dir, config.targetDir, ec) || fs::equivalent(dir, config.destinationDir, ec)) return true;

    const std::string appName = getAppName();
    return fs::is_regular_file(dir / "doriax.py", ec) || fs::is_regular_file(dir / (appName + ".wasm"), ec) ||
           fs::is_regular_file(dir / appName, ec) || fs::is_regular_file(dir / (appName + ".exe"), ec);
}

std::string editor::Exporter::getAppName() const {
    if (project->getName().empty()) {
        return "doriax-project";
    }
    return Factory::toIdentifier(project->getName());
}

fs::path editor::Exporter::getBuildCacheDir() const {
    return project->getProjectInternalPath() / "export" / (config.mode == ExportMode::Desktop ? "desktop" : "web");
}

std::string editor::Exporter::getEffectiveGenerator() const {
    if (!config.cmakeGenerator.empty()) {
        return config.cmakeGenerator;
    }
    const char* envGenerator = std::getenv("CMAKE_GENERATOR");
    return envGenerator ? envGenerator : "";
}

bool editor::Exporter::shouldSkipExportSupportFile(const fs::path& relativePath) {
    return relativePath == "CMakeLists.txt" || relativePath == "ProjectBuild.cmake"
        || relativePath == "CMakeUserPresets.json" || relativePath.filename() == "AGENTS.md";
}

bool editor::Exporter::isCppHeaderFile(const fs::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    static const std::set<std::string> headerExtensions = {
        ".h", ".hpp", ".hh", ".hxx", ".h++", ".inl", ".ipp", ".tpp"
    };
    return headerExtensions.count(ext) > 0;
}

bool editor::Exporter::isCppSourceFile(const fs::path& path) {
    // C++ scripts are exported to project/scripts by copyCppScripts(); they must
    // never be duplicated into the assets or lua trees. The exported build globs
    // every .cpp under the project root recursively, so a stray source file in
    // both assets and lua would compile twice and break linking with multiple
    // definition errors. Filter by extension so unregistered/orphan scripts are
    // skipped too (not only those attached to a scene).
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    static const std::set<std::string> sourceExtensions = {
        ".cpp", ".cc", ".cxx", ".c++", ".c"
    };
    return sourceExtensions.count(ext) > 0 || isCppHeaderFile(path);
}

bool editor::Exporter::isLuaExportFile(const fs::path& path) {
    // The lua directory carries the scripts and the data files they can read
    // at runtime; assets and C++ scripts ship through their own copy steps.
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    static const std::set<std::string> luaExtensions = {
        ".lua", ".luac", ".json", ".txt", ".csv", ".tsv", ".xml", ".ini", ".cfg", ".conf", ".toml", ".dat"
    };
    return luaExtensions.count(ext) > 0;
}

bool editor::Exporter::isLuaSourceFile(const fs::path& path) {
    // Only the lua tree needs these; every platform puts it on the "lua://" lookup path
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return ext == ".lua" || ext == ".luac";
}

bool editor::Exporter::checkTargetDir() {
    setProgress("Checking target directory...", 0.0f);

    if (config.targetDir.empty()) {
        setError("Target directory not specified");
        return false;
    }

    std::error_code ec;
    // the export can go inside these, but as one of them it would copy itself
    const fs::path target = fs::weakly_canonical(config.targetDir, ec);
    if (project && !ec && (target == fs::weakly_canonical(project->getProjectPath(), ec) ||
                           target == getAssetsSourceDir() || target == getLuaSourceDir())) {
        setError("Target directory cannot be the project, assets or Lua directory");
        return false;
    }

    if (!fs::exists(config.targetDir, ec)) {
        fs::create_directories(config.targetDir, ec);
        if (ec) {
            setError("Failed to create target directory: " + ec.message());
            return false;
        }
    }

    if (project && !config.overwriteTarget && !fs::is_empty(config.targetDir, ec)) {
        setError("Target directory is not empty");
        return false;
    }

    return true;
}

bool editor::Exporter::prepareCacheTarget() {
    setProgress("Preparing build cache...", 0.0f);

    if (config.destinationDir.empty()) {
        setError("Destination directory not specified");
        return false;
    }

    config.targetDir = getBuildCacheDir();

    std::error_code ec;
    fs::create_directories(config.targetDir, ec);
    if (ec) {
        setError("Failed to create build cache directory: " + ec.message());
        return false;
    }

    // Stale generated sources from renamed/deleted scenes would be picked up by
    // the exported CMake's recursive glob and break the link, so the (small)
    // project tree is wiped and fully re-copied every export. The engine tree is
    // kept and synced with copyTreeIfChanged() so the build stays incremental.
    fs::remove_all(getExportProjectRoot(), ec);
    if (ec) {
        setError("Failed to clear cached project sources: " + ec.message());
        return false;
    }

    return true;
}

bool editor::Exporter::configureBuild() {
    setProgressRaw("Configuring build...", 0.5f);

    if (isCancelled()) { setError("Export cancelled"); return false; }

    const fs::path buildDir = config.targetDir / "build";

    // Only explicit VS kits are pinned. Default export may freely select a
    // different toolchain because it rebuilds the engine from source.
    const std::string platform = config.mode == ExportMode::Desktop
        ? Generator::getGeneratorPlatform(config.cmakeGenerator) : "";
    std::string emcmake;
    std::string webNinja;
    std::string kitId;
    if (config.mode == ExportMode::Web) {
        EmsdkInfo emsdk = detectEmsdk(config.emsdkPath);
        if (!emsdk.found) {
            setError("Emscripten SDK not found. Configure it in Editor Settings > Web, set EMSDK, or add emcmake to PATH.");
            return false;
        }
        emcmake = emsdk.emcmake;
        Out::info("Using Emscripten %s", emsdk.description.c_str());
        kitId = "web\n" + emcmake + "\n" + config.buildType + "\n" + config.graphicBackend;
#ifdef _WIN32
        // emcmake looks for Ninja only on PATH, where Visual Studio does not put its own
        webNinja = CommandRunner::findNinja();
        if (!webNinja.empty()) kitId += "\n" + webNinja;
#endif
    } else {
        std::string effectiveGenerator = getEffectiveGenerator();
        // The Xcode generator builds a macOS .app bundle (MACOSX_BUNDLE in the
        // engine CMake), whose layout artifact collection does not handle and
        // whose assets would need embedding into the bundle. Every other
        // generator on macOS uses the sokol backend with a plain executable.
        if (effectiveGenerator == "Xcode") {
            if (config.cmakeGenerator.empty()) {
                setError("Desktop export does not support the Xcode generator (it produces an app bundle). Unset the CMAKE_GENERATOR environment variable to use the default toolchain.");
            } else {
                setError("Desktop export does not support the Xcode generator (it produces an app bundle). Clear the generator in Editor Settings to use the default toolchain.");
            }
            return false;
        }
        kitId = "desktop\n" + effectiveGenerator + "\n" + config.cmakeCCompiler + "\n" + config.cmakeCxxCompiler + "\n" + config.buildType + "\n" + config.graphicBackend;
        if (!platform.empty()) kitId += "\n" + platform;
    }

    // CMake cannot switch generators or toolchains in place and its cache pins
    // the export path: wipe the build tree whenever the kit differs.
    kitId += "\n" + config.targetDir.lexically_normal().generic_string();

    std::error_code ec;
    const fs::path kitMarker = buildDir / ".doriax_export_kit";
    if (fs::exists(buildDir, ec)) {
        std::string prevKit;
        {
            std::ifstream f(kitMarker);
            if (f.is_open()) {
                prevKit.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            }
        }
        if (prevKit != kitId) {
            Out::warning("Build settings or export location changed. Cleaning export build directory...");
            fs::remove_all(buildDir, ec);
            if (ec) {
                setError("Failed to clean export build directory: " + ec.message());
                return false;
            }
        }
    }

    // CMake re-parses stored paths treating backslashes as escapes; it accepts
    // forward slashes on every platform (see Generator::configureCMake).
    auto toCMakePath = [](const std::string& p) {
        std::string out = p;
        std::replace(out.begin(), out.end(), '\\', '/');
        return out;
    };

    std::string cmd;
    if (config.mode == ExportMode::Web) {
        // The emcmake wrapper injects the Emscripten toolchain file; the
        // subsequent cmake --build needs no wrapper. emcmake resolves the cmake
        // it wraps itself, so the editor override does not apply here.
        // Keep the SDK wrapper: it selects Python using the SDK environment.
        // Calling emcmake.py with an arbitrary system python3 can break a
        // correctly configured SDK and does not fix an outdated interpreter.
        cmd = "\"" + toCMakePath(emcmake) + "\" cmake ";
        if (!webNinja.empty()) {
            cmd += "-G Ninja -DCMAKE_MAKE_PROGRAM=\"" + toCMakePath(webNinja) + "\" ";
        }
    } else {
        cmd = Generator::cmakeExecutable() + " ";
        if (!config.cmakeGenerator.empty()) {
            cmd += "-G \"" + config.cmakeGenerator + "\" ";
        }
        if (!platform.empty()) {
            cmd += "-A " + platform + " ";
        }
        if (!config.cmakeCCompiler.empty()) {
            cmd += "-DCMAKE_C_COMPILER=\"" + toCMakePath(config.cmakeCCompiler) + "\" ";
        }
        if (!config.cmakeCxxCompiler.empty()) {
            cmd += "-DCMAKE_CXX_COMPILER=\"" + toCMakePath(config.cmakeCxxCompiler) + "\" ";
        }
    }
    cmd += "-DCMAKE_BUILD_TYPE=" + config.buildType + " ";
    if (!config.graphicBackend.empty()) {
        cmd += "-DGRAPHIC_BACKEND=" + config.graphicBackend + " ";
    }
    cmd += "\"" + toCMakePath(config.targetDir.string()) + "\" ";
    cmd += "-B \"" + toCMakePath(buildDir.string()) + "\"";

    if (config.mode == ExportMode::Desktop) {
        cmd = CommandRunner::msvcEnvPrefix(getEffectiveGenerator()) + cmd;
    }

    Out::info("Configuring export build: %s", cmd.c_str());
    bool incompatiblePython = false;
    bool ok = commandRunner.run(cmd, config.targetDir, [this, &incompatiblePython](const std::string& line) {
        if (line.find("TypeError: 'type' object is not subscriptable") != std::string::npos) {
            incompatiblePython = true;
        }
        Out::build("%s", line.c_str());
        setDetail(line);
    });

    if (!ok) {
        if (isCancelled()) {
            setError("Export cancelled");
        } else if (config.mode == ExportMode::Web && incompatiblePython) {
            setError("Emscripten failed with an incompatible Python interpreter. Activate the SDK environment and restart the editor from that terminal. Check EMSDK_PYTHON and use a Python version supported by your installed SDK. See Output for the traceback.");
        } else {
            setError("Build configuration failed. See the Output window for details.");
        }
        return false;
    }

    fs::create_directories(buildDir, ec);
    std::ofstream f(kitMarker);
    if (f.is_open()) {
        f << kitId;
    }

    return true;
}

bool editor::Exporter::runBuild() {
    setProgressRaw("Compiling project...", BUILD_PROGRESS_START);

    if (isCancelled()) { setError("Export cancelled"); return false; }

    const fs::path buildDir = config.targetDir / "build";

    unsigned int jobs = config.buildJobs == 0 ? Generator::getAutomaticParallelBuildJobs() : config.buildJobs;
    jobs = std::min(jobs, Generator::getMaxParallelBuildJobs());

    // A Web tree was configured by the cmake emcmake picked, and driving its
    // build with a different one either fails or reconfigures the tree.
    const std::string cmakeCmd = config.mode == ExportMode::Web
        ? std::string("cmake")
        : Generator::cmakeExecutable();

    std::string cmd = cmakeCmd + " --build \"" + buildDir.string() + "\" --config " + config.buildType + " --parallel " + std::to_string(jobs);
    if (config.mode == ExportMode::Desktop) {
        // The build step invokes the compiler/linker, so it needs the same
        // MSVC environment as configure.
        cmd = CommandRunner::msvcEnvPrefix(getEffectiveGenerator()) + cmd;
    }

    // Initialization only predicts the work denominator. Do not advance the
    // bar until MSBuild confirms work by emitting a source filename.
    MsBuildProgress msBuildProgress(buildDir, config.buildType);

    Out::info("Building export with %u parallel jobs...", jobs);
    std::vector<std::string> errors;
    bool ok = commandRunner.run(cmd, buildDir, [this, &msBuildProgress, &errors](const std::string& line) {
        Out::build("%s", line.c_str());
        CommandRunner::collectBuildError(line, errors);
        float fraction = 0.0f;
        bool hasProgress = parseBuildProgress(line, fraction);
        float buildEnd = BUILD_PROGRESS_END;
        if (!hasProgress && msBuildProgress.consumeLine(line, fraction)) {
            hasProgress = true;
            buildEnd = MSBUILD_COMPILE_END;
        }
        {
            std::lock_guard<std::mutex> lock(progressMutex);
            progress.detailLine = line;
            if (hasProgress) {
                progress.overallProgress = BUILD_PROGRESS_START
                    + (buildEnd - BUILD_PROGRESS_START) * fraction;
            }
        }
    });

    if (!ok) {
        if (isCancelled()) {
            setError("Export cancelled");
        } else if (errors.empty()) {
            setError("Build failed. See the Output window for details.");
        } else {
            // repeated at the end, where the warnings don't bury them
            for (const std::string& error : errors) {
                Out::error("%s", error.c_str());
            }
            setError("Build failed: " + errors.front() + "\nSee the Output window for details.");
        }
        return false;
    }

    return true;
}

bool editor::Exporter::collectDesktopArtifacts() {
    setProgressRaw("Copying artifacts...", 0.95f);

    const fs::path buildDir = config.targetDir / "build";
    std::string exeName = getAppName();
#ifdef _WIN32
    exeName += ".exe";
#endif

    std::error_code ec;
    const fs::path projectRoot = getExportProjectRoot();
    fs::path exePath = buildDir / exeName;
    if (!fs::exists(exePath, ec)) {
        // Multi-config generators (Visual Studio) place binaries in a per-config subdir.
        fs::path configExePath = buildDir / config.buildType / exeName;
        if (fs::exists(configExePath, ec)) {
            exePath = configExePath;
        } else if (fs::exists(buildDir / (getAppName() + ".app"), ec)
                   || fs::exists(buildDir / config.buildType / (getAppName() + ".app"), ec)) {
            // A stale Xcode-configured cache can slip past the generator guard.
            setError("The build produced an app bundle, which Desktop export does not support. Delete the project's .doriax/export/desktop folder and export again with the default toolchain.");
            return false;
        } else {
            setError("Built executable not found at: " + exePath.string() + " or " + configExePath.string());
            return false;
        }
    }

    fs::create_directories(config.destinationDir, ec);
    if (ec) {
        setError("Failed to create destination directory: " + ec.message());
        return false;
    }

    fs::copy_file(exePath, config.destinationDir / exeName, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        setError("Failed to copy executable: " + ec.message());
        return false;
    }

    const std::string platform = NativePlugins::getHostPlatform();
    for (const NativePluginInfo& plugin : plugins) {
        if (!plugin.buildsCppFor(platform)) continue;
        const fs::path dir = plugin.getCppDir() / "bin" / platform;
        for (const fs::path& library : NativePlugins::listFiles(dir, {})) {
            fs::copy_file(dir / library, config.destinationDir / library.filename(), fs::copy_options::overwrite_existing, ec);
            if (ec) {
                setError("Failed to copy " + FileUtils::pathToUtf8(library.filename()) + " of the " + plugin.name + " plugin: " + ec.message());
                return false;
            }
        }
    }

    bool packCreated = false;
    if (config.packNativeResources) {
        if (!writeNativeResourcePack(config.destinationDir / RESOURCE_PACK_FILENAME, packCreated)) {
            return false;
        }
    } else {
        if (!removeResourcePack(config.destinationDir / RESOURCE_PACK_FILENAME)) {
            return false;
        }
    }

    if (isCancelled()) {
        // A committed pack stays: nothing else in the destination holds the resources
        setError("Export cancelled");
        return false;
    }

    if (packCreated) {
        for (const char* dir : {"assets", "lua"}) {
            ec.clear();
            fs::remove_all(config.destinationDir / dir, ec);
            if (ec) {
                setError(std::string("Failed to remove unpacked ") + dir + ": " + ec.message());
                return false;
            }
        }
    } else {
        // The desktop runtime looks for "assets" and "lua" next to the executable, so
        // ship them there.
        for (const char* dir : {"assets", "lua"}) {
            fs::path src = projectRoot / dir;
            if (!fs::exists(src, ec)) continue;
            copyTree(src, config.destinationDir / dir, ec);
            if (ec) {
                setError(std::string("Failed to copy ") + dir + ": " + ec.message());
                return false;
            }
        }
    }

#if defined(__linux__)
    const std::string settingsCommand = Generator::cmakeExecutable() + " -DAPP_FILE=\""
        + (fs::absolute(config.destinationDir) / exeName).string() + "\" -DWEB=OFF -P \""
        + (projectRoot / "export-settings" / "apply.cmake").string() + "\"";
    if (!commandRunner.run(settingsCommand, config.targetDir, [](const std::string& line) { Out::build("%s", line.c_str()); })) {
        setError("Failed to generate Linux launcher");
        return false;
    }
#endif

    return true;
}

// Clears a pack and the temporary an interrupted write may have left beside it.
bool editor::Exporter::removeResourcePack(const fs::path& packPath) {
    std::error_code ec;
    for (const fs::path& path : {packPath, packPath.parent_path() / RESOURCE_PACK_TEMP_FILENAME}) {
        fs::remove(path, ec);
        if (ec) {
            setError("Failed to remove " + path.string() + ": " + ec.message());
            return false;
        }
    }

    return true;
}

bool editor::Exporter::writeNativeResourcePack(const fs::path& outputPath, bool& created) {
    setProgressRaw("Packing resources...", 0.95f);

    created = false;
    std::vector<ResourcePackBuildEntry> entries;
    const fs::path projectRoot = getExportProjectRoot();

    // Written aside and renamed, so a half-written pack is never left for the cleanup
    const fs::path tempPath = outputPath.parent_path() / RESOURCE_PACK_TEMP_FILENAME;

    // Sizing pass: paths and sizes settle the header, so no bytes are read yet
    std::error_code ec;
    for (const char* rootName : {"assets", "lua"}) {
        const fs::path root = projectRoot / rootName;

        fs::recursive_directory_iterator files(root, fs::directory_options::skip_permission_denied, ec);
        if (ec == std::errc::no_such_file_or_directory) continue;
        if (ec) {
            setError(std::string("Failed to read exported ") + rootName + " directory: " + ec.message());
            return false;
        }

        for (fs::recursive_directory_iterator end; files != end; files.increment(ec)) {
            if (isCancelled()) {
                setError("Export cancelled");
                return false;
            }

            const fs::path filePath = files->path();
            const bool regular = files->is_regular_file(ec);
            if (ec) {
                setError("Failed to read resource for pack: " + filePath.string() + ": " + ec.message());
                return false;
            }
            if (!regular || !FileUtils::isNarrowPath(filePath)) continue;
            // A pack left by an earlier export into the same directory is replaced, not packed
            if (filePath == outputPath || filePath == tempPath) continue;

            fs::path relPath = fs::relative(filePath, projectRoot, ec);
            if (ec || relPath.empty()) {
                setError("Failed to resolve resource path for pack: " + filePath.string());
                return false;
            }

            ResourcePackBuildEntry entry;
            entry.path = relPath.generic_string();
            if (entry.path.size() > UINT16_MAX) {
                setError("Resource path is too long for pack: " + entry.path);
                return false;
            }

            const uintmax_t fileSize = fs::file_size(filePath, ec);
            if (ec) {
                setError("Failed to read resource size for pack: " + filePath.string() + ": " + ec.message());
                return false;
            }
            // Data::open() reports lengths as unsigned int
            if (fileSize > UINT32_MAX) {
                setError("Resource is too large to pack: " + filePath.string());
                return false;
            }

            entry.source = filePath;
            entry.size = static_cast<uint64_t>(fileSize);
            deriveObfuscation(entry);

            entries.push_back(std::move(entry));
        }
        // increment() lands on end when it fails, so the loop condition exits first
        if (ec) {
            setError(std::string("Failed to walk exported ") + rootName + " directory: " + ec.message());
            return false;
        }
    }

    if (entries.empty()) {
        return removeResourcePack(outputPath);
    }

    std::sort(entries.begin(), entries.end(), [](const ResourcePackBuildEntry& a, const ResourcePackBuildEntry& b) {
        return a.path < b.path;
    });

    // magic + count, then per entry: u16 path length, path, u64 offset, u64 size, u8 key, u32 shift
    uint64_t offset = sizeof(RESOURCE_PACK_MAGIC) + 4;
    for (const auto& entry : entries) {
        offset += 2 + entry.path.size() + 8 + 8 + 1 + 4;
    }
    for (auto& entry : entries) {
        entry.offset = offset;
        offset += entry.size;
    }

    if (offset > MAX_RESOURCE_PACK_SIZE) {
        setError("Packed resources exceed the 2 GiB limit. Disable Native Resource Pack in Project Settings.");
        return false;
    }

    fs::create_directories(outputPath.parent_path(), ec);
    if (ec) {
        setError("Failed to create resource pack directory: " + ec.message());
        return false;
    }

    std::ofstream out(tempPath, std::ios::binary);
    if (!out) {
        setError("Failed to create resource pack: " + tempPath.string());
        return false;
    }

    out.write(RESOURCE_PACK_MAGIC, sizeof(RESOURCE_PACK_MAGIC));
    writeU32(out, static_cast<uint32_t>(entries.size()));

    for (const auto& entry : entries) {
        writeU16(out, static_cast<uint16_t>(entry.path.size()));
        out.write(entry.path.data(), static_cast<std::streamsize>(entry.path.size()));
        writeU64(out, entry.offset);
        writeU64(out, entry.size);
        writeU8(out, entry.key);
        writeU32(out, entry.shift);
    }

    // Write pass: one resource in memory at a time, so packing does not scale with the project
    std::vector<unsigned char> data;
    bool bodiesWritten = true;
    for (const auto& entry : entries) {
        if (isCancelled()) {
            setError("Export cancelled");
            bodiesWritten = false;
            break;
        }
        if (!readWholeFile(entry.source, data)) {
            setError("Failed to read resource for pack: " + entry.source.string());
            bodiesWritten = false;
            break;
        }
        if (data.size() != entry.size) {
            setError("Resource changed while packing: " + entry.source.string());
            bodiesWritten = false;
            break;
        }

        obfuscate(data, entry.key, entry.shift);
        if (!data.empty()) {
            out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
    }

    // A flush failure only surfaces on close, and Windows will not remove an open file
    out.close();
    if (bodiesWritten && !out) {
        setError("Failed to write resource pack: " + tempPath.string());
        bodiesWritten = false;
    }
    if (!bodiesWritten) {
        fs::remove(tempPath, ec);
        return false;
    }

    if (isCancelled()) {
        fs::remove(tempPath, ec);
        setError("Export cancelled");
        return false;
    }

    fs::rename(tempPath, outputPath, ec);
    if (ec) {
        setError("Failed to replace resource pack: " + ec.message());
        fs::remove(tempPath, ec);
        return false;
    }

    created = true;
    return true;
}

bool editor::Exporter::collectSourceResourcePack() {
    const fs::path projectRoot = getExportProjectRoot();
    const fs::path assetsDir = projectRoot / "assets";
    const fs::path luaDir = projectRoot / "lua";
    const fs::path packPath = assetsDir / RESOURCE_PACK_FILENAME;

    // Overwriting an earlier export keeps its files, and a pack shadows the loose trees
    if (!config.packNativeResources) {
        return removeResourcePack(packPath);
    }

    bool packCreated = false;
    if (!writeNativeResourcePack(packPath, packCreated)) {
        return false;
    }
    if (!packCreated) {
        return true;
    }

    if (isCancelled()) {
        removeResourcePack(packPath);
        setError("Export cancelled");
        return false;
    }

    // Only the pack ships, but the lua directory itself stays: the exported Xcode
    // workspace lists it as a resource folder and fails the build when it is missing.
    std::error_code ec;
    std::vector<fs::path> removable;
    if (!collectPackedTreeEntries(assetsDir, removable, packPath)) return false;
    if (!collectPackedTreeEntries(luaDir, removable)) return false;

    for (const fs::path& path : removable) {
        fs::remove_all(path, ec);
        if (ec) {
            setError("Failed to remove unpacked resource after packing: " + path.string() + ": " + ec.message());
            return false;
        }
    }

    return true;
}

// Gathers a packed tree's contents before anything is removed, so the walk never
// mutates the directory it is reading. The directory itself is left in place.
bool editor::Exporter::collectPackedTreeEntries(const fs::path& dir, std::vector<fs::path>& out, const fs::path& keep) {
    std::error_code ec;
    fs::directory_iterator entries(dir, ec);
    if (ec == std::errc::no_such_file_or_directory) return true;

    for (fs::directory_iterator end; !ec && entries != end; entries.increment(ec)) {
        if (!keep.empty() && entries->path() == keep) continue;

        out.push_back(entries->path());
    }
    if (ec) {
        setError("Failed to read exported directory " + dir.string() + ": " + ec.message());
        return false;
    }

    return true;
}

bool editor::Exporter::collectWebArtifacts() {
    setProgressRaw("Copying artifacts...", 0.95f);

    const fs::path buildDir = config.targetDir / "build";
    const std::string appName = getAppName();

    // The page is index.html, the default entry on hosting platforms
    const std::pair<std::string, std::string> artifacts[] = {
        {appName + ".export.html", "index.html"},
        {appName + ".js", appName + ".js"},
        {appName + ".wasm", appName + ".wasm"},
    };

    std::error_code ec;
    for (const auto& [source, target] : artifacts) {
        if (!fs::exists(buildDir / source, ec)) {
            setError("Built web output not found: " + (buildDir / source).string());
            return false;
        }
    }

    fs::create_directories(config.destinationDir, ec);
    if (ec) {
        setError("Failed to create destination directory: " + ec.message());
        return false;
    }

    for (const auto& [source, target] : artifacts) {
        fs::copy_file(buildDir / source, config.destinationDir / target, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            setError("Failed to copy " + target + ": " + ec.message());
            return false;
        }
    }

    const fs::path favicon = buildDir / "favicon.png";
    if (fs::exists(favicon, ec)) {
        fs::copy_file(favicon, config.destinationDir / "favicon.png", fs::copy_options::overwrite_existing, ec);
    } else {
        fs::remove(config.destinationDir / "favicon.png", ec);
    }
    if (ec) { setError("Failed to update web favicon: " + ec.message()); return false; }

    // The .data preload bundle exists only when the project has assets or lua.
    fs::path dataSrc = buildDir / (appName + ".data");
    if (fs::exists(dataSrc, ec)) {
        fs::copy_file(dataSrc, config.destinationDir / (appName + ".data"), fs::copy_options::overwrite_existing, ec);
    } else {
        fs::remove(config.destinationDir / (appName + ".data"), ec);
    }
    if (ec) { setError("Failed to update " + appName + ".data: " + ec.message()); return false; }

    // Page of earlier versions; if a case-insensitive disk reused Index.html, it only gets the new name
    const fs::path page = config.destinationDir / "index.html";
    const fs::path oldPage = config.destinationDir / (appName + ".html");
    if (oldPage != page && fs::is_regular_file(fs::symlink_status(oldPage, ec))) {
        if (fs::equivalent(oldPage, page, ec)) fs::rename(oldPage, page, ec);
        else if (!ec) fs::remove(oldPage, ec);
        if (ec) { setError("Failed to remove previous " + appName + ".html: " + ec.message()); return false; }
    }

    return true;
}

bool editor::Exporter::clearGenerated() {
    setProgress("Clearing generated directory...", 0.12f);
    // Even a failed remove_all can invalidate the standalone project.
    project->markGeneratedSourcesDirty();

    fs::path generatedDir = project->getProjectInternalPath() / "generated";

    std::error_code ec;
    if (fs::exists(generatedDir, ec)) {
        fs::remove_all(generatedDir, ec);
        if (ec) {
            setError("Failed to clear generated directory: " + ec.message());
            return false;
        }
    }
    fs::create_directories(generatedDir, ec);
    if (ec) {
        setError("Failed to recreate generated directory: " + ec.message());
        return false;
    }

    return true;
}

bool editor::Exporter::loadAndSaveAllScenes() {
    setProgress("Preparing scenes...", 0.05f);
    std::string error;
    auto saveScenes = [this, &error]() {
        std::vector<uint32_t> temporarilyLoaded;
        auto& scenes = project->getScenes();
        auto report = [&](const std::string& step, float value, const std::string& detail = {}) {
            setProgress(step, value);
            setDetail(detail);
            getEditorHost().reportLoadingProgress();
            if (!isCancelled()) return true;
            error = "Export cancelled";
            return false;
        };
        size_t loaded = 0, saved = 0, toLoad = 0, toSave = 0;
        auto reportScene = [&](size_t i, bool saving) {
            const size_t current = saving ? ++saved : ++loaded;
            const size_t total = saving ? toSave : toLoad;
            const std::string step = saving ? "Saving scene " : "Loading scene ";
            return report(step + std::to_string(current) + " of " + std::to_string(total),
                          (saving ? 0.12f : 0.05f) + 0.06f * (current - 1) / total,
                          FileUtils::pathToGenericUtf8(scenes[i].filepath));
        };

        bool ok = false;
        try {
            // before what a missing file stops
            for (const std::string& file : project->findMissingFiles()) {
                Out::warning("Missing file: %s", file.c_str());
            }

            // Imports done before this export reload into the open scenes first
            ok = report("Preparing scenes...", 0.05f) && project->flushModelReloads(error);

            for (const auto& scene : scenes) {
                if (scene.filepath.empty()) continue;
                ++toSave;
                if (!scene.scene) ++toLoad;
            }
            temporarilyLoaded.reserve(toLoad);
            // Load all unloaded scenes (opened=false to avoid UI side-effects)
            for (size_t i = 0; ok && i < scenes.size(); i++) {
                auto& sceneProject = scenes[i];
                if (sceneProject.filepath.empty() || sceneProject.scene) {
                    continue;
                }
                if (!reportScene(i, false)) {
                    ok = false;
                    break;
                }
                if (!project->loadScene(sceneProject.filepath, false, false, true)) {
                    error = "Failed to load scene " + FileUtils::pathToGenericUtf8(sceneProject.filepath);
                    ok = false;
                    break;
                }

                temporarilyLoaded.push_back(sceneProject.id);
            }

            // Every FBX model needs its current import before the sources describe it
            ok = ok && report("Preparing models and sprite sheets...", 0.11f);
            sceneFbxModels.clear();
            ok = ok && project->prepareFbxModelsForExport(error, sceneFbxModels);
            // and every sprite the frames packed now
            sheetImagesLeftOut.clear();
            ok = ok && project->prepareSpriteSheetsForExport(error, sheetImagesLeftOut, getAssetsSourceDir());
            dataImages = project->findDataImages();

            if (ok) {
                ok = report("Preparing scene sources...", 0.12f) && clearGenerated();
                if (ok) {
                    project->updateBundleScriptsProperties();
                    ok = project->saveScenesForExport([&](size_t i) { return reportScene(i, true); }, error);
                }
            }

            const std::string unmade = ok ? project->findUnmadeScript() : std::string();
            if (!unmade.empty()) {
                error = "Cannot export: " + unmade;
                ok = false;
            }

            if (ok) ok = report("Finalizing scene sources...", 0.19f);

            // A disabled backend silently drops its components from the generated sources
            auto warnDroppedPhysics = [&](const char* backend, auto usesBackend) {
                std::string names;
                for (const auto& sceneProject : scenes) {
                    if (sceneProject.scene && usesBackend(sceneProject.scene)) {
                        names += (names.empty() ? "" : ", ") + sceneProject.name;
                    }
                }
                if (!names.empty()) {
                    Out::warning("%s Physics is off, so its bodies, joints and characters are left out of the export. Scenes using them: %s", backend, names.c_str());
                }
            };
            if (!project->isPhysics2DEnabled()) {
                warnDroppedPhysics("2D", [](Scene* scene) {
                    return scene->getComponentArray<Body2DComponent>()->size() > 0 || scene->getComponentArray<Joint2DComponent>()->size() > 0
                        || scene->getComponentArray<Ragdoll2DComponent>()->size() > 0 || scene->getComponentArray<Character2DComponent>()->size() > 0;
                });
            }
            if (!project->isPhysics3DEnabled()) {
                warnDroppedPhysics("3D", [](Scene* scene) {
                    return scene->getComponentArray<Body3DComponent>()->size() > 0 || scene->getComponentArray<Joint3DComponent>()->size() > 0
                        || scene->getComponentArray<Character3DComponent>()->size() > 0 || scene->getComponentArray<SoftBody3DComponent>()->size() > 0
                        || scene->getComponentArray<Ragdoll3DComponent>()->size() > 0;
                });
            }

        } catch (const std::exception& e) {
            error = e.what();
            ok = false;
        } catch (...) {
            error = "Unexpected exception while preparing scenes";
            ok = false;
        }
        for (uint32_t sceneId : temporarilyLoaded) {
            if (auto* scene = project->getScene(sceneId)) project->deleteSceneProject(scene);
        }
        return ok;
    };

    try {
        bool ok;
        if (getEditorHost().isMainThread()) {
            ok = saveScenes();
        } else {
            auto task = std::make_shared<std::packaged_task<bool()>>(saveScenes);
            auto result = task->get_future();
            getEditorHost().enqueueSceneExport([task = std::move(task)] { (*task)(); });
            ok = result.get();
        }
        if (!ok) {
            if (!error.empty()) setError(error);
            return false;
        }
    } catch (const std::exception& e) {
        setError(std::string("Scene save failed: ") + e.what());
        return false;
    }

    return true;
}

bool editor::Exporter::copyGenerated() try {
    setProgress("Copying generated files...", 0.2f);

    fs::path generatedSrc = project->getProjectInternalPath() / "generated";
    fs::path generatedDst = getExportProjectRoot();
    cppExportedPaths.clear();

    fs::create_directories(generatedDst);
    // A source export can overwrite a previous export with the splash enabled.
    if (!fs::exists(generatedSrc / "splash_logo.h")) {
        fs::remove(generatedDst / "splash_logo.h");
    }

    // main.cpp is handled separately below. PlatformEditor.* is the GLFW host
    // the editor used to emit into every project; projects created before it
    // was dropped still carry the files, and the exported build globs every
    // *.cpp under the project root, so a stale copy would be compiled.
    static const std::set<std::string> excludedFiles = {
        "main.cpp", "PlatformEditor.h", "PlatformEditor.cpp"
    };

    if (fs::exists(generatedSrc)) {
        for (auto& entry : fs::recursive_directory_iterator(generatedSrc, fs::directory_options::skip_permission_denied)) {
            const fs::path relativePath = pathBelow(entry.path(), generatedSrc);
            if (relativePath.empty()) continue;

            if (entry.is_regular_file() && excludedFiles.count(relativePath.filename().string())) {
                continue;
            }
            // logic graph scripts ship with the Lua or the C++ scripts
            if (*relativePath.begin() == "logic") {
                continue;
            }

            fs::path destPath = generatedDst / relativePath;
            if (entry.is_directory()) {
                fs::create_directories(destPath);
            } else if (entry.is_regular_file()) {
                fs::create_directories(destPath.parent_path());
                fs::copy_file(entry.path(), destPath, fs::copy_options::overwrite_existing);
                cppExportedPaths.insert(relativePath);
            }
        }
    }

    // Process main.cpp: copy from Generator output but strip editor-specific parts
    fs::path mainSrc = generatedSrc / "main.cpp";
    if (fs::exists(mainSrc)) {
        std::ifstream ifs(mainSrc, std::ios::in | std::ios::binary);
        if (!ifs) {
            setError("Failed to read generated main.cpp");
            return false;
        }
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (ifs.bad()) {
            setError("Failed to read generated main.cpp");
            return false;
        }
        ifs.close();

        // Remove the entry point (the exported build compiles the engine's own
        // platform main.cpp, which already defines main()). Generator brackets
        // it with markers because the block is preprocessor-conditional.
        // The same for where logic graph scripts are, which ship in the Lua directory.
        size_t pos = std::string::npos;
        for (const char* block : {"// DORIAX_ENTRY_POINT", "    // DORIAX_LOGIC_SCRIPTS", "    // DORIAX_PLUGIN_LUA", "    // DORIAX_SCRIPT_OUTPUT"}) {
            const std::string blockEnd = std::string(block) + "_END\n";
            pos = content.find(std::string(block) + "_BEGIN\n");
            if (pos != std::string::npos) {
                size_t endPos = content.find(blockEnd, pos);
                if (endPos != std::string::npos) {
                    endPos += blockEnd.size();
                    while (endPos < content.size() && content[endPos] == '\n') endPos++;
                    content.erase(pos, endPos - pos);
                }
            }
        }

        // Update start scene if user selected one
        if (config.startSceneId != 0) {
            std::string startSceneName;
            for (const auto& sceneProject : project->getScenes()) {
                if (sceneProject.id == config.startSceneId) {
                    startSceneName = sceneProject.name;
                    break;
                }
            }
            if (!startSceneName.empty()) {
                std::string loadPrefix = "SceneManager::loadScene(\"";
                pos = content.find(loadPrefix);
                if (pos != std::string::npos) {
                    size_t nameStart = pos + loadPrefix.size();
                    size_t nameEnd = content.find("\")", nameStart);
                    if (nameEnd != std::string::npos) {
                        content.replace(nameStart, nameEnd - nameStart, startSceneName);
                    }
                }
            }
        }

        if (!FileUtils::writeIfChanged(generatedDst / "main.cpp", content)) {
            setError("Failed to write exported main.cpp");
            return false;
        }
    }

    // Also copy scene_scripts.cpp
    fs::path sceneScriptsSrc = project->getProjectInternalPath() / "scene_scripts.cpp";
    if (fs::exists(sceneScriptsSrc)) {
        std::ifstream ifs(sceneScriptsSrc, std::ios::in | std::ios::binary);
        if (!ifs) {
            setError("Failed to read generated scene_scripts.cpp");
            return false;
        }

        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (ifs.bad()) {
            setError("Failed to read generated scene_scripts.cpp");
            return false;
        }
        const std::string editorOnlyComment = "// Doriax API headers for this project are provided by .doriax/engine-api; see generated CMakeLists.txt for local and upstream source references.\n";
        const std::string exportComment = "// This file binds scene script metadata to compiled C++ and Lua scripts for the current build configuration.\n";
        size_t commentPos = content.find(editorOnlyComment);
        if (commentPos != std::string::npos) {
            content.replace(commentPos, editorOnlyComment.size(), exportComment);
        }
        for (const NativePluginInfo& plugin : plugins) {
            if (!plugin.hasCpp || plugin.cppClass.empty()) continue;
            const std::string playInclude = "#include \"" + NativePlugins::getHeaderInclude(plugin, project->getProjectPath()) + "\"\n";
            const std::string exportInclude = "#include \"" + getPluginExportPath(plugin, NativePlugins::cppDirName) + "/" + plugin.cppHeader + "\"\n";
            const size_t includePos = content.find(playInclude);
            if (includePos != std::string::npos) content.replace(includePos, playInclude.size(), exportInclude);
        }

        if (!FileUtils::writeIfChanged(generatedDst / "scene_scripts.cpp", content)) {
            setError("Failed to write exported scene_scripts.cpp");
            return false;
        }
        cppExportedPaths.insert("scene_scripts.cpp");
    }

    return true;
} catch (const fs::filesystem_error& e) {
    setError("Failed to copy generated files: " + std::string(e.what()));
    return false;
} catch (const std::ios_base::failure& e) {
    setError("Failed to read or write generated files: " + std::string(e.what()));
    return false;
}

bool editor::Exporter::isLeftOutByPlugins(const fs::path& path) const {
    if (pluginExclusions.empty()) return false;
    const fs::path relative = pathBelow(path, pluginRoot);
    if (relative.empty()) return false;
    const std::string text = FileUtils::pathToGenericUtf8(relative);
    return std::any_of(pluginExclusions.begin(), pluginExclusions.end(), [&text](const std::string& pattern) {
        return matchesExclusion(pattern, text);
    });
}

void editor::Exporter::collectLeftOutSources() {
    leftOutSources.clear();
    if (!takesProjectAssets(project, getAssetsSourceDir())) return;
    std::set<std::string> importers;
    for (const NativePluginInfo& plugin : NativePlugins::select(NativePlugins::scan(project->getProjectPath(), AppSettings::getPluginLibraryFolders()),
                                                                 project->getDisabledPlugins(), project->getLibraryPlugins())) {
        importers.insert(plugin.name);
    }
    const fs::path assets = getAssetsSourceDir();
    for (const auto& [asset, stamp] : PluginImports::read(project->getProjectPath()).imports) {
        if (!importers.count(stamp.plugin) || stamp.files.empty() || stamp.shipSource) continue;
        leftOutSources.insert((assets / FileUtils::pathFromUtf8(asset)).lexically_normal());
    }
}

bool editor::Exporter::copyAssets() try {
    setProgress("Copying assets...", 0.35f);

    const fs::path assetsSrc = getAssetsSourceDir();

    if (!fs::exists(assetsSrc)) {
        setError("Assets directory does not exist: " + assetsSrc.string());
        return false;
    }

    fs::path assetsDst = getExportProjectRoot() / "assets";
    fs::create_directories(assetsDst);

    const bool projectAssets = takesProjectAssets(project, assetsSrc);
    const bool omitSplashSettings = !project->getLoadingSettings().splash.enabled &&
        assetsSrc == fs::weakly_canonical(project->getProjectPath());
    // a scene's or bundle's FBX ships as the project's conversion,
    // which its model parts and shaders come from: another
    // directory must have the same file
    if (!projectAssets) {
        for (const auto& [fbxKey, sourceId] : sceneFbxModels) {
            const fs::path fbxFile = assetsSrc / FileUtils::pathFromUtf8(fbxKey);
            std::error_code fileEc;
            if (!fs::is_regular_file(fbxFile, fileEc)) {
                setError("Cannot export: " + fbxKey + ", which a scene or bundle uses, is not in " + FileUtils::pathToUtf8(assetsSrc) + ".");
                return false;
            }
            if (FbxImporter::getSourceId(fbxFile) != sourceId) {
                setError("Cannot export: " + fbxKey + " in " + FileUtils::pathToUtf8(assetsSrc) +
                    " is not the FBX the scenes and bundles were saved with, so their models would not match it.");
                return false;
            }
        }
    }

    // made files are written here first: in the export, their
    // temporary files could replace assets of those names
    const fs::path staging = project->getProjectInternalPath() / "staging";
    struct StagingCleanup {
        fs::path path;
        ~StagingCleanup() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } stagingCleanup{staging};

    // a made file at a path the lua tree has: Android merges both
    // trees and fails on duplicates, and as no made file is a
    // script, the lua tree's file gives way
    auto takeLuaPath = [&](const fs::path& madeRelPath) {
        if (luaExportedPaths.count(madeRelPath.lexically_normal())) {
            fs::remove(getExportProjectRoot() / "lua" / madeRelPath);
            Out::warning("\"%s\" exists in the Lua directory and is made by the export; only the made file is exported",
                         madeRelPath.generic_string().c_str());
        }
    };

    // models link images by path, checked once all is copied
    std::vector<std::pair<fs::path, std::string>> shippedModels;

    const PluginImports::Record pluginImports = projectAssets ? PluginImports::read(project->getProjectPath()) : PluginImports::Record();
    if (!projectAssets && !PluginImports::read(project->getProjectPath()).imports.empty()) {
        Out::warning("The files editor extensions imported are left out: they are of the project's assets directory, not of %s",
                     assetsSrc.string().c_str());
    }
    // only of plugins that are on: one turned off ships nothing
    std::set<std::string> importers;
    for (const NativePluginInfo& plugin : NativePlugins::select(NativePlugins::scan(project->getProjectPath(), AppSettings::getPluginLibraryFolders()),
                                                                 project->getDisabledPlugins(), project->getLibraryPlugins())) {
        importers.insert(plugin.name);
    }
    std::set<std::string> leftOut;
    std::error_code settingsEc;
    const fs::path pluginSettings = fs::weakly_canonical(project->getProjectPath() / "plugin-settings.json", settingsEc);

    // References are relative to this directory, so its contents become the export root
    for (auto it = fs::recursive_directory_iterator(assetsSrc, fs::directory_options::skip_permission_denied);
         it != fs::recursive_directory_iterator(); ++it) {
        const auto& entry = *it;
        fs::path relPath = pathBelow(entry.path(), assetsSrc);
        if (relPath.empty() || !FileUtils::isNarrowPath(relPath)) continue;
        if (isExportDir(entry)) { it.disable_recursion_pending(); continue; }

        // Skip hidden directories (starting with '.') and build directories
        std::string firstComponent = relPath.begin()->string();
        if (!firstComponent.empty() && (firstComponent[0] == '.' || firstComponent == "build")) { it.disable_recursion_pending(); continue; }

        // The engine loads a "resources.pak" at the asset root, so the name is reserved.
        // Matched without case and before the regular-file skip: a directory aliases it too.
        if (isReservedPackName(firstComponent)) {
            setError("\"" + firstComponent + "\" is reserved for the resource pack. "
                "Rename " + entry.path().string());
            return false;
        }

        // what editor extensions keep out, as their sources
        if (isLeftOutByPlugins(entry.path())) {
            if (entry.is_directory()) it.disable_recursion_pending();
            continue;
        }
        warnLinkedFolder(entry);
        // Plugin platform code is built into the app by its own export step
        if (entry.is_directory() && NativePlugins::isPartDir(entry.path())) { it.disable_recursion_pending(); continue; }
        if (NativePlugins::isDescriptor(entry.path())) continue;

        // Skip project support files that should not ship as assets
        if (shouldSkipExportSupportFile(relPath)) continue;
        if (!settingsEc && entry.path() == pluginSettings) continue;

        // Skip C++ source/header files; registered scripts ship via copyCppScripts
        if (!entry.is_regular_file() || isCppSourceFile(entry.path())) continue;

        // An FBX ships as its import, which the engine loads in its place. Those the scenes
        // use were imported before the scenes were saved, others are imported here.
        if (FbxImporter::isFbxFile(entry.path())) {
            fs::path importRelPath = relPath;
            importRelPath += ".glb";
            // The engine loads the import from that path, so no asset can have it
            if (fs::exists(assetsSrc / importRelPath)) {
                setError("Cannot export: " + importRelPath.generic_string() + " would replace the import of " +
                    relPath.generic_string() + ". Rename it.");
                return false;
            }
            const fs::path importPath = assetsDst / importRelPath;
            fs::create_directories(importPath.parent_path());
            takeLuaPath(importRelPath);
            const std::string fbxKey = FileUtils::pathToGenericUtf8(relPath);
            shippedModels.emplace_back(importPath, fbxKey);
            if (projectAssets || sceneFbxModels.count(fbxKey)) {
                const fs::path fbxPath = project->resolveAssetPath(relPath);
                const fs::path glbPath = project->getImportedModelPath(fbxPath);
                // Scripts may load any of them, so none can be left out or outdated
                if (!project->importFbxModel(fbxPath) ||
                        FbxImporter::getState(fbxPath, glbPath, project->getAssetsPath()) != FbxImporter::State::UpToDate) {
                    setError("Cannot export: " + relPath.generic_string() + " could not be imported");
                    return false;
                }
                fs::copy_file(glbPath, importPath, fs::copy_options::overwrite_existing);
                continue;
            }

            // only scripts load it: converted from that directory
            const fs::path stagedPath = staging / importRelPath;
            const FbxImporter::Result imported = FbxImporter::import(entry.path(), stagedPath, assetsSrc, true);
            for (const std::string& warning : imported.warnings) {
                Out::warning("%s: %s", fbxKey.c_str(), warning.c_str());
            }
            if (!imported.success) {
                setError("Cannot export: " + fbxKey + " could not be imported: " + imported.error);
                return false;
            }
            // its textures are checked here, the project's before
            for (const fs::path& image : ProjectUtils::getModelImages(stagedPath, entry.path().parent_path())) {
                const std::string imageKey = FileUtils::pathToGenericUtf8(image.lexically_relative(assetsSrc));
                if (sheetImagesLeftOut.count(imageKey)) {
                    setError("Cannot export: " + imageKey + " (in " + fbxKey + ") is used outside its sprite sheet, which keeps "
                        "its images out of the export. Turn on Export Images in the sheet.");
                    return false;
                }
            }
            fs::copy_file(stagedPath, importPath, fs::copy_options::overwrite_existing);
            continue;
        }

        // a sprite sheet ships as the image textures name
        if (SpriteSheet::isSheetFile(entry.path())) {
            const std::string sheetPath = FileUtils::pathToGenericUtf8(relPath);
            const fs::path imageRelPath = FileUtils::pathFromUtf8(SpriteSheet::getImagePath(sheetPath));
            if (fs::exists(assetsSrc / imageRelPath)) {
                setError("Cannot export: " + imageRelPath.generic_string() + " would replace the image of " +
                    sheetPath + ". Rename it.");
                return false;
            }
            const fs::path imagePath = assetsDst / imageRelPath;
            fs::create_directories(imagePath.parent_path());
            takeLuaPath(imageRelPath);
            if (projectAssets) {
                fs::copy_file(project->getPackedSheetPath(sheetPath), imagePath, fs::copy_options::overwrite_existing);
                continue;
            }

            // of another assets directory: packed from it
            const fs::path stagedPath = staging / imageRelPath;
            const SpriteSheetImporter::Result packed = SpriteSheetImporter::import(entry.path(), stagedPath, assetsSrc, true, project->packsPowerOfTwo());
            if (!packed.success) {
                setError("Cannot export: " + sheetPath + " could not be packed: " + packed.error);
                return false;
            }
            // the scenes have the frames of the project's sheet
            const PackedSheet* inProject = project->getPackedSheet(sheetPath);
            if (inProject && !inProject->hasSameFrames(packed.packed)) {
                setError("Cannot export: " + sheetPath + " packs other frames in " + FileUtils::pathToUtf8(assetsSrc) +
                    " than in the project, so its sprites would show the wrong pictures.");
                return false;
            }
            // only the image ships
            fs::copy_file(stagedPath, imagePath, fs::copy_options::overwrite_existing);
            continue;
        }
        if (sheetImagesLeftOut.count(FileUtils::pathToGenericUtf8(relPath))) continue;

        // Graphs and plugins' C++ scripts are what the build is made from
        if (Util::isGraphFile(entry.path().string()) || PluginScripts::isCpp(entry.path().string())) continue;

        // Skip Lua sources already shipped in the lua tree
        if ((isLuaSourceFile(entry.path()) || PluginScripts::find(entry.path().string())) &&
                luaCopiedSources.count(entry.path().lexically_normal())) continue;

        // A different file at a path the lua tree already has: Android merges both trees
        // into one assets root and fails on the duplicate, so only one of them can ship.
        // Scripts stay in the lua tree; anything else stays here.
        if (luaExportedPaths.count(relPath.lexically_normal())) {
            if (isLuaSourceFile(relPath)) {
                Out::warning("Asset \"%s\" is left out of the export: the Lua script at the same path takes it",
                             relPath.generic_string().c_str());
                continue;
            }
            fs::remove(getExportProjectRoot() / "lua" / relPath);
            Out::warning("\"%s\" exists in both the Lua and assets directories; only the asset is exported",
                         relPath.generic_string().c_str());
        }

        const auto imported = pluginImports.imports.find(FileUtils::pathToGenericUtf8(relPath));
        if (imported != pluginImports.imports.end() && !importers.count(imported->second.plugin)) {
            if (leftOut.insert(imported->second.plugin).second) {
                Out::warning("The %s plugin is off or gone, so the files it imported are left out", imported->second.plugin.c_str());
            }
        } else if (imported != pluginImports.imports.end()) {
            for (const fs::path& output : PluginImports::listOutputs(project->getImportPath(), FileUtils::pathToGenericUtf8(relPath), pluginImports)) {
                const fs::path outputRelPath = relPath.parent_path() / output.filename();
                std::error_code outputEc;
                if (!fs::is_regular_file(fs::symlink_status(output, outputEc))) {
                    setError("Cannot export: " + outputRelPath.generic_string() + ", which the " + imported->second.plugin +
                        " plugin imported from " + relPath.generic_string() + ", is missing. Open the project in the editor, or export with the plugin running, to import it again.");
                    return false;
                }
                // the engine loads the import from that path, so no asset can have it
                if (fs::exists(assetsSrc / outputRelPath)) {
                    setError("Cannot export: " + outputRelPath.generic_string() + " would replace the import of " +
                        relPath.generic_string() + ". Rename it.");
                    return false;
                }
                const fs::path outputPath = assetsDst / outputRelPath;
                fs::create_directories(outputPath.parent_path());
                takeLuaPath(outputRelPath);
                fs::copy_file(output, outputPath, fs::copy_options::overwrite_existing);
            }
            // the game loads what was made from it, as with an FBX
            if (leftOutSources.count(entry.path().lexically_normal())) continue;
        }

        fs::path destPath = assetsDst / relPath;
        fs::create_directories(destPath.parent_path());
        // When the project root doubles as the assets directory, keep disabled
        // splash preferences in the editor only, including any former logo path.
        if (omitSplashSettings && relPath == "project.yaml") {
            std::ifstream input(entry.path(), std::ios::binary);
            if (!input) {
                setError("Failed to read project settings: " + entry.path().string());
                return false;
            }
            YAML::Node settings = YAML::Load(input);
            YAML::Node loading = settings["loading"];
            if (loading.IsMap() && loading.remove("splash")) {
                if (loading.size() == 0) settings.remove("loading");
                if (!FileUtils::writeIfChanged(destPath, YAML::Dump(settings) + "\n")) {
                    setError("Failed to export project settings: " + destPath.string());
                    return false;
                }
                continue;
            }
        }
        fs::copy_file(entry.path(), destPath, fs::copy_options::overwrite_existing);
        if (Util::isModelFile(entry.path().string())) {
            shippedModels.emplace_back(destPath, FileUtils::pathToGenericUtf8(relPath));
        }
    }

    // a scene's or bundle's FBX in a folder the export left out
    for (const auto& [fbxKey, sourceId] : sceneFbxModels) {
        std::error_code ec;
        if (!fs::is_regular_file(assetsDst / FileUtils::pathFromUtf8(fbxKey + ".glb"), ec)) {
            setError("Cannot export: " + fbxKey + ", which a scene or bundle uses, is in a folder the export leaves out. "
                "Hidden, build and linked folders are not exported.");
            return false;
        }
    }
    // an image a model links that exists but did not ship
    for (const auto& [shippedPath, modelName] : shippedModels) {
        for (const fs::path& image : ProjectUtils::getModelImages(shippedPath)) {
            const fs::path imageRelPath = image.lexically_relative(assetsDst.lexically_normal());
            const fs::path imageSource = (assetsSrc / imageRelPath).lexically_normal();
            std::error_code ec;
            if (fs::exists(image, ec) || !fs::exists(imageSource, ec)) {
                continue;
            }
            const bool outside = imageRelPath.empty() || *imageRelPath.begin() == "..";
            setError("Cannot export: " + modelName + " uses " + (outside ? FileUtils::pathToUtf8(imageSource) : FileUtils::pathToGenericUtf8(imageRelPath)) +
                (outside ? ", which is outside the assets directory and is not exported."
                         : ", which is in a folder the export leaves out. Hidden, build and linked folders are not exported."));
            return false;
        }
    }

    return true;
} catch (const YAML::Exception& e) {
    setError("Failed to export project settings: " + std::string(e.what()));
    return false;
} catch (const fs::filesystem_error& e) {
    setError("Failed to copy assets: " + std::string(e.what()));
    return false;
}

// The images keep their names, which scenes and scripts have: the engine goes by the content
bool editor::Exporter::compressImages() try {
    if (!project->shouldCompressImages()) return true;
    setProgress("Compressing images...", 0.38f);

    static const std::set<std::string> extensions = {".png", ".bmp", ".tga", ".psd"};
    const fs::path assetsDst = (getExportProjectRoot() / "assets").lexically_normal();
    std::vector<fs::path> images;
    for (const auto& entry : fs::recursive_directory_iterator(assetsDst)) {
        std::string extension = FileUtils::pathToUtf8(entry.path().extension());
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return std::tolower(c); });
        if (!entry.is_regular_file()) continue;
        if (extensions.count(extension)) images.push_back(entry.path());
        if (extension != ".gltf" && extension != ".glb" && extension != ".obj") continue;
        for (const fs::path& image : ProjectUtils::getModelImages(entry.path(), {}, true)) {
            dataImages.insert(FileUtils::pathToGenericUtf8(image.lexically_relative(assetsDst)));
        }
    }

    std::atomic<uint64_t> before{0};
    std::atomic<uint64_t> after{0};
    ParallelLoop::run(images.size(), [&](size_t i) {
        if (isCancelled()) return;
        const std::vector<unsigned char> bytes = ImageFile::readBytes(images[i]);
        const bool data = dataImages.count(FileUtils::pathToGenericUtf8(images[i].lexically_relative(assetsDst))) > 0;
        const std::vector<unsigned char> webp = ImageFile::toWebP(bytes, data ? 100 : project->getImageQuality());
        before += bytes.size();
        after += webp.empty() ? bytes.size() : webp.size();
        if (webp.empty()) return;

        // the copy of a read-only file is one too
        fs::permissions(images[i], fs::perms::owner_write, fs::perm_options::add);
        std::ofstream file(images[i], std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(webp.data()), static_cast<std::streamsize>(webp.size()));
        if (!file.flush()) throw std::runtime_error("could not write " + FileUtils::pathToUtf8(images[i]));
    });
    Out::info("Compressed the images from %.1f MB to %.1f MB", before / 1e6, after / 1e6);
    return true;
} catch (const std::exception& e) {
    setError("Failed to compress images: " + std::string(e.what()));
    return false;
}

bool editor::Exporter::copyLua() try {
    setProgress("Copying Lua scripts...", 0.3f);

    // Cleared before the early returns: with no lua tree, assets keeps the Lua files
    luaCopiedSources.clear();
    luaExportedPaths.clear();

    const fs::path luaSrc = getLuaSourceDir();
    if (luaSrc.empty()) {
        return true; // No Lua directory configured, skip
    }

    if (!fs::exists(luaSrc)) {
        return true; // Lua directory doesn't exist, not an error
    }

    // Created by the copy below, so a project without Lua scripts has no lua directory
    fs::path luaDst = getExportProjectRoot() / "lua";

    // A directory of its own holds only what the scripts need, so all of it ships. With
    // the default "." the Lua root is the project root, where the allowlist filters.
    const bool luaRootIsProjectRoot = (luaSrc == fs::weakly_canonical(project->getProjectPath()));
    // Sharing the assets root, copyAssets() ships everything but the Lua sources under the
    // same path; Android merges both trees into one and fails the build on duplicates.
    const bool luaRootIsAssetsRoot = (luaSrc == getAssetsSourceDir());
    std::error_code settingsEc;
    const fs::path pluginSettings = fs::weakly_canonical(project->getProjectPath() / "plugin-settings.json", settingsEc);

    // a plugin's script or a logic graph, as the Lua made of it
    auto copyMadeLua = [&](const fs::path& relPath, const fs::path& made) {
        const fs::path destPath = fs::path(relPath).replace_extension(".lua").lexically_normal();
        if (fs::exists(luaSrc / destPath) || !luaExportedPaths.insert(destPath).second) {
            setError("Cannot export: " + relPath.generic_string() + " and another script would both be " + destPath.generic_string() + "; rename one of them");
            return false;
        }
        fs::create_directories((luaDst / destPath).parent_path());
        fs::copy_file(made, luaDst / destPath, fs::copy_options::overwrite_existing);
        return true;
    };

    for (auto it = fs::recursive_directory_iterator(luaSrc, fs::directory_options::skip_permission_denied);
         it != fs::recursive_directory_iterator(); ++it) {
        auto& entry = *it;
        fs::path relPath = pathBelow(entry.path(), luaSrc);
        if (relPath.empty() || !FileUtils::isNarrowPath(relPath)) continue;
        if (isExportDir(entry)) { it.disable_recursion_pending(); continue; }

        // Skip hidden directories (starting with '.') and build directories
        std::string firstComponent = relPath.begin()->string();
        if (!firstComponent.empty() && (firstComponent[0] == '.' || firstComponent == "build")) { it.disable_recursion_pending(); continue; }

        // Plugin platform code is built into the app by its own export step
        if (entry.is_directory() && NativePlugins::isPartDir(entry.path())) { it.disable_recursion_pending(); continue; }
        if (entry.is_directory() && isLeftOutByPlugins(entry.path())) { it.disable_recursion_pending(); continue; }

        PluginScripts::Type scriptType;
        if (entry.is_regular_file() && PluginScripts::find(entry.path().string(), &scriptType)) {
            if (scriptType.cpp) continue;
            const fs::path script = PluginScripts::getOutput(project->getScriptOutputPath(scriptType.plugin), relPath);
            if (!fs::is_regular_file(script)) {
                setError("Cannot export: " + relPath.generic_string() + " has no Lua yet. Plugin " + scriptType.plugin +
                         " writes it to " + FileUtils::pathToUtf8(script) + ", as in its beforeExport");
                return false;
            }
            if (!copyMadeLua(relPath, script)) return false;
            luaCopiedSources.insert(entry.path().lexically_normal());
            continue;
        }

        // what editor extensions keep out, as their sources
        if (isLeftOutByPlugins(entry.path())) {
            if (entry.is_directory()) it.disable_recursion_pending();
            continue;
        }
        warnLinkedFolder(entry);
        if (NativePlugins::isDescriptor(entry.path())) continue;

        // Skip project support files that should not ship in the Lua directory
        if (shouldSkipExportSupportFile(relPath)) continue;
        if (!settingsEc && entry.path() == pluginSettings) continue;
        if (leftOutSources.count(entry.path().lexically_normal())) continue;

        // Skip C++ source/header files; registered scripts ship via copyCppScripts
        if (!entry.is_regular_file() || isCppSourceFile(entry.path())) continue;

        if (Util::isLogicGraphFile(entry.path().string())) {
            std::string problem;
            const fs::path script = ProjectUtils::buildLogicScript(project, entry.path(), &problem);
            if (!problem.empty() || script.empty()) {
                setError("Cannot export: " + relPath.generic_string() + " does not compile: " + problem);
                return false;
            }
            // one written as C++ goes with the C++ scripts
            if (ProjectUtils::getLogicLanguage(project, entry.path()) == LogicLanguage::CPP) continue;
            if (!copyMadeLua(relPath, script)) return false;
            continue;
        }

        if (luaRootIsAssetsRoot && !isLuaSourceFile(entry.path())) continue;
        if (luaRootIsProjectRoot && !isLuaExportFile(entry.path())) continue;

        fs::path destPath = luaDst / relPath;
        fs::create_directories(destPath.parent_path());
        fs::copy_file(entry.path(), destPath, fs::copy_options::overwrite_existing);
        luaCopiedSources.insert(entry.path().lexically_normal());
        luaExportedPaths.insert(relPath.lexically_normal());
    }

    // only what they require: an older build may have left others
    const std::vector<fs::path> made = project->getScriptOutputPaths(false);
    std::error_code ec;
    std::vector<fs::path> pending;
    for (const fs::path& relPath : luaExportedPaths) {
        if (relPath.extension() == ".lua") pending.push_back(relPath);
    }
    if (made.empty()) pending.clear();
    while (!pending.empty()) {
        const fs::path file = luaDst / pending.back();
        pending.pop_back();
        std::ifstream stream(file, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        for (std::string module : requiredModules(text)) {
            std::replace(module.begin(), module.end(), '.', '/');
            const fs::path relPath = FileUtils::pathFromUtf8(module + ".lua").lexically_normal();
            // the project's own, at the module's path or under lua/, comes first
            if (!Util::isSafeRelativePath(relPath) || luaExportedPaths.count(relPath) || luaExportedPaths.count(fs::path("lua") / relPath)) continue;
            const fs::path destPath = luaDst / relPath;
            const auto root = std::find_if(made.begin(), made.end(), [&](const fs::path& dir) { return fs::is_regular_file(dir / relPath, ec); });
            if (root == made.end() || fs::exists(destPath, ec) || fs::exists(luaDst / "lua" / relPath, ec)) continue;
            fs::create_directories(destPath.parent_path());
            fs::copy_file(*root / relPath, destPath, fs::copy_options::overwrite_existing);
            luaExportedPaths.insert(relPath);
            pending.push_back(relPath);
        }
    }

    return true;
} catch (const fs::filesystem_error& e) {
    setError("Failed to copy Lua scripts: " + std::string(e.what()));
    return false;
}

bool editor::Exporter::copyPluginLua() try {
    const fs::path luaDst = getExportProjectRoot() / "lua";
    // calc/util.lua and Calc/util.lua are one file on Windows
    auto caseKey = [](const fs::path& path) {
        std::string key = FileUtils::pathToGenericUtf8(path);
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return key;
    };
    std::map<std::string, fs::path> exported;
    for (const fs::path& path : luaExportedPaths) exported.emplace(caseKey(path), path);

    for (const NativePluginInfo& plugin : plugins) {
        if (!plugin.hasLua) continue;
        // only what require loads, as in Play
        for (const fs::path& file : NativePlugins::listFiles(plugin.getLuaDir(), {".lua"})) {
            const fs::path relPath = (FileUtils::pathFromUtf8(plugin.name) / file).lexically_normal();
            // require tries both before the plugin, as Play does
            for (const fs::path& clash : {relPath, fs::path("lua") / relPath}) {
                const auto found = exported.find(caseKey(clash));
                if (found == exported.end()) continue;
                std::string module = FileUtils::pathToGenericUtf8(fs::path(relPath).replace_extension());
                std::replace(module.begin(), module.end(), '/', '.');
                setError("The " + plugin.name + " plugin's lua/" + FileUtils::pathToGenericUtf8(file) + " and the project's Lua script "
                    + FileUtils::pathToGenericUtf8(found->second) + " are both the module " + module + "; rename one of them");
                return false;
            }
            const fs::path destPath = luaDst / relPath;
            fs::create_directories(destPath.parent_path());
            fs::copy_file(plugin.getLuaDir() / file, destPath, fs::copy_options::overwrite_existing);
            luaExportedPaths.insert(relPath);
            exported.emplace(caseKey(relPath), relPath);
        }
    }
    return true;
} catch (const fs::filesystem_error& e) {
    setError("Failed to copy the Lua of plugins: " + std::string(e.what()));
    return false;
}

void editor::Exporter::warnLinkedFolder(const fs::directory_entry& entry) {
    std::error_code ec;
    if (!entry.is_symlink(ec) || !fs::is_directory(entry.path(), ec)) return;
    // a linked plugin's parts ship through their own steps
    if (fs::is_regular_file(entry.path() / NativePlugins::descriptorName, ec)) return;
    if (warnedLinks.insert(entry.path().lexically_normal()).second) {
        Out::warning("%s is a link to a folder, which exports don't follow: its files are left out",
            FileUtils::pathToGenericUtf8(NativePlugins::getProjectRelativePath(entry.path(), project->getProjectPath())).c_str());
    }
}

bool editor::Exporter::copyCppScripts() try {
    setProgress("Copying C++ scripts...", 0.4f);

    fs::path scriptsDst = getExportProjectRoot() / "scripts";
    const fs::path projectRoot = project->getProjectPath();

    std::set<std::string> copiedPaths;
    const fs::path normalizedProjectRoot = projectRoot.lexically_normal();
    const auto projectRelativePath = [&](const fs::path& path) {
        const fs::path relPath = path.lexically_normal().lexically_relative(normalizedProjectRoot);
        if (relPath.empty() || relPath.is_absolute()
            || (relPath.begin() != relPath.end() && *relPath.begin() == "..")) {
            return fs::path();
        }
        return relPath;
    };

    // scenes, standalone bundles and logic graphs
    std::vector<SceneScriptSource> scripts = project->collectAllSceneCppScripts();

    for (const auto& script : scripts) {
        // Copy source file
        if (!script.path.empty()) {
            fs::path srcPath = script.path;
            if (srcPath.is_relative()) {
                srcPath = project->getProjectPath() / srcPath;
            }
            std::string pathKey = srcPath.string();
            if (copiedPaths.count(pathKey)) continue;
            copiedPaths.insert(pathKey);

            if (fs::exists(srcPath)) {
                const fs::path relPath = projectRelativePath(srcPath);
                if (!relPath.empty()) {
                    fs::path dstPath = scriptsDst / relPath;
                    fs::create_directories(dstPath.parent_path());
                    fs::copy_file(srcPath, dstPath, fs::copy_options::overwrite_existing);
                    cppExportedPaths.insert(fs::path("scripts") / relPath);
                }
            }
        }

        // Copy header file
        if (!script.headerPath.empty()) {
            fs::path hdrPath = script.headerPath;
            if (hdrPath.is_relative()) {
                hdrPath = project->getProjectPath() / hdrPath;
            }
            std::string pathKey = hdrPath.string();
            if (copiedPaths.count(pathKey)) continue;
            copiedPaths.insert(pathKey);

            if (fs::exists(hdrPath)) {
                const fs::path relPath = projectRelativePath(hdrPath);
                if (!relPath.empty()) {
                    fs::path dstPath = scriptsDst / relPath;
                    fs::create_directories(dstPath.parent_path());
                    fs::copy_file(hdrPath, dstPath, fs::copy_options::overwrite_existing);
                }
            }
        }
    }

    // Included by the logic graphs that call other scripts
    const fs::path scriptHeaders = project->getProjectInternalPath() / "scene_scripts.h";
    const fs::path scriptHeadersDst = scriptsDst / projectRelativePath(scriptHeaders);
    if (fs::exists(scriptHeaders)) {
        fs::create_directories(scriptHeadersDst.parent_path());
        fs::copy_file(scriptHeaders, scriptHeadersDst, fs::copy_options::overwrite_existing);
    }

    // Preserve unregistered support headers for project-root-relative includes.
    try {
        for (auto it = fs::recursive_directory_iterator(projectRoot, fs::directory_options::skip_permission_denied);
             it != fs::recursive_directory_iterator(); ++it) {
            const auto& entry = *it;
            const fs::path relPath = projectRelativePath(entry.path());
            if (relPath.empty() || isExportDir(entry) || !FileUtils::isNarrowPath(relPath)) {
                if (entry.is_directory()) it.disable_recursion_pending();
                continue;
            }
            const std::string firstComponent = relPath.begin()->string();

            if (entry.is_directory() && !firstComponent.empty()
                && (firstComponent[0] == '.' || firstComponent == "build")) {
                it.disable_recursion_pending();
                continue;
            }
            warnLinkedFolder(entry);
            // cpp headers stay for scripts beside the part
            if (entry.is_directory() && NativePlugins::isPartDir(entry.path())
                && entry.path().filename() != NativePlugins::cppDirName) {
                it.disable_recursion_pending();
                continue;
            }
            if (!entry.is_regular_file() || !isCppHeaderFile(entry.path())
                || !copiedPaths.insert(entry.path().string()).second) {
                continue;
            }

            const fs::path dstPath = scriptsDst / relPath;
            fs::create_directories(dstPath.parent_path());
            fs::copy_file(entry.path(), dstPath, fs::copy_options::overwrite_existing);
        }
    } catch (const fs::filesystem_error& e) {
        setError("Failed to copy project headers: " + std::string(e.what()));
        return false;
    }

    // Sources under a script root are compiled without a script component
    // referencing them, so they ship even when nothing registered pulls them in.
    for (const fs::path& scriptDir : project->getBuildScriptDirs()) {
        const fs::path relDir = scriptDirRelativePath(scriptDir);
        if (relDir.empty()) {
            Out::warning("Script directory outside the project is not exported: %s", scriptDir.generic_string().c_str());
            continue;
        }

        const fs::path rootPath = normalizedProjectRoot / relDir;
        if (!fs::is_directory(rootPath)) continue;

        try {
            for (auto it = fs::recursive_directory_iterator(rootPath, fs::directory_options::skip_permission_denied);
                 it != fs::recursive_directory_iterator(); ++it) {
                if (!FileUtils::isNarrowPath(it->path())) continue;
                const std::string name = it->path().filename().string();
                const fs::path relPath = projectRelativePath(it->path());
                if ((it->is_directory() && (name.empty() || name[0] == '.' || name == "build" || NativePlugins::isPartDir(it->path())))
                    || isExportDir(*it)) {
                    it.disable_recursion_pending();
                    continue;
                }
                warnLinkedFolder(*it);
                if (!it->is_regular_file() || !isCppSourceFile(it->path())) continue;

                if (relPath.empty() || !copiedPaths.insert(it->path().string()).second) continue;

                const fs::path dstPath = scriptsDst / relPath;
                fs::create_directories(dstPath.parent_path());
                fs::copy_file(it->path(), dstPath, fs::copy_options::overwrite_existing);
                cppExportedPaths.insert(fs::path("scripts") / relPath);
            }
        } catch (const fs::filesystem_error& e) {
            setError("Failed to copy script directory: " + std::string(e.what()));
            return false;
        }
    }

    // Goes to the project root, not scripts/, because that is where the exported
    // CMakeLists includes it from.
    const fs::path userBuildFile = projectRoot / "ProjectBuild.cmake";
    if (fs::is_regular_file(userBuildFile)) {
        fs::copy_file(userBuildFile, getExportProjectRoot() / "ProjectBuild.cmake",
                      fs::copy_options::overwrite_existing);
    }

    return true;
} catch (const fs::filesystem_error& e) {
    setError("Failed to copy C++ scripts: " + std::string(e.what()));
    return false;
}

void editor::Exporter::copyTree(const fs::path& src, const fs::path& dst, std::error_code& ec) {
#ifdef _WIN32
    auto getWindowsLongPath = [](const fs::path& path) {
        const fs::path absolutePath = fs::absolute(path);
        const fs::path::string_type nativePath = absolutePath.native();

        if (nativePath.rfind(L"\\\\?\\", 0) == 0) {
            return absolutePath;
        }
        if (nativePath.rfind(L"\\\\", 0) == 0) {
            return fs::path(L"\\\\?\\UNC\\" + nativePath.substr(2));
        }
        return fs::path(L"\\\\?\\" + nativePath);
    };

    // Prefix absolute paths so Win32 APIs used by std::filesystem can traverse
    // directory trees beyond the legacy MAX_PATH limit.
    fs::copy(getWindowsLongPath(src),
             getWindowsLongPath(dst),
             fs::copy_options::recursive | fs::copy_options::overwrite_existing,
             ec);
#else
    fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
#endif
}

void editor::Exporter::copyTreeIfChanged(const fs::path& src, const fs::path& dst, std::error_code& ec, bool pruneStale,
                                         bool skipIdeOutput) {
#ifdef _WIN32
    // Prefix absolute paths so Win32 APIs used by std::filesystem can traverse
    // directory trees beyond the legacy MAX_PATH limit (see copyTree).
    auto adjustPath = [](const fs::path& path) {
        const fs::path absolutePath = fs::absolute(path);
        const fs::path::string_type nativePath = absolutePath.native();

        if (nativePath.rfind(L"\\\\?\\", 0) == 0) {
            return absolutePath;
        }
        if (nativePath.rfind(L"\\\\", 0) == 0) {
            return fs::path(L"\\\\?\\UNC\\" + nativePath.substr(2));
        }
        return fs::path(L"\\\\?\\" + nativePath);
    };
#else
    auto adjustPath = [](const fs::path& path) { return path; };
#endif

    auto filesEqual = [](const fs::path& a, const fs::path& b) -> bool {
        std::ifstream fa(a, std::ios::binary);
        std::ifstream fb(b, std::ios::binary);
        if (!fa || !fb) return false;
        constexpr size_t BUFFER_SIZE = 1 << 16;
        std::vector<char> bufA(BUFFER_SIZE), bufB(BUFFER_SIZE);
        while (true) {
            fa.read(bufA.data(), BUFFER_SIZE);
            fb.read(bufB.data(), BUFFER_SIZE);
            std::streamsize readA = fa.gcount();
            std::streamsize readB = fb.gcount();
            if (readA != readB) return false;
            if (readA == 0) return true;
            if (std::memcmp(bufA.data(), bufB.data(), (size_t)readA) != 0) return false;
        }
    };

    // Unlike copyTree, unchanged destination files are left untouched so they
    // keep their mtime and incremental builds over the tree skip recompiling.
    ec.clear();
    const fs::path srcAdj = adjustPath(src);
    const fs::path dstAdj = adjustPath(dst);
    try {
        fs::create_directories(dstAdj);
        for (auto it = fs::recursive_directory_iterator(srcAdj); it != fs::recursive_directory_iterator(); ++it) {
            const auto& entry = *it;
            if (skipIdeOutput && isIdeOutput(entry.path())) { it.disable_recursion_pending(); continue; }
            // by its own name: where a link leads may be outside dst
            const fs::path relative = pathBelow(entry.path(), srcAdj);
            if (relative.empty()) continue;
            if (entry.is_symlink() && entry.is_directory()) {
                warnLinkedFolder(entry);
                continue;
            }
            const fs::path target = dstAdj / relative;
            if (entry.is_directory()) {
                fs::create_directories(target);
            } else if (entry.is_regular_file()) {
                if (fs::exists(target)
                    && fs::file_size(target) == entry.file_size()
                    && filesEqual(entry.path(), target)) {
                    continue;
                }
                fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing);
            }
        }

        // Mirror semantics for the build cache: drop destination entries the
        // source no longer has, or files removed/renamed in an SDK update
        // would keep being compiled by the exported build's recursive globs.
        if (pruneStale) {
            std::vector<fs::path> stale;
            for (const auto& entry : fs::recursive_directory_iterator(dstAdj)) {
                // also IDE output copied by older exports
                if (!fs::exists(srcAdj / entry.path().lexically_relative(dstAdj)) || (skipIdeOutput && isIdeOutput(entry.path()))) {
                    stale.push_back(entry.path());
                }
            }
            for (const fs::path& path : stale) {
                // No-op for children of an already-removed directory.
                fs::remove_all(path);
            }
        }
    } catch (const fs::filesystem_error& e) {
        ec = e.code();
    }
}

fs::path editor::Exporter::findSdkRoot() const {
    const fs::path exeDir = FileUtils::getExecutableDir();
    const std::vector<fs::path> sdkCandidates = {
        FileUtils::getEngineDir(),
        exeDir.parent_path() / "engine",
        exeDir
    };

    std::error_code ec;
    for (const auto& candidate : sdkCandidates) {
        if (fs::exists(candidate / "CMakeLists.txt", ec)) {
            return candidate;
        }
    }
    return {};
}

bool editor::Exporter::copyEngine() {
    setProgress("Copying engine...", 0.5f);

    const fs::path sdkRoot = findSdkRoot();
    std::error_code ec;

    if (sdkRoot.empty()) {
        setError("Doriax SDK root not found near executable");
        return false;
    }

    auto copyDir = [&](const std::string& name, bool pruneStale) -> bool {
        fs::path src = sdkRoot / name;
        fs::path dst = config.targetDir / name;

        if (!fs::exists(src, ec)) {
            setError(name + " directory not found at: " + src.string());
            return false;
        }
        // Content-compare copy: unchanged files keep their mtime so the
        // Desktop/Web build cache stays incremental across exports.
        copyTreeIfChanged(src, dst, ec, pruneStale, name == "workspaces");
        if (ec) {
            setError("Failed to copy " + name + " directory: " + ec.message());
            return false;
        }
        return true;
    };

    if (!copyDir("core", true)) return false;
    if (!copyDir("libs", true)) return false;
    if (!copyDir("platform", true)) return false;
    if (!copyDir("renders", true)) return false;
    if (!copyDir("workspaces", true)) return false;
    if (config.mode == ExportMode::SourceCode) {
        fs::copy_file(sdkRoot / "doriax.py", config.targetDir / "doriax.py", fs::copy_options::overwrite_existing, ec);
        if (ec) {
            setError("Failed to copy doriax.py: " + ec.message());
            return false;
        }
#ifndef _WIN32
        // The editor's release zips lose file modes
        for (const fs::path& script : {config.targetDir / "doriax.py", config.targetDir / "workspaces" / "androidstudio" / "gradlew"}) {
            fs::permissions(script, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add, ec);
            if (ec) Out::warning("Could not make %s executable: %s", script.string().c_str(), ec.message().c_str());
        }
#endif
        if (!writeAndroidProjectSettings()) return false;
        if (!writeAppleProjectSettings()) return false;
    }

    // The SDK "shaders" dir holds only stub headers (getBase64Shader returning
    // "") under the exact names buildAndSaveShaders generates into. Copy them
    // only when missing: syncing would clobber the previous export's generated
    // headers with stubs just to regenerate them, bumping their mtime and
    // recompiling every TU that includes them on each incremental export.
    {
        fs::path src = sdkRoot / "shaders";
        fs::path dst = config.targetDir / "shaders";
        if (!fs::exists(src, ec)) {
            setError("shaders directory not found at: " + src.string());
            return false;
        }
        fs::create_directories(dst, ec);
        if (ec) {
            setError("Failed to create shaders directory: " + ec.message());
            return false;
        }
        for (const auto& entry : fs::directory_iterator(src)) {
            if (!entry.is_regular_file()) continue;
            fs::path target = dst / entry.path().filename();
            if (fs::exists(target, ec)) continue;
            fs::copy_file(entry.path(), target, ec);
            if (ec) {
                setError("Failed to copy shaders directory: " + ec.message());
                return false;
            }
        }
    }

    fs::path cmakeSrc = sdkRoot / "CMakeLists.txt";
    fs::path cmakeDst = config.targetDir / "CMakeLists.txt";
    if (!fs::exists(cmakeSrc, ec)) {
        setError("CMakeLists.txt not found at: " + cmakeSrc.string());
        return false;
    }

    std::string appName = getAppName();

    // Patch from the SDK source and write with writeIfChanged so an unchanged
    // result keeps its mtime (no spurious reconfigure of the build cache).
    std::ifstream cmakeIfs(cmakeSrc, std::ios::in | std::ios::binary);
    if (!cmakeIfs) {
        setError("Failed to read SDK CMakeLists.txt");
        return false;
    }
    std::string cmakeContent((std::istreambuf_iterator<char>(cmakeIfs)), std::istreambuf_iterator<char>());
    cmakeIfs.close();
    normalizeNewlines(cmakeContent);

    const std::string defaultAppName = "set(APP_NAME doriax-project)";
    const std::string patchedAppName = "set(APP_NAME " + appName + ")";
    const size_t appNamePos = cmakeContent.find(defaultAppName);
    if (appNamePos == std::string::npos) {
        setError("Exported CMakeLists.txt is missing default APP_NAME");
        return false;
    }
    cmakeContent.replace(appNamePos, defaultAppName.size(), patchedAppName);

    // Generate the embedded window/executable icon before the settings marker
    // so DORIAX_WINDOW_ICON is only switched on when the files exist. A bad
    // icon degrades to an iconless export (warned), never a failed one.
    bool iconGenerated = false;
    if (!project->getWindowIcon().empty()) {
        iconGenerated = writeAppIcon();
    }
    if (!iconGenerated) {
        for (const char* name : {"app_icon.h", "app_icon.ico", "app_icon.png"}) {
            fs::remove(getExportProjectRoot() / name, ec);
            if (ec) { setError("Failed to remove previous export icon: " + ec.message()); return false; }
        }
    }
    if (!writeWindowsResourceFile(iconGenerated)) {
        return false;
    }

    const std::string projectSettingsMarker = "# @DORIAX_PROJECT_SETTINGS@";
    const size_t projectSettingsPos = cmakeContent.find(projectSettingsMarker);
    if (projectSettingsPos != std::string::npos) {
        const WindowSettings window = project->getWindowSettings();

        // Control characters are sanitized upstream in Project::getWindowSettings()
        const std::string cmakeTitle = escapeCMakeCString(window.title);

        // First line reuses the marker's existing indentation; subsequent lines
        // match the surrounding standalone setup block (4 spaces).
        const std::string indent = "\n    ";
        std::string projectSettings = std::string("set(DORIAX_VSYNC_ENABLED ")
            + (project->isVSyncEnabled() ? "ON" : "OFF") + ")";
        projectSettings += indent + "set(DORIAX_WINDOW_WIDTH " + std::to_string(window.width) + ")";
        projectSettings += indent + "set(DORIAX_WINDOW_HEIGHT " + std::to_string(window.height) + ")";
        projectSettings += indent + "set(DORIAX_WINDOW_MODE " + std::to_string(static_cast<int>(window.mode)) + ")";
        projectSettings += indent + std::string("set(DORIAX_WINDOW_RESIZABLE ") + (window.resizable ? "ON" : "OFF") + ")";
        projectSettings += indent + "set(DORIAX_WINDOW_TITLE \"" + cmakeTitle + "\")";
        // Desktop and web saves use the identifier, unless it is the default every project shares
        const std::string identifier = project->getApplicationIdentifier();
        const std::string storageId = (identifier != ApplicationSettings{}.identifier) ? identifier : project->getName();
        projectSettings += indent + "set(DORIAX_STORAGE_ID \"" + toStorageId(storageId) + "\")";
        if (iconGenerated) {
            projectSettings += indent + "set(DORIAX_WINDOW_ICON ON)";
        }
        projectSettings += indent + "set(DORIAX_CXX_STANDARD " + std::to_string(project->getCxxStandard()) + ")";
        projectSettings += indent + std::string("set(DORIAX_PHYSICS_2D ") + (project->isPhysics2DEnabled() ? "ON" : "OFF") + ")";
        projectSettings += indent + std::string("set(DORIAX_PHYSICS_3D ") + (project->isPhysics3DEnabled() ? "ON" : "OFF") + ")";
        projectSettings += indent + std::string("set(DORIAX_ADMOB ") + (project->getIOSProjectSettings().admobEnabled ? "ON" : "OFF") + ")";
        projectSettings += indent + std::string("set(DORIAX_STOREKIT ") + (project->getIOSProjectSettings().storeKitEnabled ? "ON" : "OFF") + ")";
        projectSettings += indent + "set(DORIAX_WEB_PORTAL " + Stream::webPortalTypeToString(project->getWebProjectSettings().portal) + ")";
        projectSettings += indent + "set(DORIAX_WEB_PORTAL_GAME_ID \"" + escapeCMakeCString(project->getWebProjectSettings().portalGameId) + "\")";
        std::ostringstream maxPixelRatio;
        maxPixelRatio << project->getWebProjectSettings().maxPixelRatio;
        projectSettings += indent + "set(DORIAX_WEB_MAX_PIXEL_RATIO " + maxPixelRatio.str() + ")";
        cmakeContent.replace(projectSettingsPos, projectSettingsMarker.size(), projectSettings);
    } else {
        Out::warning("Exported CMakeLists.txt is missing the project settings marker; using platform defaults");
    }

    // Script roots reach the export as include directories; their sources come in
    // through the recursive glob once copyCppScripts() has copied them.
    const std::string scriptDirsMarker = "# @DORIAX_SCRIPT_DIRS@";
    const size_t scriptDirsPos = cmakeContent.find(scriptDirsMarker);
    if (scriptDirsPos != std::string::npos) {
        cmakeContent.replace(scriptDirsPos, scriptDirsMarker.size(), buildScriptDirIncludes());
    }

    // Inject per-project HybridArray capacities so the exported build sizes its
    // fixed-capacity arrays to the larger of what the project actually uses and the
    // engine defaults in core/Engine.h (big models grow past the defaults). Missing
    // marker is non-fatal: the build simply falls back to those defaults.
    const std::string maxValuesMarker = "# @DORIAX_SCENE_MAX_VALUES@";
    const size_t maxValuesPos = cmakeContent.find(maxValuesMarker);
    if (maxValuesPos != std::string::npos) {
        cmakeContent.replace(maxValuesPos, maxValuesMarker.size(), buildSceneMaxValuesDefinitions());
    } else {
        Out::warning("Exported CMakeLists.txt is missing the SceneMaxValues marker; using engine default capacities");
    }

    if (!plugins.empty()) {
        for (const auto& [marker, content] : {std::make_pair(std::string("# @DORIAX_PLUGIN_SOURCES@"), buildPluginSourcesCMake()),
                                              std::make_pair(std::string("# @DORIAX_PLUGIN_TARGET@"), buildPluginTargetCMake())}) {
            const size_t markerPos = cmakeContent.find(marker);
            if (markerPos == std::string::npos) {
                setError("Exported CMakeLists.txt is missing the " + marker + " marker of plugins");
                return false;
            }
            cmakeContent.replace(markerPos, marker.size(), content);
        }
    }

    if (!project->getLoadingSettings().splash.enabled) {
        // The engine and any code including its public headers must agree.
        cmakeContent += "\ntarget_compile_definitions(doriax PUBLIC DORIAX_NO_SPLASH)\n";
    }
    if (!writeExportSettingsScript(cmakeContent)) return false;
    FileUtils::writeIfChanged(cmakeDst, cmakeContent);

    return true;
}

bool editor::Exporter::writeExportSettingsScript(std::string& cmakeContent) {
    // Bracket arguments preserve user text without CMake variable expansion.
    auto literal = [](const std::string& value) {
        std::string equals = "=";
        while (value.find("]" + equals + "]") != std::string::npos) equals += "=";
        return "[" + equals + "[" + value + "]" + equals + "]";
    };
    const WebProjectSettings& web = project->getWebProjectSettings();
    const LinuxProjectSettings& linuxSettings = project->getLinuxProjectSettings();
    const fs::path settingsDir = getExportProjectRoot() / "export-settings";
    std::error_code ec;
    fs::create_directories(settingsDir, ec);
    if (ec) { setError("Cannot create export settings directory: " + ec.message()); return false; }
    auto copySettingFile = [&](const fs::path& source, const char* name) {
        const fs::path target = settingsDir / name;
        if (source.empty()) fs::remove(target, ec);
        else fs::copy_file(resolveProjectFile(project, source), target, fs::copy_options::overwrite_existing, ec);
        if (ec) { setError("Cannot prepare export setting file: " + ec.message()); return false; }
        return true;
    };
    if (config.mode != ExportMode::Desktop) {
        if (web.favicon.empty() && project->getLoadingSettings().splash.enabled) {
            // Only supply Doriax branding when the splash is enabled.
            const std::string favicon(reinterpret_cast<const char*>(doriax_favicon_png), doriax_favicon_png_len);
            if (!FileUtils::writeIfChanged(settingsDir / "favicon.png", favicon)) {
                setError("Cannot prepare export setting file: favicon.png");
                return false;
            }
        } else {
            // what the editor does not read, as an .ico, goes as it is
            std::string unread;
            const bool copied = copyAsPng(resolveProjectFile(project, web.favicon), settingsDir / "favicon.png", unread);
            if (!copied && !copySettingFile(web.favicon, "favicon.png")) return false;
        }
        if (!copySettingFile(web.customHtmlShell, "shell.html")) return false;
    }
    std::string script;
    auto value = [&](const char* name, const std::string& text) {
        script += "set(" + std::string(name) + " " + literal(text) + ")\n";
    };
    value("title", escapeXmlAttribute(project->getApplicationName(web.applicationName)));
    // YouTube requires its SDK before any game code
    std::string head = web.headInclude;
    if (web.portal == WebPortalType::YOUTUBE) {
        head = "<script src=\"https://www.youtube.com/game_api/v1\"></script>\n" + head;
    }
    // what web plugins add to the page, like the script tag of an SDK
    for (const NativePluginInfo& plugin : plugins) {
        std::error_code headEc;
        const fs::path pluginHead = plugin.getWebDir() / "head.html";
        if (!plugin.hasWeb || !fs::is_regular_file(pluginHead, headEc)) continue;
        std::ifstream in(pluginHead, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        normalizeNewlines(content);
        if (!head.empty() && head.back() != '\n') head += "\n";
        head += content;
    }
    const SplashSettings& splash = project->getLoadingSettings().splash;
    std::string splashSetup;
    if (splash.enabled && config.mode != ExportMode::Desktop) {
        const auto logo = splash.loadLogo(project->getProjectPath());
        if (!logo.empty()) {
            // Keep one cover from the start of the download through the fade.
            // The canvas may occupy only part of the page.
            auto channel = [](float n) { return std::to_string((int)(n * 255 + 0.5f)); };
            const Vector3& rgb = splash.background;
            head += R"html(
<style id="doriax-splash">
@keyframes doriax-intro { from { opacity: 0; } to { opacity: 1; } }
body::before, body::after {
    content: ""; position: fixed; inset: 0; z-index: 2147483646;
    opacity: var(--doriax-splash-opacity, 1);
}
body::before {
    background: rgb()html" + channel(rgb.x) + "," + channel(rgb.y) + "," + channel(rgb.z) + R"html();
}
body::after {
    z-index: 2147483647; margin: auto; width: 60vw; height: 32vh; height: 32dvh;
    background: center / contain no-repeat url(data:image/png;base64,)html" + Base64::encode(logo.data(), logo.size()) + R"html();
    animation: doriax-intro )html" + std::to_string(splash.fadeIn) + R"html(s linear;
}
</style>
<script>
(() => {
    const cover = document.getElementById('doriax-splash');
    const app = new URL('{{DORIAX_APP_NAME}}', document.baseURI).href;
    // An anonymous wasm:// frame can also belong to a plugin. Require the
    // game's module URL or a frame from its generated loader.
    const ours = text => [app + '.js', app + '.wasm'].some(file =>
        text === file || text?.includes(file + ':'));
    cover.dataset.start = performance.now();
    cover.dismiss = () => {
        window.removeEventListener('error', failed, true);
        window.removeEventListener('unhandledrejection', failed);
        document.documentElement.style.removeProperty('--doriax-splash-opacity');
        cover.remove();
    };
    function failed(event) {
        // Only the generated loader and its WASM/data fetches own this cover.
        // A portal, analytics SDK or other script can fail independently.
        if (event.type === 'unhandledrejection') {
            if (!ours(event.reason?.stack)) return;
        } else if (event.target instanceof HTMLScriptElement) {
            if (event.target.src !== app + '.js') return;
        } else if (!ours(event.filename) && !ours(event.error?.stack)) {
            return;
        }
        cover.dismiss();
        // The Emscripten status area can be hidden by the project's web settings.
        const message = document.createElement('div');
        message.setAttribute('role', 'alert');
        message.style.cssText = 'position:fixed;inset:0 0 auto;z-index:2147483647;padding:1em;background:#101010;color:white';
        message.textContent = 'Could not start the game. See the browser console for details.';
        (document.body || document.documentElement).appendChild(message);
    }
    window.addEventListener('error', failed, true);
    window.addEventListener('unhandledrejection', failed);
})();
</script>
)html";
            // APP_NAME can be overridden at build time, including with a dotted name.
            splashSetup = R"cmake(if(WEB)
    get_filename_component(built "${APP_FILE}" NAME_WLE)
    string(REPLACE "{{DORIAX_APP_NAME}}" "${built}" head "${head}")
endif()
)cmake";
        }
    }
    value("head", head);
    script += splashSetup;
    value("resize", web.resizeCanvasToWindow ? "ON" : "OFF");
    value("hide_ui", web.hideEmscriptenUI ? "ON" : "OFF");
    value("name", stripDesktopEntryControlChars(project->getApplicationName(linuxSettings.applicationName)));
    value("comment", stripDesktopEntryControlChars(linuxSettings.comment));
    value("categories", stripDesktopEntryControlChars(linuxSettings.categories));
    script += R"cmake(
get_filename_component(output "${APP_FILE}" DIRECTORY)
get_filename_component(app "${APP_FILE}" NAME_WE)
if(WEB)
    # Keep the linker output untouched; repeated builds cannot duplicate inserts.
    file(READ "${APP_FILE}" html)
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/shell.html")
        file(READ "${CMAKE_CURRENT_LIST_DIR}/shell.html" shell)
        string(FIND "${shell}" "{{DORIAX_DEFAULT_HTML}}" marker)
        if(marker EQUAL -1)
            message(FATAL_ERROR "Custom web HTML shell must contain {{DORIAX_DEFAULT_HTML}}")
        endif()
        string(REPLACE "{{DORIAX_DEFAULT_HTML}}" "${html}" html "${shell}")
    endif()
    string(FIND "${html}" "<title>" first)
    string(FIND "${html}" "</title>" last)
    if(first GREATER_EQUAL 0 AND last GREATER first)
        math(EXPR first "${first} + 7")
        string(SUBSTRING "${html}" 0 ${first} prefix)
        string(SUBSTRING "${html}" ${last} -1 suffix)
        set(html "${prefix}${title}${suffix}")
    endif()
    set(extra "${head}\n")
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/favicon.png")
        file(COPY "${CMAKE_CURRENT_LIST_DIR}/favicon.png" DESTINATION "${output}")
        string(APPEND extra "<link rel=\"icon\" href=\"favicon.png\">\n")
    else()
        file(REMOVE "${output}/favicon.png")
    endif()
    if(resize)
        string(APPEND extra "<style>html, body { margin: 0; width: 100%; min-height: 100%; } #canvas { width: 100% !important; height: 100vh !important; height: 100dvh !important; display: block; border: 0; padding: 0; }</style>\n")
    endif()
    if(hide_ui)
        # Keep nodes alive: the SDK's status/print callbacks reference them.
        string(APPEND extra "<style>#emscripten_logo, .emscripten_logo, #status, #progress, #spinner, .spinner, #controls, #output, body > a[href='http://emscripten.org'], body > a[href='https://emscripten.org'] { display: none !important; } .emscripten_border { border: 0 !important; } body > hr { display: none; }</style>\n")
    endif()
    string(REPLACE "{{DORIAX_TITLE}}" "${title}" html "${html}")
    string(FIND "${html}" "{{DORIAX_HEAD_INCLUDE}}" marker)
    if(marker EQUAL -1)
        string(REPLACE "</head>" "${extra}</head>" html "${html}")
    else()
        string(REPLACE "{{DORIAX_HEAD_INCLUDE}}" "${extra}" html "${html}")
    endif()
    if(resize)
        # Phones lay the page out 980 pixels wide without the tag. The browser knows if the head has one, at its end.
        string(REPLACE "</head>" "<script>document.querySelector('meta[name=viewport i]') || document.head.insertAdjacentHTML('beforeend', '<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">')</script>\n</head>" html "${html}")
    endif()
    file(WRITE "${output}/${app}.export.html" "${html}")
    # Opened when the folder is served, unless the app itself is named index
    string(TOLOWER "${app}" lower)
    if(NOT lower STREQUAL "index")
        file(WRITE "${output}/index.html" "${html}")
    endif()
else()
    set(executable "${APP_FILE}")
    foreach(character IN ITEMS "\\" "\"" "`" "$")
        string(REPLACE "${character}" "\\${character}" executable "${executable}")
    endforeach()
    set(entry "[Desktop Entry]\nType=Application\nName=${name}\nComment=${comment}\nCategories=${categories}\nExec=\"${executable}\"\nPath=${output}\nTerminal=false\nStartupWMClass=${app}\n")
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../app_icon.png")
        file(COPY "${CMAKE_CURRENT_LIST_DIR}/../app_icon.png" DESTINATION "${output}")
        string(APPEND entry "Icon=${output}/app_icon.png\n")
    else()
        file(REMOVE "${output}/app_icon.png")
    endif()
    file(WRITE "${output}/${app}.desktop" "${entry}")
endif()
)cmake";
    FileUtils::writeIfChanged(settingsDir / "apply.cmake", script);
    cmakeContent += R"cmake(
if(TARGET ${APP_NAME} AND (EMSCRIPTEN OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    add_custom_target(doriax-export-settings ALL
        COMMAND "${CMAKE_COMMAND}" "-DAPP_FILE=$<TARGET_FILE:${APP_NAME}>" "-DWEB=${EMSCRIPTEN}"
            -P "${PROJECT_ROOT}/export-settings/apply.cmake"
        DEPENDS ${APP_NAME}
        VERBATIM)
endif()
)cmake";
    // CMake and the hand-maintained Xcode project must use the same IDs.
    replaceAll(cmakeContent, "set(APP_BUNDLE_IDENTIFIER \"org.doriax.doriaxengine\")",
        "if(CMAKE_SYSTEM_NAME STREQUAL \"iOS\")\nset(APP_BUNDLE_IDENTIFIER "
        + literal(project->getApplicationIdentifier(project->getIOSProjectSettings().bundleIdentifier))
        + ")\nelse()\nset(APP_BUNDLE_IDENTIFIER "
        + literal(project->getApplicationIdentifier(project->getMacOSProjectSettings().bundleIdentifier)) + ")\nendif()");
    replaceAll(cmakeContent, "MACOSX_BUNDLE_INFO_PLIST \"${DORIAX_ROOT}/workspaces/xcode/macos/Info.plist\"",
        "MACOSX_BUNDLE_INFO_PLIST \"${DORIAX_ROOT}/workspaces/xcode/macos/Info.plist\"\n"
        "                XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER ${APP_BUNDLE_IDENTIFIER}");
    return true;
}

fs::path editor::Exporter::scriptDirRelativePath(const fs::path& scriptDir) const {
    const fs::path projectRoot = project->getProjectPath().lexically_normal();
    const fs::path rootPath = (scriptDir.is_absolute() ? scriptDir : projectRoot / scriptDir).lexically_normal();
    const fs::path relPath = rootPath.lexically_relative(projectRoot);

    if (relPath.empty() || relPath.is_absolute() || *relPath.begin() == "..") {
        return {};
    }
    return relPath;
}

std::vector<std::string> editor::Exporter::getExportedScriptRoots() const {
    // copyCppScripts() mirrors the project-relative layout under scripts/, so a
    // root keeps its path there.
    std::vector<std::string> roots;
    for (const fs::path& scriptDir : project->getBuildScriptDirs()) {
        const fs::path relDir = scriptDirRelativePath(scriptDir);
        if (relDir.empty()) {
            continue;
        }
        roots.push_back(relDir == "." ? "scripts" : "scripts/" + FileUtils::pathToGenericUtf8(relDir));
    }
    return roots;
}

std::string editor::Exporter::buildScriptDirIncludes() const {
    std::string dirs;
    for (const std::string& root : getExportedScriptRoots()) {
        dirs += "\n        \"${PROJECT_ROOT}/" + root + "\"";
    }

    if (dirs.empty()) {
        return {};
    }
    return "target_include_directories(${APP_NAME} PRIVATE" + dirs + "\n    )";
}

std::vector<std::pair<std::string, unsigned int>> editor::Exporter::getSceneMaxValues() const {
    // Aggregate the per-scene maxima into a single project-wide capacity for each
    // HybridArray. SceneProject::maxValues is refreshed for every scene during
    // loadAndSaveAllScenes(), which always runs before copyEngine().
    SceneMaxValues agg;
    auto merge = [&agg](const SceneMaxValues& values) {
        agg.maxSubmeshes        = std::max(agg.maxSubmeshes, values.maxSubmeshes);
        agg.maxTilemapTilesRect = std::max(agg.maxTilemapTilesRect, values.maxTilemapTilesRect);
        agg.maxTilemapTiles     = std::max(agg.maxTilemapTiles, values.maxTilemapTiles);
        agg.maxTilemapFrames    = std::max(agg.maxTilemapFrames, values.maxTilemapFrames);
        agg.maxExternalBuffers  = std::max(agg.maxExternalBuffers, values.maxExternalBuffers);
        agg.maxSpriteFrames     = std::max(agg.maxSpriteFrames, values.maxSpriteFrames);
        agg.maxSpriteAnimationFrames = std::max(agg.maxSpriteAnimationFrames, values.maxSpriteAnimationFrames);
        agg.maxContainerBoxes     = std::max(agg.maxContainerBoxes, values.maxContainerBoxes);
        agg.maxBones            = std::max(agg.maxBones, values.maxBones);
        agg.maxShapes2D         = std::max(agg.maxShapes2D, values.maxShapes2D);
        agg.maxShapePoints2D    = std::max(agg.maxShapePoints2D, values.maxShapePoints2D);
        agg.maxShapes3D         = std::max(agg.maxShapes3D, values.maxShapes3D);
        agg.maxShapeVertices3D  = std::max(agg.maxShapeVertices3D, values.maxShapeVertices3D);
        agg.maxShapeIndices3D   = std::max(agg.maxShapeIndices3D, values.maxShapeIndices3D);
    };
    for (const SceneProject& sceneProject : project->getScenes()) {
        merge(sceneProject.maxValues);
    }
    // a script can spawn a bundle that no scene places
    merge(project->getBundleMaxValues());
    // what scripts make beyond that, as the project declares
    merge(project->getCapacities());

    // Floor each capacity at the engine default declared in core/Engine.h: growing past the
    // default sizes big models correctly, while never shrinking below the known-safe baseline.
    // This matters because the editor-time calc can undercount model-backed meshes (e.g.
    // numExternalBuffers is regenerated at runtime, not serialized) and cannot see content
    // created dynamically by scripts. Passing the macros themselves as the floor keeps these in
    // lockstep with the engine defaults (string literals are not macro-expanded; the bare macro
    // arguments are).
    auto capacity = [](unsigned int value, unsigned int engineDefault) { return std::max(value, engineDefault); };
    return {
        {"MAX_SUBMESHES", capacity(agg.maxSubmeshes, MAX_SUBMESHES)},
        {"MAX_TILEMAP_TILESRECT", capacity(agg.maxTilemapTilesRect, MAX_TILEMAP_TILESRECT)},
        {"MAX_TILEMAP_TILES", capacity(agg.maxTilemapTiles, MAX_TILEMAP_TILES)},
        {"MAX_TILEMAP_FRAMES", capacity(agg.maxTilemapFrames, MAX_TILEMAP_FRAMES)},
        {"MAX_SPRITE_FRAMES", capacity(agg.maxSpriteFrames, MAX_SPRITE_FRAMES)},
        // an animation can play every frame of a sprite
        {"MAX_SPRITE_ANIMATION_FRAMES", capacity(std::max(agg.maxSpriteAnimationFrames, agg.maxSpriteFrames), MAX_SPRITE_FRAMES)},
        {"MAX_CONTAINER_BOXES", capacity(agg.maxContainerBoxes, MAX_CONTAINER_BOXES)},
        {"MAX_EXTERNAL_BUFFERS", capacity(agg.maxExternalBuffers, MAX_EXTERNAL_BUFFERS)},
        {"MAX_BONES", capacity(agg.maxBones, MAX_BONES)},
        {"MAX_SHAPES_2D", capacity(agg.maxShapes2D, MAX_SHAPES_2D)},
        {"MAX_SHAPE_POINTS_2D", capacity(agg.maxShapePoints2D, MAX_SHAPE_POINTS_2D)},
        {"MAX_SHAPES_3D", capacity(agg.maxShapes3D, MAX_SHAPES_3D)},
        {"MAX_SHAPE_VERTICES_3D", capacity(agg.maxShapeVertices3D, MAX_SHAPE_VERTICES_3D)},
        {"MAX_SHAPE_INDICES_3D", capacity(agg.maxShapeIndices3D, MAX_SHAPE_INDICES_3D)},
    };
}

std::string editor::Exporter::buildSceneMaxValuesDefinitions() const {
    // First line reuses the marker's existing indentation; subsequent lines are
    // indented to match the surrounding standalone setup block (4 spaces).
    std::string out;
    for (const auto& [macro, value] : getSceneMaxValues()) {
        if (!out.empty()) out += "\n    ";
        out += "add_definitions(\"-D" + macro + "=" + std::to_string(value) + "\")";
    }
    return out;
}

bool editor::Exporter::writeAndroidProjectSettings() {
    const AndroidProjectSettings& android = project->getAndroidProjectSettings();
    if (!android.abiArmeabiV7a && !android.abiArm64V8a && !android.abiX86 && !android.abiX86_64) {
        setError("Android export needs at least one selected architecture");
        return false;
    }

    auto readText = [&](const fs::path& path, std::string& out) -> bool {
        std::ifstream ifs(path, std::ios::in | std::ios::binary);
        if (!ifs) {
            setError("Failed to read Android export file: " + path.string());
            return false;
        }
        out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        normalizeNewlines(out);
        return true;
    };

    const fs::path androidAppDir = config.targetDir / "workspaces" / "androidstudio" / "app";
    const fs::path buildGradlePath = androidAppDir / "build.gradle";
    const fs::path manifestPath = androidAppDir / "src" / "main" / "AndroidManifest.xml";
    const fs::path stringsPath = androidAppDir / "src" / "main" / "res" / "values" / "strings.xml";
    const fs::path stylesPath = androidAppDir / "src" / "main" / "res" / "values" / "styles.xml";
    const fs::path drawableDir = androidAppDir / "src" / "main" / "res" / "drawable";
    const fs::path adaptiveIconDir = androidAppDir / "src" / "main" / "res" / "mipmap-anydpi-v26";
    const fs::path mainActivityPath = config.targetDir / "platform" / "android" / "java" / "org" / "doriaxengine" / "doriax" / "MainActivity.java";

    const std::string appName = project->getApplicationName(android.applicationName);

    std::string gradle;
    if (!readText(buildGradlePath, gradle)) return false;
    for (const char* marker : {"compileSdk 36", "applicationId \"com.yourcompany.project\"",
            "minSdkVersion 24", "targetSdkVersion 36", "versionCode 1", "versionName \"1.0\"",
            "                abiFilters \"arm64-v8a\"\n"
            "                abiFilters \"x86\"\n"
            "                abiFilters \"armeabi-v7a\"\n"
            "                abiFilters \"x86_64\""}) {
        if (gradle.find(marker) == std::string::npos) {
            setError("Incompatible Android Gradle export template: missing " + std::string(marker));
            return false;
        }
    }

    // The optional services set their own floor
    unsigned int minSdk = android.minSdk;
    if (android.admobEnabled && minSdk < admobMinAndroidSdk) {
        Out::warning("Android Min SDK raised to %u, the lowest Google Mobile Ads supports", admobMinAndroidSdk);
        minSdk = admobMinAndroidSdk;
    }
    if (android.billingEnabled && minSdk < billingMinAndroidSdk) {
        Out::warning("Android Min SDK raised to %u, the lowest Google Play Billing supports", billingMinAndroidSdk);
        minSdk = billingMinAndroidSdk;
    }
    std::vector<NativePluginInfo> androidPlugins;
    for (const NativePluginInfo& plugin : plugins) {
        if (plugin.hasAndroid) androidPlugins.push_back(plugin);
    }
    for (const NativePluginInfo& plugin : androidPlugins) {
        if (plugin.androidMinSdk > minSdk) {
            Out::warning("Android Min SDK raised to %u, the lowest the %s plugin supports", plugin.androidMinSdk, plugin.name.c_str());
            minSdk = plugin.androidMinSdk;
        }
    }
    const unsigned int targetSdk = std::max(android.targetSdk, minSdk);
    // AndroidX libraries of the services need compileSdk 35
    const unsigned int compileSdk = (android.admobEnabled || android.billingEnabled) ? std::max(targetSdk, 35u) : targetSdk;

    replaceAll(gradle, "compileSdk 36", "compileSdk " + std::to_string(compileSdk));
    replaceAll(gradle, "applicationId \"com.yourcompany.project\"",
        "applicationId \"" + escapeGradleString(project->getApplicationIdentifier(android.packageName)) + "\"");
    replaceAll(gradle, "minSdkVersion 24", "minSdkVersion " + std::to_string(minSdk));
    replaceAll(gradle, "targetSdkVersion 36", "targetSdkVersion " + std::to_string(targetSdk));
    replaceAll(gradle, "versionCode 1", "versionCode " + std::to_string(project->getApplicationVersionCode(android.versionCode)));
    replaceAll(gradle, "versionName \"1.0\"",
        "versionName \"" + escapeGradleString(project->getApplicationVersion(android.versionName)) + "\"");

    std::vector<std::string> abis;
    if (android.abiArm64V8a) abis.push_back("\"arm64-v8a\"");
    if (android.abiX86) abis.push_back("\"x86\"");
    if (android.abiArmeabiV7a) abis.push_back("\"armeabi-v7a\"");
    if (android.abiX86_64) abis.push_back("\"x86_64\"");
    std::string abiLine = "                abiFilters ";
    for (size_t i = 0; i < abis.size(); i++) {
        if (i > 0) abiLine += ", ";
        abiLine += abis[i];
    }
    replaceAll(gradle,
        "                abiFilters \"arm64-v8a\"\n"
        "                abiFilters \"x86\"\n"
        "                abiFilters \"armeabi-v7a\"\n"
        "                abiFilters \"x86_64\"",
        abiLine);

    // Matched without versions, so SDK updates in the template keep working
    auto removeGradleLine = [&](const std::string& needle) -> bool {
        const size_t match = gradle.find(needle);
        if (match == std::string::npos) {
            setError("Incompatible Android Gradle export template: missing " + needle);
            return false;
        }
        const size_t lineStart = gradle.rfind('\n', match);
        const size_t eraseStart = (lineStart == std::string::npos) ? 0 : lineStart + 1;
        const size_t lineEnd = gradle.find('\n', match);
        const size_t eraseEnd = (lineEnd == std::string::npos) ? gradle.size() : lineEnd + 1;
        gradle.erase(eraseStart, eraseEnd - eraseStart);
        return true;
    };

    // MainActivity creates the wrappers by name, so they go with their libraries
    if (!android.admobEnabled) {
        if (!removeGradleLine("/platform/android/java-admob'")
                || !removeGradleLine("\"com.google.android.gms:play-services-ads:")
                || !removeGradleLine("\"com.google.android.ump:user-messaging-platform:")) {
            return false;
        }
    }
    if (!android.billingEnabled) {
        if (!removeGradleLine("/platform/android/java-billing'")
                || !removeGradleLine("\"com.android.billingclient:billing:")) {
            return false;
        }
    }
    if (!writeAndroidPlugins(androidPlugins, minSdk, compileSdk, gradle)) return false;
    FileUtils::writeIfChanged(buildGradlePath, gradle);

    const bool hasLauncherIcon = !android.launcherIcon.empty();
    const bool hasAdaptiveIcon = !android.adaptiveIconForeground.empty() && !android.adaptiveIconBackground.empty();
    std::string iconReference = "@mipmap/ic_launcher";

    if (hasLauncherIcon) {
        std::string copyError;
        if (!copyAndroidResourceFile(project, android.launcherIcon, drawableDir / "ic_launcher.png", copyError)) {
            setError(copyError);
            return false;
        }
        iconReference = "@drawable/ic_launcher";
    }

    if (hasAdaptiveIcon) {
        std::string copyError;
        if (!copyAndroidResourceFile(project, android.adaptiveIconForeground, drawableDir / "ic_launcher_foreground.png", copyError)) {
            setError(copyError);
            return false;
        }
        if (!copyAndroidResourceFile(project, android.adaptiveIconBackground, drawableDir / "ic_launcher_background.png", copyError)) {
            setError(copyError);
            return false;
        }

        std::string adaptiveIcon;
        adaptiveIcon += "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
        adaptiveIcon += "<adaptive-icon xmlns:android=\"http://schemas.android.com/apk/res/android\">\n";
        adaptiveIcon += "    <background android:drawable=\"@drawable/ic_launcher_background\" />\n";
        adaptiveIcon += "    <foreground android:drawable=\"@drawable/ic_launcher_foreground\" />\n";
        adaptiveIcon += "</adaptive-icon>\n";
        FileUtils::writeIfChanged(adaptiveIconDir / "ic_launcher.xml", adaptiveIcon);
        iconReference = "@mipmap/ic_launcher";
    }

    std::string manifest;
    manifest += "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
    manifest += "<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\">\n\n";
    bool wrotePermission = false;
    for (const std::string& permission : android.permissions) {
        const char* manifestName = androidPermissionManifestName(permission);
        if (!manifestName) continue;
        manifest += "    <uses-permission android:name=\"android.permission.";
        manifest += manifestName;
        manifest += "\" />\n";
        wrotePermission = true;
    }
    if (wrotePermission) manifest += "\n";
    manifest += "    <application\n";
    manifest += std::string("        android:allowBackup=\"") + (android.allowBackup ? "true" : "false") + "\"\n";
    manifest += "        android:icon=\"" + iconReference + "\"\n";
    manifest += "        android:label=\"@string/app_name\">\n\n";
    if (android.admobEnabled) {
        std::string admobAppId = android.admobAppId;
        if (admobAppId.empty()) {
            Out::warning("Android AdMob App ID is empty, so the export uses Google's sample app, which only shows test ads");
            admobAppId = androidSampleAdMobAppId;
        }
        manifest += "        <meta-data\n";
        manifest += "            android:name=\"com.google.android.gms.ads.APPLICATION_ID\"\n";
        manifest += "            android:value=\"" + escapeXmlAttribute(admobAppId) + "\"/>\n\n";
    }
    // PluginManager creates the class of each entry
    bool wrotePlugin = false;
    for (const NativePluginInfo& plugin : plugins) {
        if (plugin.androidClass.empty()) continue;
        manifest += "        <meta-data android:name=\"org.doriaxengine.plugin." + plugin.name + "\" android:value=\""
            + escapeXmlAttribute(plugin.androidClass) + "\" />\n";
        wrotePlugin = true;
    }
    if (wrotePlugin) manifest += "\n";
    manifest += "        <activity android:name=\".MainActivity\"\n";
    manifest += "            android:label=\"@string/app_name\"\n";
    manifest += "            android:configChanges=\"orientation|keyboardHidden|keyboard|navigation|screenSize\"\n";
    // One activity per engine: other intents go to onNewIntent
    manifest += "            android:launchMode=\"singleTask\"\n";
    manifest += "            android:theme=\"@style/AppTheme\"\n";
    const std::string orientation = androidOrientationManifestValue(android.orientation);
    if (!orientation.empty()) {
        manifest += "            android:screenOrientation=\"" + orientation + "\"\n";
    }
    manifest += "            android:exported=\"true\">\n";
    manifest += "            <meta-data android:name=\"android.app.lib_name\" android:value=\"doriax-android\" />\n";
    manifest += "            <intent-filter>\n";
    manifest += "                <action android:name=\"android.intent.action.MAIN\" />\n";
    manifest += "                <category android:name=\"android.intent.category.LAUNCHER\" />\n";
    manifest += "            </intent-filter>\n";
    manifest += "        </activity>\n";
    manifest += "    </application>\n\n";
    manifest += "    <uses-feature android:glEsVersion=\"0x00030000\" android:required=\"true\" />\n\n";
    manifest += "</manifest>";
    FileUtils::writeIfChanged(manifestPath, manifest);

    std::string strings;
    strings += "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n\n";
    strings += "<resources>\n";
    strings += "    <string name=\"app_name\" formatted=\"false\">" + escapeAndroidStringResource(appName) + "</string>\n";
    strings += "</resources>";
    FileUtils::writeIfChanged(stringsPath, strings);

    std::string styles;
    styles += "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n\n";
    styles += "<resources xmlns:android=\"http://schemas.android.com/apk/res/android\">\n";
    styles += "    <style name=\"AppTheme\" parent=\"Theme.AppCompat.Light.NoActionBar\">\n";
    styles += std::string("        <item name=\"android:windowFullscreen\">") + (android.fullscreen ? "true" : "false") + "</item>\n";
    styles += "    </style>\n";
    styles += "</resources>";
    FileUtils::writeIfChanged(stylesPath, styles);

    std::string activity;
    if (!readText(mainActivityPath, activity)) return false;
    if ((!android.fullscreen && (activity.find("WindowCompat.setDecorFitsSystemWindows(getWindow(), false);") == std::string::npos
            || activity.find("\t\thideSystemUI();\n") == std::string::npos))
            || (android.keepScreenOn && activity.find("\t\tsuper.onCreate(savedInstanceState);") == std::string::npos)) {
        setError("Incompatible Android Activity export template");
        return false;
    }
    if (!android.fullscreen) {
        replaceAll(activity,
            "\t\t// When true, the app will fit inside any system UI windows.\n"
            "\t\t// When false, we render behind any system UI windows.\n"
            "\t\tWindowCompat.setDecorFitsSystemWindows(getWindow(), false);\n"
            "\t\thideSystemUI();",
            "\t\t// When true, the app will fit inside any system UI windows.\n"
            "\t\t// When false, we render behind any system UI windows.\n"
            "\t\tWindowCompat.setDecorFitsSystemWindows(getWindow(), true);");
        replaceAll(activity, "\t\thideSystemUI();\n", "");
    }
    const std::string superOnCreate = "\t\tsuper.onCreate(savedInstanceState);";
    if (android.keepScreenOn && activity.find("FLAG_KEEP_SCREEN_ON") == std::string::npos) {
        replaceAll(activity, superOnCreate, "\t\tgetWindow().addFlags(LayoutParams.FLAG_KEEP_SCREEN_ON);\n\n" + superOnCreate);
    }
    FileUtils::writeIfChanged(mainActivityPath, activity);

    return true;
}

bool editor::Exporter::collectPlugins() {
    plugins.clear();
    const std::set<std::string>& disabled = project->getDisabledPlugins();

    std::vector<std::string> missing;
    std::vector<NativePluginInfo> found = NativePlugins::select(
        NativePlugins::scan(project->getProjectPath(), AppSettings::getPluginLibraryFolders()), disabled, project->getLibraryPlugins(), &missing);
    if (!missing.empty()) {
        setError("The project uses the " + missing.front() + " plugin, which this computer's plugin library doesn't have. "
            "Install it there, or stop using it in Project Settings > Plugins");
        return false;
    }

    for (NativePluginInfo& plugin : found) {
        // nothing of an editor tool ships
        if (plugin.library && plugin.isEditorTool()) continue;
        const auto used = project->getLibraryPlugins().find(plugin.name);
        if (plugin.library && used != project->getLibraryPlugins().end() && used->second != plugin.version) {
            Out::warning("The project was set up with the %s plugin %s, and the export takes %s from the plugin library",
                plugin.name.c_str(), used->second.empty() ? "without a version" : used->second.c_str(),
                plugin.version.empty() ? "it without a version" : plugin.version.c_str());
        }

        const std::string where = FileUtils::pathToGenericUtf8(
            NativePlugins::getProjectRelativePath(plugin.dir / NativePlugins::descriptorName, project->getProjectPath()));
        if (!plugin.error.empty()) {
            setError("Plugin " + where + " " + plugin.error);
            return false;
        }
        for (const std::string& warning : plugin.warnings) {
            Out::warning("Plugin %s %s", where.c_str(), warning.c_str());
        }
        // The export writes the module's own
        std::error_code ec;
        if (plugin.hasAndroid && fs::exists(plugin.getAndroidDir() / "build.gradle", ec)) {
            setError("Plugin " + where + " has an android/build.gradle, which the export writes. "
                "Dependencies go in the android section of " + std::string(NativePlugins::descriptorName));
            return false;
        }
        plugins.push_back(std::move(plugin));
    }

    std::vector<std::pair<fs::path, std::string>> targets;
    for (const NativePluginInfo& plugin : plugins) {
        const std::pair<const char*, bool> parts[] = {{NativePlugins::cppDirName, plugin.hasCpp},
            {NativePlugins::iosDirName, plugin.ios.present}, {NativePlugins::macosDirName, plugin.macos.present}};
        for (const auto& [part, present] : parts) {
            if (!present) continue;
            const fs::path target = fs::path(FileUtils::pathFromUtf8(getPluginExportPath(plugin, part)));
            for (const auto& [other, otherName] : targets) {
                if (isInsidePath(target, other) || isInsidePath(other, target)) {
                    setError("The " + otherName + " and " + plugin.name + " plugins would export to the same folder, "
                        + FileUtils::pathToGenericUtf8(target) + "; move one of them");
                    return false;
                }
            }
            targets.emplace_back(target, plugin.name);
        }
    }

    return true;
}

fs::path editor::Exporter::getPluginExportDir(const NativePluginInfo& plugin, const char* part) const {
    return getExportProjectRoot() / FileUtils::pathFromUtf8(getPluginExportPath(plugin, part));
}

std::string editor::Exporter::getPluginExportPath(const NativePluginInfo& plugin, const char* part) const {
    // outside the project, a plugin has no place of its own there
    if (plugin.library) {
        return FileUtils::pathToGenericUtf8(fs::path("plugins") / "library" / FileUtils::pathFromUtf8(plugin.name) / part);
    }
    const fs::path relative = NativePlugins::getProjectRelativePath(plugin.dir, project->getProjectPath());
    return FileUtils::pathToGenericUtf8((fs::path("plugins") / relative / part).lexically_normal());
}

bool editor::Exporter::copyPlugins() try {
    setProgress("Copying plugins...", 0.45f);

    const fs::path pluginsRoot = getExportProjectRoot() / "plugins";
    const bool sourceCode = config.mode == ExportMode::SourceCode;
    std::vector<fs::path> keptDirs;
    std::set<fs::path> keptFiles;

    for (const NativePluginInfo& plugin : plugins) {
        std::vector<const char*> parts;
        if (plugin.hasCpp) parts.push_back(NativePlugins::cppDirName);
        // Apple parts build only in the Source Code export
        if (sourceCode && plugin.ios.present) parts.push_back(NativePlugins::iosDirName);
        if (sourceCode && plugin.macos.present) parts.push_back(NativePlugins::macosDirName);

        for (const char* part : parts) {
            const fs::path source = plugin.dir / part;
            std::error_code ec;
            if (!fs::is_directory(source, ec)) continue;
            const fs::path target = getPluginExportDir(plugin, part);
            syncPluginTree(source, target, ec);
            if (ec) {
                setError("Failed to copy the " + std::string(part) + " part of the " + plugin.name + " plugin: " + ec.message());
                return false;
            }
            keptDirs.push_back(target.lexically_normal());
        }
    }

    if (config.mode != ExportMode::Desktop) {
        std::string webScript;
        if (!buildWebPluginsScript(findSdkRoot(), webScript)) return false;
        if (!webScript.empty()) {
            const fs::path webScriptPath = pluginsRoot / "web-plugins.js";
            std::error_code ec;
            fs::create_directories(pluginsRoot, ec);
            if (ec || !FileUtils::writeIfChanged(webScriptPath, webScript)) {
                setError("Failed to write the scripts of the web plugins");
                return false;
            }
            keptFiles.insert(webScriptPath.lexically_normal());
        }
    }

    // What Swift code of plugins sees of the engine and the app
    if (sourceCode) {
        bool swift = false;
        for (const NativePluginInfo& plugin : plugins) {
            for (const PluginApplePart* part : {&plugin.ios, &plugin.macos}) {
                const fs::path dir = (part == &plugin.ios) ? plugin.getIOSDir() : plugin.getMacOSDir();
                if (part->present && !appleSourceFiles(dir, {".swift"}).empty()) swift = true;
            }
        }
        if (swift) {
            std::string header = "// Written by the Doriax export: what the Swift code of plugins sees\n";
            header += "#import <TargetConditionals.h>\n";
            header += "#import \"DoriaxPlugin.h\"\n";
            if (project->getIOSProjectSettings().storeKitEnabled) {
                // the macOS app has no StoreKit adapter
                header += "#if TARGET_OS_IPHONE\n#import \"../../platform/apple/ios/StoreKitAdapter.h\"\n#endif\n";
            }
            const fs::path headerPath = pluginsRoot / "Plugins-Bridging-Header.h";
            std::error_code ec;
            fs::create_directories(pluginsRoot, ec);
            if (ec || !FileUtils::writeIfChanged(headerPath, header)) {
                setError("Failed to write the bridging header of the plugins");
                return false;
            }
            keptFiles.insert(headerPath.lexically_normal());
        }
    }

    // What plugins that are gone or disabled left there
    std::error_code ec;
    if (fs::exists(pluginsRoot, ec)) {
        std::vector<fs::path> stale;
        for (auto it = fs::recursive_directory_iterator(pluginsRoot, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const fs::path path = it->path().lexically_normal();
            const bool inKept = std::any_of(keptDirs.begin(), keptDirs.end(), [&](const fs::path& dir) { return isInsidePath(path, dir); });
            if (inKept) {
                it.disable_recursion_pending();
                continue;
            }
            const bool holdsKept = std::any_of(keptDirs.begin(), keptDirs.end(), [&](const fs::path& dir) { return isInsidePath(dir, path); })
                || std::any_of(keptFiles.begin(), keptFiles.end(), [&](const fs::path& file) { return isInsidePath(file, path); });
            if (!holdsKept) {
                stale.push_back(path);
                it.disable_recursion_pending();
            }
        }
        for (const fs::path& path : stale) fs::remove_all(path, ec);
        if (keptDirs.empty() && keptFiles.empty()) fs::remove_all(pluginsRoot, ec);
    }

    return true;
} catch (const fs::filesystem_error& e) {
    setError("Failed to copy plugins: " + std::string(e.what()));
    return false;
}

bool editor::Exporter::buildWebPluginsScript(const fs::path& sdkRoot, std::string& script) {
    script.clear();
    std::string pluginsScript;
    for (const NativePluginInfo& plugin : plugins) {
        if (!plugin.hasWeb) continue;
        const std::vector<fs::path> files = NativePlugins::listFiles(plugin.getWebDir(), {".js"});
        if (files.empty() && plugin.webClass.empty()) continue;

        // Its own scope; one that fails leaves the others
        pluginsScript += "\n// " + plugin.name + "\ntry {\n(function() {\n";
        for (const fs::path& file : files) {
            std::ifstream in(plugin.getWebDir() / file, std::ios::binary);
            if (!in) {
                setError("Failed to read " + FileUtils::pathToGenericUtf8(file) + " of the " + plugin.name + " plugin");
                return false;
            }
            std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            normalizeNewlines(content);
            pluginsScript += "// " + FileUtils::pathToGenericUtf8(file) + "\n" + content;
            if (!content.empty() && content.back() != '\n') pluginsScript += "\n";
        }
        if (!plugin.webClass.empty()) {
            pluginsScript += "DoriaxPlugin.register(\"" + plugin.name + "\", " + plugin.webClass + ");\n";
        }
        pluginsScript += "})();\n} catch (e) {\n    console.error('Plugin " + plugin.name + " failed to load:', e);\n}\n";
    }
    if (pluginsScript.empty()) return true;

    const fs::path basePath = sdkRoot / "platform" / "emscripten" / "DoriaxPlugin.js";
    std::ifstream baseIn(basePath, std::ios::binary);
    if (sdkRoot.empty() || !baseIn) {
        setError("Failed to read the base of web plugins: " + FileUtils::pathToUtf8(basePath));
        return false;
    }
    std::string base((std::istreambuf_iterator<char>(baseIn)), std::istreambuf_iterator<char>());
    normalizeNewlines(base);
    script = "// Written by the Doriax export: the web plugins of the project, run before the engine\n\n"
        + base + pluginsScript;
    return true;
}

std::string editor::Exporter::buildPluginSourcesCMake() const {
    std::string cmake = "# Plugins of the project: files under project/plugins build only where their part does\n";
    cmake += "    include_directories(BEFORE ${PROJECT_ROOT}/plugins)\n";
    cmake += "    file(GLOB_RECURSE DORIAX_PLUGIN_FILES ${PROJECT_ROOT_GLOB}/plugins/*)\n";
    cmake += "    if(DORIAX_PLUGIN_FILES)\n";
    cmake += "        list(REMOVE_ITEM PROJECT_SOURCE ${DORIAX_PLUGIN_FILES})\n";
    cmake += "    endif()\n";

    auto sourceList = [&](const NativePluginInfo& plugin, const char* part, const std::vector<fs::path>& files) {
        std::string list;
        for (const fs::path& file : files) {
            list += "            \"${PROJECT_ROOT}/" + escapeCMakeCString(getPluginExportPath(plugin, part) + "/" + FileUtils::pathToGenericUtf8(file)) + "\"\n";
        }
        return list;
    };
    for (const NativePluginInfo& plugin : plugins) {
        if (plugin.hasCpp) {
            const std::string sources = sourceList(plugin, NativePlugins::cppDirName,
                NativePlugins::listFiles(plugin.getCppDir(), {".cpp", ".cc", ".cxx", ".c"}));
            const std::string appleSources = sourceList(plugin, NativePlugins::cppDirName, NativePlugins::listFiles(plugin.getCppDir(), {".m", ".mm"}));
            if (!sources.empty() || !appleSources.empty()) {
                cmake += "    if(" + NativePlugins::getCMakeCondition(plugin.cppPlatforms) + ")\n";
                if (!sources.empty()) cmake += "        list(APPEND PROJECT_SOURCE\n" + sources + "        )\n";
                if (!appleSources.empty()) cmake += "        if(APPLE)\n            list(APPEND PROJECT_SOURCE\n" + appleSources + "            )\n        endif()\n";
                cmake += "    endif()\n";
            }
        }
        // Objective-C of Apple parts; Swift needs Xcode
        if (config.mode != ExportMode::SourceCode) continue;
        for (const PluginApplePart* part : {&plugin.ios, &plugin.macos}) {
            if (!part->present) continue;
            const bool ios = (part == &plugin.ios);
            const std::string sources = sourceList(plugin, ios ? NativePlugins::iosDirName : NativePlugins::macosDirName,
                appleSourceFiles(ios ? plugin.getIOSDir() : plugin.getMacOSDir(), {".m", ".mm", ".c", ".cpp", ".cc", ".cxx"}));
            if (sources.empty()) continue;
            cmake += "    if(" + applePartCMakeCondition(ios) + ")\n";
            cmake += "        list(APPEND PROJECT_SOURCE\n" + sources + "        )\n";
            cmake += "    endif()\n";
        }
    }
    return cmake;
}

std::string editor::Exporter::buildPluginTargetCMake() const {
    std::string cmake = "# Build files of the plugins, with DORIAX_PLUGIN_DIR set to their cpp folder\n";

    // Xcode signs the macOS app whole, after the build, and refuses unsigned code in it
    const std::set<std::string> sharedLibraries = {".dylib", ".so"};
    const bool signsLibraries = std::any_of(plugins.begin(), plugins.end(), [&](const NativePluginInfo& plugin) {
        return plugin.buildsCppFor("macos") && !NativePlugins::listFiles(plugin.getCppDir() / "bin" / "macos", sharedLibraries).empty();
    });
    if (signsLibraries) {
        cmake += "    if(" + applePartCMakeCondition(false) + ")\n";
        cmake += "        # Signs a plugin library in the app with the identity Xcode signs the app with\n";
        cmake += "        set(DORIAX_PLUGIN_SIGN_SCRIPT \"${CMAKE_BINARY_DIR}/sign-plugin-library.cmake\")\n";
        cmake += "        file(WRITE \"${DORIAX_PLUGIN_SIGN_SCRIPT}\" [=[\n"
                 "if(\"$ENV{CODE_SIGNING_ALLOWED}\" STREQUAL \"NO\")\n"
                 "    return()\n"
                 "endif()\n"
                 "set(identity \"$ENV{EXPANDED_CODE_SIGN_IDENTITY}\")\n"
                 "if(identity STREQUAL \"\")\n"
                 "    set(identity \"-\")\n"
                 "endif()\n"
                 "execute_process(COMMAND codesign --force --sign \"${identity}\" --timestamp=none \"${LIBRARY}\" RESULT_VARIABLE result)\n"
                 "if(NOT result EQUAL 0)\n"
                 "    message(FATAL_ERROR \"Failed to sign ${LIBRARY}\")\n"
                 "endif()\n"
                 "]=])\n";
        cmake += "    endif()\n";
    }

    for (const NativePluginInfo& plugin : plugins) {
        for (const std::string& platform : {std::string("windows"), std::string("linux"), std::string("macos")}) {
            if (!plugin.buildsCppFor(platform)) continue;
            const fs::path binDir = plugin.getCppDir() / "bin" / platform;
            const std::vector<fs::path> libraries = NativePlugins::listFiles(binDir, {});
            if (libraries.empty()) continue;
            cmake += "    if(" + NativePlugins::getCMakeCondition({platform}) + ")\n";
            cmake += "        add_custom_command(TARGET ${APP_NAME} POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different\n";
            for (const fs::path& library : libraries) {
                cmake += "            \"${PROJECT_ROOT}/" + escapeCMakeCString(getPluginExportPath(plugin, NativePlugins::cppDirName) + "/bin/" + platform + "/"
                    + FileUtils::pathToGenericUtf8(library)) + "\"\n";
            }
            cmake += "            \"$<TARGET_FILE_DIR:${APP_NAME}>\" VERBATIM)\n";
            // in the app bundle, the copies take the app's signature before Xcode signs it
            const std::vector<fs::path> codeFiles = (platform == "macos") ? NativePlugins::listFiles(binDir, sharedLibraries) : std::vector<fs::path>();
            if (!codeFiles.empty()) {
                cmake += "        if(" + applePartCMakeCondition(false) + ")\n";
                cmake += "            add_custom_command(TARGET ${APP_NAME} POST_BUILD\n";
                for (const fs::path& library : codeFiles) {
                    cmake += "                COMMAND ${CMAKE_COMMAND} \"-DLIBRARY=$<TARGET_FILE_DIR:${APP_NAME}>/"
                        + escapeCMakeCString(FileUtils::pathToGenericUtf8(library.filename())) + "\" -P \"${DORIAX_PLUGIN_SIGN_SCRIPT}\"\n";
                }
                cmake += "                VERBATIM)\n";
                cmake += "        endif()\n";
            }
            if (platform == "linux") cmake += "        set_property(TARGET ${APP_NAME} APPEND PROPERTY BUILD_RPATH \"$ORIGIN\")\n";
            if (platform == "macos") cmake += "        set_property(TARGET ${APP_NAME} APPEND PROPERTY BUILD_RPATH \"@executable_path\")\n";
            cmake += "    endif()\n";
        }
        std::error_code ec;
        if (plugin.hasCpp && fs::is_regular_file(plugin.getCppDir() / NativePlugins::cppBuildFileName, ec)) {
            cmake += "    if(" + NativePlugins::getCMakeCondition(plugin.cppPlatforms) + ")\n";
            cmake += "        set(DORIAX_PLUGIN_DIR \"${PROJECT_ROOT}/" + escapeCMakeCString(getPluginExportPath(plugin, NativePlugins::cppDirName)) + "\")\n";
            cmake += "        include(\"${DORIAX_PLUGIN_DIR}/" + std::string(NativePlugins::cppBuildFileName) + "\")\n";
            cmake += "    endif()\n";
        }
        for (const PluginApplePart* part : {&plugin.ios, &plugin.macos}) {
            if (config.mode != ExportMode::SourceCode || !part->present || part->frameworks.empty()) continue;
            const bool ios = (part == &plugin.ios);
            cmake += "    if(" + applePartCMakeCondition(ios) + ")\n";
            cmake += "        target_link_libraries(${APP_NAME} PRIVATE";
            for (const std::string& framework : part->frameworks) cmake += " \"-framework " + framework + "\"";
            cmake += ")\n    endif()\n";
        }
    }
    cmake += "    if(EMSCRIPTEN AND EXISTS \"${PROJECT_ROOT}/plugins/web-plugins.js\")\n";
    cmake += "        target_link_options(${APP_NAME} PRIVATE \"SHELL:--pre-js \\\"${PROJECT_ROOT}/plugins/web-plugins.js\\\"\")\n";
    cmake += "        set_property(TARGET ${APP_NAME} APPEND PROPERTY LINK_DEPENDS \"${PROJECT_ROOT}/plugins/web-plugins.js\")\n";
    cmake += "    endif()";
    return cmake;
}

bool editor::Exporter::writeAndroidPlugins(const std::vector<NativePluginInfo>& androidPlugins, unsigned int minSdk, unsigned int compileSdk,
                                           std::string& appGradle) {
    const fs::path workspaceDir = config.targetDir / "workspaces" / "androidstudio";
    const fs::path apiGradlePath = workspaceDir / "plugin-api" / "build.gradle";
    const fs::path settingsPath = workspaceDir / "settings.gradle";
    const fs::path rootGradlePath = workspaceDir / "build.gradle";

    auto readText = [&](const fs::path& path, std::string& out) -> bool {
        std::ifstream ifs(path, std::ios::in | std::ios::binary);
        if (!ifs) {
            setError("Failed to read Android export file: " + path.string());
            return false;
        }
        out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        normalizeNewlines(out);
        return true;
    };

    const std::string compileSdkLine = "compileSdk " + std::to_string(compileSdk);
    const std::string minSdkLine = "minSdkVersion " + std::to_string(minSdk);

    // A library can't ask for a newer Android than the app it goes into
    std::string apiGradle;
    if (!readText(apiGradlePath, apiGradle)) return false;
    if (apiGradle.find("compileSdk 36") == std::string::npos || apiGradle.find("minSdkVersion 24") == std::string::npos) {
        setError("Incompatible Android Gradle export template: plugin-api/build.gradle");
        return false;
    }
    replaceAll(apiGradle, "compileSdk 36", compileSdkLine);
    replaceAll(apiGradle, "minSdkVersion 24", minSdkLine);
    FileUtils::writeIfChanged(apiGradlePath, apiGradle);

    if (androidPlugins.empty()) return true;

    std::string settings;
    std::string rootGradle;
    if (!readText(settingsPath, settings) || !readText(rootGradlePath, rootGradle)) return false;

    settings += "\n\n// Plugins of the project\n";
    appGradle += "\n\n// Plugins of the project\ndependencies {\n";
    std::vector<std::string> repositories;

    for (const NativePluginInfo& plugin : androidPlugins) {
        // under :plugins, apart from the workspace's own :plugin-api
        const std::string module = ":plugins:" + plugin.name;
        const fs::path moduleDir = workspaceDir / "plugins" / plugin.name;
        const fs::path sourceDir = plugin.getAndroidDir();

        std::error_code ec;
        if (fs::is_directory(sourceDir, ec)) {
            copyTreeIfChanged(sourceDir, moduleDir, ec, true, true);
        } else {
            fs::create_directories(moduleDir, ec);
        }
        if (ec) {
            setError("Failed to copy the " + plugin.name + " plugin: " + ec.message());
            return false;
        }

        bool hasAar = false;
        if (fs::is_directory(moduleDir / "libs", ec)) {
            for (const auto& entry : fs::directory_iterator(moduleDir / "libs", ec)) {
                if (entry.path().extension() == ".aar") hasAar = true;
            }
        }

        std::string gradle;
        gradle += "// Written by the Doriax export from the " + plugin.name + " plugin of the project\n";
        gradle += "apply plugin: 'com.android.library'\n\n";
        gradle += "android {\n";
        gradle += "    namespace = '" + plugin.androidNamespace + "'\n";
        gradle += "    " + compileSdkLine + "\n";
        gradle += "    defaultConfig {\n";
        gradle += "        " + minSdkLine + "\n";
        if (fs::exists(moduleDir / "proguard-rules.pro", ec)) {
            gradle += "        consumerProguardFiles 'proguard-rules.pro'\n";
        }
        gradle += "    }\n\n";
        gradle += "    sourceSets {\n";
        gradle += "        main {\n";
        if (fs::exists(moduleDir / "AndroidManifest.xml", ec)) {
            gradle += "            manifest.srcFile 'AndroidManifest.xml'\n";
        }
        gradle += "            java.srcDirs = ['java']\n";
        gradle += "            kotlin.srcDirs = ['java']\n";
        gradle += "            res.srcDirs = ['res']\n";
        gradle += "            jniLibs.srcDirs = ['jniLibs']\n";
        gradle += "        }\n";
        gradle += "    }\n";
        gradle += "}\n\n";
        gradle += "dependencies {\n";
        gradle += "    implementation project(':plugin-api')\n";
        gradle += "    implementation fileTree(dir: 'libs', include: ['*.jar'])\n";
        // A library can't pack an .aar, so the app takes it
        if (hasAar) gradle += "    compileOnly fileTree(dir: 'libs', include: ['*.aar'])\n";
        for (const std::string& dependency : plugin.androidDependencies) {
            gradle += "    implementation '" + dependency + "'\n";
        }
        gradle += "}\n";
        FileUtils::writeIfChanged(moduleDir / "build.gradle", gradle);

        settings += "include '" + module + "'\n";
        settings += "project('" + module + "').projectDir = file('plugins/" + plugin.name + "')\n";

        appGradle += "    implementation project('" + module + "')\n";
        if (hasAar) appGradle += "    implementation fileTree(dir: '../plugins/" + plugin.name + "/libs', include: ['*.aar'])\n";

        for (const std::string& repository : plugin.androidRepositories) {
            if (std::find(repositories.begin(), repositories.end(), repository) == repositories.end()) {
                repositories.push_back(repository);
            }
        }
    }

    appGradle += "}\n";
    FileUtils::writeIfChanged(settingsPath, settings);

    if (!repositories.empty()) {
        rootGradle += "\n\n// Repositories of the project's plugins\nallprojects {\n    repositories {\n";
        for (const std::string& repository : repositories) {
            rootGradle += "        maven { url = uri('" + repository + "') }\n";
        }
        rootGradle += "    }\n}\n";
        FileUtils::writeIfChanged(rootGradlePath, rootGradle);
    }

    return true;
}

bool editor::Exporter::writeAppleProjectSettings() {
    const fs::path xcodeDir = config.targetDir / "workspaces" / "xcode";
    const fs::path iosPlistPath = xcodeDir / "ios" / "Info.plist";
    const fs::path macOSPlistPath = xcodeDir / "macos" / "Info.plist";
    const fs::path appIconSetDir = xcodeDir / "Assets.xcassets" / "AppIcon.appiconset";

    auto readText = [&](const fs::path& path, std::string& out) -> bool {
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            out.clear();
            return true;
        }
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) {
            setError("Failed to read Apple export file: " + path.string());
            return false;
        }
        out.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        normalizeNewlines(out);
        return true;
    };

    auto writeAppleIconPng = [&](const fs::path& sourcePath, const fs::path& outputPath, int size) -> bool {
        if (sourcePath.empty()) return true;

        fs::path source = resolveProjectFile(project, sourcePath);
        int srcWidth = 0, srcHeight = 0;
        const ImageFile::Pixels srcPixels = ImageFile::load(source, srcWidth, srcHeight);
        if (!srcPixels) {
            setError("Apple icon could not be loaded: " + source.string());
            return false;
        }

        std::vector<unsigned char> pixels((size_t)size * size * 4);
        if (srcWidth == size && srcHeight == size) {
            memcpy(pixels.data(), srcPixels.get(), pixels.size());
        } else {
            stbir_resize_uint8_srgb(srcPixels.get(), srcWidth, srcHeight, 0,
                                    pixels.data(), size, size, 0, STBIR_RGBA);
        }

        std::error_code ec;
        fs::create_directories(outputPath.parent_path(), ec);
        if (ec) {
            setError("Failed to create Apple icon directory: " + ec.message());
            return false;
        }
        if (!ImageFile::writePng(outputPath, pixels.data(), size, size)) {
            setError("Failed to write Apple icon: " + outputPath.string());
            return false;
        }
        return true;
    };

    const MacOSProjectSettings& macOS = project->getMacOSProjectSettings();
    std::string macOSPlist;
    if (!readText(macOSPlistPath, macOSPlist)) {
        return false;
    }
    if (!macOSPlist.empty()) {
        const std::string appName = project->getApplicationName(macOS.applicationName);
        replacePlistStringValue(macOSPlist, "CFBundleName", appName);
        replacePlistStringValue(macOSPlist, "CFBundleDisplayName", appName);
        replacePlistStringValue(macOSPlist, "CFBundleIdentifier", project->getApplicationIdentifier(macOS.bundleIdentifier));
        replacePlistStringValue(macOSPlist, "CFBundleShortVersionString",
            Project::toAppleVersion(project->getApplicationVersion(macOS.versionName)));
        replacePlistStringValue(macOSPlist, "CFBundleVersion",
            Project::toAppleVersion(project->getApplicationBuild(macOS.buildNumber)));
        replacePlistBoolValue(macOSPlist, "NSHighResolutionCapable", macOS.highDpi);
        writePlistPlugins(macOSPlist, false);
        FileUtils::writeIfChanged(macOSPlistPath, macOSPlist);
    }

    const IOSProjectSettings& ios = project->getIOSProjectSettings();
    // Keep signing/build settings consistent with the generated Info.plist.
    const fs::path projectFile = xcodeDir / "Doriax.xcodeproj" / "project.pbxproj";
    std::string xcodeProject;
    if (!readText(projectFile, xcodeProject)) return false;

    // This workspace builds the engine from its own file list, not engine/CMakeLists.txt,
    // so the physics switches have to be mirrored here too.
    auto removeProjectLinesContaining = [&](const std::string& needle) {
        size_t match = 0;
        while ((match = xcodeProject.find(needle, match)) != std::string::npos) {
            const size_t lineStart = xcodeProject.rfind('\n', match);
            const size_t eraseStart = lineStart == std::string::npos ? 0 : lineStart + 1;
            const size_t lineEnd = xcodeProject.find('\n', match);
            const size_t eraseEnd = lineEnd == std::string::npos ? xcodeProject.size() : lineEnd + 1;
            xcodeProject.erase(eraseStart, eraseEnd - eraseStart);
            match = eraseStart;
        }
    };
    auto removeProjectEntriesWithId = [&](const std::string& id) {
        bool removedObject = false;
        bool removedReference = false;
        size_t match = 0;
        while ((match = xcodeProject.find(id, match)) != std::string::npos) {
            const size_t lineStart = xcodeProject.rfind('\n', match);
            const size_t eraseStart = lineStart == std::string::npos ? 0 : lineStart + 1;
            const size_t lineEnd = xcodeProject.find('\n', match);
            const size_t currentLineEnd = lineEnd == std::string::npos ? xcodeProject.size() : lineEnd;
            const size_t assignment = xcodeProject.find('=', match);
            const bool isObject = assignment < currentLineEnd;

            size_t eraseEnd = lineEnd == std::string::npos ? xcodeProject.size() : lineEnd + 1;
            if (isObject) {
                // These PBXBuildFile/PBXTargetDependency objects have no nested dictionaries.
                const size_t objectStart = xcodeProject.find_first_not_of(" \t\r\n", assignment + 1);
                const size_t objectEnd = xcodeProject.find('}', objectStart);
                const size_t terminator = objectEnd == std::string::npos ? std::string::npos
                    : xcodeProject.find_first_not_of(" \t\r\n", objectEnd + 1);
                if (objectStart == std::string::npos || xcodeProject[objectStart] != '{'
                    || objectEnd == std::string::npos || terminator == std::string::npos
                    || xcodeProject[terminator] != ';'
                    || xcodeProject.find('{', objectStart + 1) < objectEnd) {
                    setError("Apple export template contains an incomplete PBX object: " + id);
                    return false;
                }
                const size_t objectLineEnd = xcodeProject.find('\n', terminator + 1);
                eraseEnd = objectLineEnd == std::string::npos ? xcodeProject.size() : objectLineEnd + 1;
                removedObject = true;
            } else {
                removedReference = true;
            }
            xcodeProject.erase(eraseStart, eraseEnd - eraseStart);
            match = eraseStart;
        }
        if (!removedObject || !removedReference) {
            setError("Apple export template is missing a PBX object or reference: " + id);
            return false;
        }
        return true;
    };

    // Object ids drift whenever the workspace is edited in Xcode, so they are looked
    // up through the names Xcode keeps in the trailing comments.
    auto leadingObjectId = [](const std::string& line) {
        const size_t idStart = line.find_first_not_of(" \t");
        if (idStart == std::string::npos) return std::string();
        const size_t idEnd = line.find(' ', idStart);
        if (idEnd == std::string::npos) return std::string();
        return line.substr(idStart, idEnd - idStart);
    };
    auto collectBackendObjectIds = [&](const std::string& backendTarget) {
        // "<id> /* libjoltphysics-macos.a in Frameworks */ = {isa = PBXBuildFile; ...}"
        const std::string libraryComment = "/* lib" + backendTarget + "-";
        // "target = <id> /* joltphysics-macos */;" inside a PBXTargetDependency object
        const std::string targetComment = "/* " + backendTarget + "-";

        std::vector<std::string> ids;
        std::string pendingDependencyId;
        size_t lineStart = 0;
        while (lineStart < xcodeProject.size()) {
            size_t lineEnd = xcodeProject.find('\n', lineStart);
            if (lineEnd == std::string::npos) lineEnd = xcodeProject.size();
            const std::string line = xcodeProject.substr(lineStart, lineEnd - lineStart);
            lineStart = lineEnd + 1;

            if (line.find(libraryComment) != std::string::npos
                && line.find(".a in Frameworks */ = {isa = PBXBuildFile;") != std::string::npos) {
                const std::string id = leadingObjectId(line);
                if (!id.empty()) ids.push_back(id);
                continue;
            }
            if (line.find("/* PBXTargetDependency */ = {") != std::string::npos) {
                pendingDependencyId = leadingObjectId(line);
                continue;
            }
            if (pendingDependencyId.empty()) continue;
            if (line.find("target = ") != std::string::npos && line.find(targetComment) != std::string::npos) {
                ids.push_back(pendingDependencyId);
                pendingDependencyId.clear();
            } else if (line.find("};") != std::string::npos) {
                pendingDependencyId.clear();
            }
        }
        return ids;
    };
    auto unlinkBackend = [&](const std::string& backendTarget) {
        const std::vector<std::string> ids = collectBackendObjectIds(backendTarget);
        if (ids.empty()) {
            setError("Apple export template has no " + backendTarget + " link or dependency entries to remove");
            return false;
        }
        for (const std::string& id : ids) {
            if (!removeProjectEntriesWithId(id)) return false;
        }
        return true;
    };

    std::vector<std::string> excludedPhysicsSources;
    if (!project->isPhysics2DEnabled()) {
        removeProjectLinesContaining("DORIAX_PHYSICS_2D,");
        excludedPhysicsSources.insert(excludedPhysicsSources.end(), {
            "Body2D.cpp", "Character2D.cpp", "Contact2D.cpp", "Joint2D.cpp", "Manifold2D.cpp", "Ragdoll2D.cpp"
        });
        if (!unlinkBackend("box2d")) return false;
    }
    if (!project->isPhysics3DEnabled()) {
        removeProjectLinesContaining("DORIAX_PHYSICS_3D,");
        excludedPhysicsSources.insert(excludedPhysicsSources.end(), {
            "Body3D.cpp", "Character3D.cpp", "Collider3D.cpp", "CollideShapeResult3D.cpp", "Contact3D.cpp", "Joint3D.cpp", "Ragdoll3D.cpp", "SoftBody3D.cpp"
        });
        if (!unlinkBackend("joltphysics")) return false;
    }

    // "<id> /* StoreKitAdapter.swift in Sources */ = {isa = PBXBuildFile; ...}" and its build phase entry
    auto removeBuildFile = [&](const std::string& buildFile) {
        const size_t match = xcodeProject.find("/* " + buildFile + " */ = {isa = PBXBuildFile;");
        if (match == std::string::npos) {
            setError("Apple export template has no " + buildFile + " entry to remove");
            return false;
        }
        const size_t lineStart = xcodeProject.rfind('\n', match) + 1;
        return removeProjectEntriesWithId(leadingObjectId(xcodeProject.substr(lineStart, match - lineStart)));
    };

    // Without AdMob the iOS app neither links Google Mobile Ads nor compiles its adapter
    if (!ios.admobEnabled) {
        removeProjectLinesContaining("DORIAX_ADMOB,");
        for (const char* buildFile : {"GoogleMobileAds.xcframework in Frameworks",
                "UserMessagingPlatform.xcframework in Frameworks", "GoogleMobileAdsPlaceholder.swift in Sources"}) {
            if (!removeBuildFile(buildFile)) return false;
        }
    }
    // Without App Store purchases it compiles no StoreKit adapter, nor its bridging header
    if (!ios.storeKitEnabled) {
        removeProjectLinesContaining("DORIAX_STOREKIT,");
        removeProjectLinesContaining("SWIFT_OBJC_BRIDGING_HEADER = ");
        if (!removeBuildFile("StoreKitAdapter.swift in Sources")) return false;
    }

    std::string excludedSources;
    for (const std::string& source : excludedPhysicsSources) {
        if (!excludedSources.empty()) excludedSources += " ";
        excludedSources += source;
    }
    if (!excludedSources.empty()) {
        replaceAll(xcodeProject, "EXCLUDED_SOURCE_FILE_NAMES = \"\";",
            "EXCLUDED_SOURCE_FILE_NAMES = \"" + excludedSources + "\";");
    }

    size_t blockStart = 0;
    while ((blockStart = xcodeProject.find("buildSettings = {", blockStart)) != std::string::npos) {
        const size_t blockEnd = xcodeProject.find("};", blockStart);
        if (blockEnd == std::string::npos) break;
        std::string block = xcodeProject.substr(blockStart, blockEnd - blockStart);
        const bool isIOS = block.find("INFOPLIST_FILE = ios/Info.plist;") != std::string::npos;
        const bool isMacOS = block.find("INFOPLIST_FILE = macos/Info.plist;") != std::string::npos;
        if (isIOS || isMacOS) {
            const std::string key = "PRODUCT_BUNDLE_IDENTIFIER = ";
            const size_t start = block.find(key);
            const size_t end = block.find(';', start);
            if (start == std::string::npos || end == std::string::npos) {
                setError("Apple export template is missing PRODUCT_BUNDLE_IDENTIFIER");
                return false;
            }
            block.replace(start + key.size(), end - start - key.size(),
                "\"" + project->getApplicationIdentifier(isIOS ? ios.bundleIdentifier : macOS.bundleIdentifier) + "\"");
            xcodeProject.replace(blockStart, blockEnd - blockStart, block);
        }
        blockStart += block.size() + 2;
    }
    if (!addXcodeProjectSources(xcodeProject) || !writeXcodeBuildSettings(xcodeProject) || !addXcodePluginSettings(xcodeProject)) return false;
    FileUtils::writeIfChanged(projectFile, xcodeProject);
    std::string iosPlist;
    if (!readText(iosPlistPath, iosPlist)) {
        return false;
    }
    if (!iosPlist.empty()) {
        const std::string appName = project->getApplicationName(ios.applicationName);
        replacePlistStringValue(iosPlist, "CFBundleName", appName);
        replacePlistStringValue(iosPlist, "CFBundleDisplayName", appName);
        replacePlistStringValue(iosPlist, "CFBundleIdentifier", project->getApplicationIdentifier(ios.bundleIdentifier));
        replacePlistStringValue(iosPlist, "CFBundleShortVersionString",
            Project::toAppleVersion(project->getApplicationVersion(ios.versionName)));
        replacePlistStringValue(iosPlist, "CFBundleVersion",
            Project::toAppleVersion(project->getApplicationBuild(ios.buildNumber)));
        replacePlistBoolValue(iosPlist, "UIStatusBarHidden", ios.hideStatusBar);
        replacePlistBoolValue(iosPlist, "CADisableMinimumFrameDurationOnPhone", ios.supportsHighRefreshRate);
        if (ios.orientation != IOSOrientation::Any) {
            const bool portrait = ios.orientation == IOSOrientation::Portrait;
            const std::string prefix = "\t\t<string>UIInterfaceOrientation";
            setPlistValue(iosPlist, "UISupportedInterfaceOrientations", "\t<array>\n"
                + prefix + (portrait ? "Portrait" : "LandscapeLeft") + "</string>\n"
                + prefix + (portrait ? "PortraitUpsideDown" : "LandscapeRight") + "</string>\n\t</array>\n");
            // or the App Store wants all four on an iPad
            replacePlistBoolValue(iosPlist, "UIRequiresFullScreen", true);
        }

        if (ios.admobEnabled) {
            std::string admobAppId = ios.admobAppId;
            if (admobAppId.empty()) {
                Out::warning("iOS AdMob App ID is empty, so the export uses Google's sample app, which only shows test ads");
                admobAppId = iosSampleAdMobAppId;
            }
            replacePlistStringValue(iosPlist, "GADApplicationIdentifier", admobAppId);
        } else {
            removePlistStringValue(iosPlist, "GADApplicationIdentifier");
        }
        // the tracking prompt text; without it the consent form skips the IDFA message
        if (ios.admobEnabled && !ios.trackingUsageDescription.empty()) {
            replacePlistStringValue(iosPlist, "NSUserTrackingUsageDescription", ios.trackingUsageDescription);
        } else {
            removePlistStringValue(iosPlist, "NSUserTrackingUsageDescription");
        }
        writePlistPlugins(iosPlist, true);
        FileUtils::writeIfChanged(iosPlistPath, iosPlist);
    }

    const fs::path iosViewControllerPath = config.targetDir / "platform" / "apple" / "ios" / "ViewController.m";
    std::string viewController;
    if (!readText(iosViewControllerPath, viewController)) {
        return false;
    }
    if (!viewController.empty()) {
        if (viewController.find("prefersHomeIndicatorAutoHidden") == std::string::npos) {
            const std::string method = std::string("\n- (BOOL)prefersHomeIndicatorAutoHidden\n{\n    return ")
                + (ios.hideHomeIndicator ? "YES" : "NO") + ";\n}\n";
            const size_t endPos = viewController.rfind("@end");
            if (endPos != std::string::npos) {
                viewController.insert(endPos, method);
                FileUtils::writeIfChanged(iosViewControllerPath, viewController);
            }
        } else {
            replaceAll(viewController, "return YES;\n}\n\n@end", std::string("return ") + (ios.hideHomeIndicator ? "YES" : "NO") + ";\n}\n\n@end");
            replaceAll(viewController, "return NO;\n}\n\n@end", std::string("return ") + (ios.hideHomeIndicator ? "YES" : "NO") + ";\n}\n\n@end");
            FileUtils::writeIfChanged(iosViewControllerPath, viewController);
        }
    }

    if (!ios.icon.empty() || !macOS.icon.empty()) {
        struct AppleIconSlot {
            const char* filename;
            const char* idiom;
            const char* platform;
            const char* sizeText;
            const char* scale;
            int pixelSize;
            bool ios;
        };
        const AppleIconSlot slots[] = {
            {"AppIcon-iOS-1024.png", "universal", "ios", "1024x1024", nullptr, 1024, true},
            {"AppIcon-mac-16.png", "mac", nullptr, "16x16", "1x", 16, false},
            {"AppIcon-mac-16@2x.png", "mac", nullptr, "16x16", "2x", 32, false},
            {"AppIcon-mac-32.png", "mac", nullptr, "32x32", "1x", 32, false},
            {"AppIcon-mac-32@2x.png", "mac", nullptr, "32x32", "2x", 64, false},
            {"AppIcon-mac-128.png", "mac", nullptr, "128x128", "1x", 128, false},
            {"AppIcon-mac-128@2x.png", "mac", nullptr, "128x128", "2x", 256, false},
            {"AppIcon-mac-256.png", "mac", nullptr, "256x256", "1x", 256, false},
            {"AppIcon-mac-256@2x.png", "mac", nullptr, "256x256", "2x", 512, false},
            {"AppIcon-mac-512.png", "mac", nullptr, "512x512", "1x", 512, false},
            {"AppIcon-mac-512@2x.png", "mac", nullptr, "512x512", "2x", 1024, false},
        };

        std::string contents;
        contents += "{\n";
        contents += "  \"images\" : [\n";
        bool first = true;
        for (const AppleIconSlot& slot : slots) {
            const fs::path source = slot.ios ? ios.icon : macOS.icon;
            if (!source.empty() && !writeAppleIconPng(source, appIconSetDir / slot.filename, slot.pixelSize)) {
                return false;
            }
            if (!first) contents += ",\n";
            first = false;
            contents += "    {\n";
            if (!source.empty()) contents += "      \"filename\" : \"" + std::string(slot.filename) + "\",\n";
            contents += "      \"idiom\" : \"" + std::string(slot.idiom) + "\",\n";
            if (slot.platform) contents += "      \"platform\" : \"" + std::string(slot.platform) + "\",\n";
            if (slot.scale) contents += "      \"scale\" : \"" + std::string(slot.scale) + "\",\n";
            contents += "      \"size\" : \"" + std::string(slot.sizeText) + "\"\n";
            contents += "    }";
        }
        contents += "\n  ],\n";
        contents += "  \"info\" : {\n";
        contents += "    \"author\" : \"xcode\",\n";
        contents += "    \"version\" : 1\n";
        contents += "  }\n";
        contents += "}\n";
        FileUtils::writeIfChanged(appIconSetDir / "Contents.json", contents);
    }

    return true;
}

bool editor::Exporter::addXcodeProjectSources(std::string& xcodeProject) {
    const fs::path projectRoot = getExportProjectRoot();
    // Two paths can name one file on a case-insensitive file system. Only files of
    // the same size can be the same one, so just those are compared.
    std::map<uintmax_t, std::vector<fs::path>> filesBySize;
    std::vector<std::string> paths;
    for (const fs::path& path : cppExportedPaths) {
        // Headers stay out: Xcode maps every header of a project by name for all targets,
        // so a project Log.h would shadow the engine's in the engine's own build
        if (!isCppSourceFile(path) || isCppHeaderFile(path)) continue;
        const fs::path file = projectRoot / path;
        std::error_code ec;
        std::vector<fs::path>& sameSize = filesBySize[fs::file_size(file, ec)];
        const bool listed = std::any_of(sameSize.begin(), sameSize.end(),
                                        [&](const fs::path& other) { return fs::equivalent(other, file, ec); });
        if (listed) continue;
        sameSize.push_back(file);
        paths.push_back(FileUtils::pathToGenericUtf8(path));
    }
    std::sort(paths.begin(), paths.end());

    struct AppTarget {
        std::string name;
        std::string sourcesPhaseId;
        std::vector<std::string> configurationIds;
        std::vector<std::string> sources;
    };
    std::vector<AppTarget> targets = {{"Doriax iOS"}, {"Doriax macOS"}};
    for (AppTarget& target : targets) {
        if (!findXcodeTarget(xcodeProject, target.name, target.sourcesPhaseId, target.configurationIds)) {
            setError("Apple export template has no \"" + target.name + "\" target");
            return false;
        }
    }

    // Ids come from the paths, so re-exports match
    PbxObjectIds objectIds(xcodeProject);
    auto addObject = [&](const std::string& key, std::string& objects, auto&& define) {
        return objectIds.add(key, objects, define);
    };

    auto baseName = [](const std::string& path) { return path.substr(path.rfind('/') + 1); };
    auto parentDir = [](const std::string& path) {
        const size_t slash = path.rfind('/');
        return slash == std::string::npos ? std::string() : path.substr(0, slash);
    };

    // A group per folder, "" being the template's project group
    struct Folder {
        std::set<std::string> folders;
        std::vector<std::string> files;
    };
    std::map<std::string, Folder> folders;
    std::string fileReferences, buildFiles, groups;
    for (const std::string& path : paths) {
        const std::string name = baseName(path);
        const char* type = FileUtils::pathFromUtf8(name).extension() == ".c" ? "sourcecode.c.c" : "sourcecode.cpp.cpp";
        const std::string fileId = addObject("file:" + path, fileReferences, [&](const std::string& id) {
            return "\t\t" + id + " /* " + name + " */ = {isa = PBXFileReference; fileEncoding = 4; lastKnownFileType = "
                + type + "; path = " + pbxString(name) + "; sourceTree = \"<group>\"; };\n";
        });
        for (AppTarget& target : targets) {
            const std::string buildFileId = addObject("build:" + target.name + ":" + path, buildFiles, [&](const std::string& id) {
                return "\t\t" + id + " /* " + name + " in Sources */ = {isa = PBXBuildFile; fileRef = " + fileId
                    + " /* " + name + " */; };\n";
            });
            target.sources.push_back(buildFileId + " /* " + name + " in Sources */");
        }
        folders[parentDir(path)].files.push_back(fileId + " /* " + name + " */");
        for (std::string dir = parentDir(path); !dir.empty(); dir = parentDir(dir)) {
            folders[parentDir(dir)].folders.insert(dir);
        }
    }

    std::map<std::string, std::string> groupIds;
    auto children = [&](const Folder& folder) {
        std::vector<std::string> entries;
        for (const std::string& dir : folder.folders) entries.push_back(groupIds[dir] + " /* " + baseName(dir) + " */");
        entries.insert(entries.end(), folder.files.begin(), folder.files.end());
        return entries;
    };
    // In reverse, subfolders come before their folder and "" comes last
    for (auto it = folders.rbegin(); it != folders.rend() && !it->first.empty(); ++it) {
        const std::string name = baseName(it->first);
        const std::vector<std::string> entries = children(it->second);
        groupIds[it->first] = addObject("group:" + it->first, groups, [&](const std::string& id) {
            std::string group = "\t\t" + id + " /* " + name + " */ = {\n\t\t\tisa = PBXGroup;\n\t\t\tchildren = (\n";
            for (const std::string& entry : entries) group += "\t\t\t\t" + entry + ",\n";
            return group + "\t\t\t);\n\t\t\tpath = " + pbxString(name) + ";\n\t\t\tsourceTree = \"<group>\";\n\t\t};\n";
        });
    }

    auto insertObjects = [&](const std::string& section, const std::string& objects) {
        const size_t sectionEnd = xcodeProject.find("/* End " + section + " section */");
        if (sectionEnd == std::string::npos) {
            setError("Apple export template has no " + section + " section");
            return false;
        }
        xcodeProject.insert(sectionEnd, objects);
        return true;
    };
    if (!insertObjects("PBXBuildFile", buildFiles) || !insertObjects("PBXFileReference", fileReferences)
        || !insertObjects("PBXGroup", groups)) {
        return false;
    }
    const PbxRange projectGroup = findPbxObjectContaining(xcodeProject, "PBXGroup", "\n\t\t\tpath = ../../project;\n");
    if (!addPbxListEntries(xcodeProject, projectGroup, "children", children(folders[""]))) {
        setError("Apple export template has no project group");
        return false;
    }

    // The include directories CMake gives the game target
    std::vector<std::string> includeDirs = {"project", "project/scripts"};
    for (const std::string& root : getExportedScriptRoots()) includeDirs.push_back("project/" + root);
    std::vector<std::string> searchPaths;
    for (const std::string& dir : includeDirs) {
        searchPaths.push_back(xcodeSettingPath(dir));
    }
    for (const AppTarget& target : targets) {
        if (!addPbxListEntries(xcodeProject, findPbxObject(xcodeProject, target.sourcesPhaseId), "files", target.sources)) {
            setError("Apple export template has no Sources phase in \"" + target.name + "\"");
            return false;
        }
        for (const std::string& configurationId : target.configurationIds) {
            if (!addPbxListEntries(xcodeProject, findPbxBuildSettings(xcodeProject, configurationId), "HEADER_SEARCH_PATHS", searchPaths)) {
                setError("Apple export template has no HEADER_SEARCH_PATHS in \"" + target.name + "\"");
                return false;
            }
        }
    }
    return true;
}

void editor::Exporter::writePlistPlugins(std::string& plist, bool ios) const {
    std::string classes;
    std::map<std::string, std::string> setBy;
    for (const NativePluginInfo& plugin : plugins) {
        const PluginApplePart& part = ios ? plugin.ios : plugin.macos;
        if (!part.present) continue;
        if (!part.className.empty()) {
            classes += "\t\t<key>" + escapeXmlAttribute(plugin.name) + "</key>\n";
            classes += "\t\t<string>" + escapeXmlAttribute(part.className) + "</string>\n";
        }
        for (const auto& [key, value] : part.plist) {
            // lists add to the app's and other plugins', like URL schemes
            if (value.type == PluginPlistValue::Type::Array && appendPlistArray(plist, key, value)) continue;
            auto [it, inserted] = setBy.emplace(key, plugin.name);
            if (!inserted) {
                Out::warning("The %s and %s plugins both set %s in the %s Info.plist; it gets the value of %s",
                    it->second.c_str(), plugin.name.c_str(), key.c_str(), ios ? "iOS" : "macOS", plugin.name.c_str());
                it->second = plugin.name;
            }
            setPlistValue(plist, key, plistValueXml(value, "\t"));
        }
    }
    if (classes.empty()) {
        removePlistKey(plist, "DoriaxPlugins");
    } else {
        setPlistValue(plist, "DoriaxPlugins", "\t<dict>\n" + classes + "\t</dict>\n");
    }
}

bool editor::Exporter::addXcodePluginSettings(std::string& xcodeProject) {
    enum class Role { Source, Framework, Library, Resource };
    struct File {
        std::string path; // relative to the project folder of the export
        Role role = Role::Source;
        bool embed = false;
    };
    struct Target {
        std::string name;
        std::string platform;
        bool ios = false;
        std::vector<File> files;
        std::vector<std::string> systemFrameworks;
        std::vector<PluginSwiftPackage> packages;
        std::vector<std::string> packagePlugins; // who asked for each
        std::set<std::string> frameworkSearchPaths;
        std::set<std::string> librarySearchPaths;
        bool apple = false; // code of an ios or macos part, which sees DoriaxPlugin.h
        bool cpp = false;
        bool swift = false;

        std::string targetId;
        std::string sourcesPhaseId;
        std::string frameworksPhaseId;
        std::string resourcesPhaseId;
        std::vector<std::string> configurationIds;
        std::vector<std::string> sources, frameworks, resources, embedded, productDependencies;
    };
    std::vector<Target> targets(2);
    targets[0].name = "Doriax iOS";
    targets[0].platform = "ios";
    targets[0].ios = true;
    targets[1].name = "Doriax macOS";
    targets[1].platform = "macos";

    auto parentDir = [](const std::string& path) {
        const size_t slash = path.rfind('/');
        return slash == std::string::npos ? std::string() : path.substr(0, slash);
    };
    auto baseName = [](const std::string& path) { return path.substr(path.rfind('/') + 1); };
    auto lower = [](std::string text) {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
        return text;
    };

    for (Target& target : targets) {
        for (const NativePluginInfo& plugin : plugins) {
            if (plugin.buildsCppFor(target.platform)) {
                const std::string base = getPluginExportPath(plugin, NativePlugins::cppDirName);
                for (const fs::path& file : NativePlugins::listFiles(plugin.getCppDir(), {".cpp", ".cc", ".cxx", ".c", ".m", ".mm"})) {
                    target.files.push_back({base + "/" + FileUtils::pathToGenericUtf8(file), Role::Source});
                }
                target.cpp = true;
            }

            const PluginApplePart& part = target.ios ? plugin.ios : plugin.macos;
            if (!part.present) continue;
            target.apple = true;
            for (const std::string& framework : part.frameworks) {
                if (std::find(target.systemFrameworks.begin(), target.systemFrameworks.end(), framework) == target.systemFrameworks.end()) {
                    target.systemFrameworks.push_back(framework);
                }
            }
            target.packages.insert(target.packages.end(), part.packages.begin(), part.packages.end());
            target.packagePlugins.insert(target.packagePlugins.end(), part.packages.size(), plugin.name);

            const fs::path partDir = target.ios ? plugin.getIOSDir() : plugin.getMacOSDir();
            const std::string base = getPluginExportPath(plugin, target.ios ? NativePlugins::iosDirName : NativePlugins::macosDirName);
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(partDir, fs::directory_options::skip_permission_denied, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                const fs::path relative = it->path().lexically_relative(partDir);
                const std::string relativeText = FileUtils::pathToGenericUtf8(relative);
                const std::string name = FileUtils::pathToUtf8(it->path().filename());
                std::error_code typeEc;
                const bool directory = it->is_directory(typeEc);
                if (name.empty() || name[0] == '.') {
                    if (directory) it.disable_recursion_pending();
                    continue;
                }
                const std::string path = base + "/" + relativeText;
                const std::string extension = lower(FileUtils::pathToUtf8(it->path().extension()));

                // What is directly in Resources goes into the app as it is
                if (*relative.begin() == "Resources") {
                    if (std::distance(relative.begin(), relative.end()) == 2) {
                        target.files.push_back({path, Role::Resource});
                        if (directory) it.disable_recursion_pending();
                    }
                    continue;
                }
                if (directory) {
                    if (extension == ".framework" || extension == ".xcframework") {
                        const bool embed = std::find(part.embed.begin(), part.embed.end(), relativeText) != part.embed.end();
                        target.files.push_back({path, Role::Framework, embed});
                        if (extension == ".framework") target.frameworkSearchPaths.insert(parentDir(path));
                        it.disable_recursion_pending();
                    } else if (extension == ".bundle" || extension == ".xcassets") {
                        target.files.push_back({path, Role::Resource});
                        it.disable_recursion_pending();
                    }
                    continue;
                }
                if (extension == ".m" || extension == ".mm" || extension == ".swift" || extension == ".c"
                        || extension == ".cpp" || extension == ".cc" || extension == ".cxx") {
                    target.files.push_back({path, Role::Source});
                    if (extension == ".swift") target.swift = true;
                } else if (extension == ".a") {
                    target.files.push_back({path, Role::Library});
                    target.librarySearchPaths.insert(parentDir(path));
                }
            }
        }
    }

    const bool changes = std::any_of(targets.begin(), targets.end(), [](const Target& target) {
        return target.apple || target.cpp;
    });
    if (!changes) return true;

    for (const NativePluginInfo& plugin : plugins) {
        std::error_code ec;
        if ((plugin.buildsCppFor("ios") || plugin.buildsCppFor("macos"))
                && fs::is_regular_file(plugin.getCppDir() / NativePlugins::cppBuildFileName, ec)) {
            Out::warning("%s of the %s plugin applies to CMake builds only; the Xcode workspace ignores it",
                NativePlugins::cppBuildFileName, plugin.name.c_str());
        }
    }

    for (Target& target : targets) {
        if (!findXcodeTarget(xcodeProject, target.name, target.sourcesPhaseId, target.configurationIds)) {
            setError("Apple export template has no \"" + target.name + "\" target");
            return false;
        }
        const PbxRange targetRange = findPbxObjectContaining(xcodeProject, "PBXNativeTarget", "\n\t\t\tname = " + pbxString(target.name) + ";\n");
        target.targetId = xcodeProject.substr(targetRange.start + 2, 24);
        target.frameworksPhaseId = findXcodeTargetPhase(xcodeProject, targetRange, "PBXFrameworksBuildPhase");
        target.resourcesPhaseId = findXcodeTargetPhase(xcodeProject, targetRange, "PBXResourcesBuildPhase");
        if (target.frameworksPhaseId.empty() || target.resourcesPhaseId.empty()) {
            setError("Apple export template has no Frameworks or Resources phase in \"" + target.name + "\"");
            return false;
        }
    }

    PbxObjectIds ids(xcodeProject);
    std::string fileReferences, buildFiles, groups, copyPhases, packageReferences, productDependencies;

    // A reference per file, in groups that mirror its folders below project/
    struct Folder {
        std::set<std::string> folders;
        std::vector<std::string> files;
    };
    std::map<std::string, Folder> folders;
    std::map<std::string, std::string> fileIds;
    for (const Target& target : targets) {
        for (const File& file : target.files) {
            if (fileIds.count(file.path)) continue;
            const std::string name = baseName(file.path);
            std::error_code ec;
            const bool directory = fs::is_directory(getExportProjectRoot() / FileUtils::pathFromUtf8(file.path), ec);
            const std::string type = xcodeFileType(FileUtils::pathFromUtf8(name), directory);
            const std::string encoding = (file.role == Role::Source) ? "fileEncoding = 4; " : "";
            const std::string fileId = ids.add("plugin-file:" + file.path, fileReferences, [&](const std::string& id) {
                return "\t\t" + id + " /* " + name + " */ = {isa = PBXFileReference; " + encoding + "lastKnownFileType = "
                    + type + "; path = " + pbxString(name) + "; sourceTree = \"<group>\"; };\n";
            });
            fileIds[file.path] = fileId;
            folders[parentDir(file.path)].files.push_back(fileId + " /* " + name + " */");
            for (std::string dir = parentDir(file.path); !dir.empty(); dir = parentDir(dir)) {
                folders[parentDir(dir)].folders.insert(dir);
            }
        }
    }
    std::map<std::string, std::string> groupIds;
    auto children = [&](const Folder& folder) {
        std::vector<std::string> entries;
        for (const std::string& dir : folder.folders) entries.push_back(groupIds[dir] + " /* " + baseName(dir) + " */");
        entries.insert(entries.end(), folder.files.begin(), folder.files.end());
        return entries;
    };
    // In reverse, subfolders come before their folder and "" comes last
    for (auto it = folders.rbegin(); it != folders.rend() && !it->first.empty(); ++it) {
        const std::string name = baseName(it->first);
        const std::vector<std::string> entries = children(it->second);
        groupIds[it->first] = ids.add("plugin-group:" + it->first, groups, [&](const std::string& id) {
            std::string group = "\t\t" + id + " /* " + name + " */ = {\n\t\t\tisa = PBXGroup;\n\t\t\tchildren = (\n";
            for (const std::string& entry : entries) group += "\t\t\t\t" + entry + ",\n";
            return group + "\t\t\t);\n\t\t\tpath = " + pbxString(name) + ";\n\t\t\tsourceTree = \"<group>\";\n\t\t};\n";
        });
    }

    // One package per repository, at the highest version asked
    auto versionParts = [](const std::string& version) {
        std::vector<int> parts;
        std::stringstream stream(version);
        std::string part;
        while (std::getline(stream, part, '.')) parts.push_back(std::atoi(part.c_str()));
        parts.resize(3, 0);
        return parts;
    };
    // Xcode takes a repository once, whatever its URL ends with
    auto packageKey = [&](std::string url) {
        while (!url.empty() && url.back() == '/') url.pop_back();
        if (url.size() > 4 && lower(url.substr(url.size() - 4)) == ".git") url.resize(url.size() - 4);
        return lower(url);
    };
    std::map<std::string, PluginSwiftPackage> packagesByUrl;
    std::map<std::string, std::string> packageOwners;
    for (const Target& target : targets) {
        for (size_t i = 0; i < target.packages.size(); i++) {
            const PluginSwiftPackage& package = target.packages[i];
            const std::string& plugin = target.packagePlugins[i];
            const std::string key = packageKey(package.url);
            auto [it, inserted] = packagesByUrl.emplace(key, package);
            if (inserted) {
                packageOwners[key] = plugin;
                continue;
            }
            const std::vector<int> asked = versionParts(package.version), kept = versionParts(it->second.version);
            // each takes versions up to its next major one
            if (asked[0] != kept[0]) {
                const std::string& owner = packageOwners[key];
                setError((owner == plugin ? "The " + plugin + " plugin asks" : "The " + owner + " and " + plugin + " plugins ask")
                    + " for versions of " + package.url + " that no release meets: " + it->second.version + " and " + package.version
                    + ", each up to its next major version");
                return false;
            }
            if (asked > kept) {
                it->second.version = package.version;
                packageOwners[key] = plugin;
            }
        }
    }
    std::map<std::string, std::string> packageIds;
    for (const auto& [key, package] : packagesByUrl) {
        const std::string& url = package.url;
        std::string name = key.substr(key.find_last_of('/') + 1);
        const std::vector<int> version = versionParts(package.version);
        const std::string minimum = std::to_string(version[0]) + "." + std::to_string(version[1]) + "." + std::to_string(version[2]);
        packageIds[key] = ids.add("plugin-package:" + key, packageReferences, [&](const std::string& id) {
            return "\t\t" + id + " /* XCRemoteSwiftPackageReference \"" + name + "\" */ = {\n"
                "\t\t\tisa = XCRemoteSwiftPackageReference;\n"
                "\t\t\trepositoryURL = " + pbxString(url) + ";\n"
                "\t\t\trequirement = {\n"
                "\t\t\t\tkind = upToNextMajorVersion;\n"
                "\t\t\t\tminimumVersion = " + minimum + ";\n"
                "\t\t\t};\n"
                "\t\t};\n";
        }) + " /* XCRemoteSwiftPackageReference \"" + name + "\" */";
    }

    std::vector<std::string> newSystemFrameworks;
    std::map<std::string, std::string> systemFrameworkIds;
    for (Target& target : targets) {
        for (const File& file : target.files) {
            const std::string name = baseName(file.path);
            const char* phase = (file.role == Role::Source) ? "Sources" : (file.role == Role::Resource) ? "Resources" : "Frameworks";
            const std::string fileId = fileIds[file.path];
            const std::string buildId = ids.add("plugin-build:" + target.name + ":" + file.path, buildFiles, [&](const std::string& id) {
                return "\t\t" + id + " /* " + name + " in " + phase + " */ = {isa = PBXBuildFile; fileRef = " + fileId
                    + " /* " + name + " */; };\n";
            });
            const std::string entry = buildId + " /* " + name + " in " + phase + " */";
            if (file.role == Role::Source) target.sources.push_back(entry);
            else if (file.role == Role::Resource) target.resources.push_back(entry);
            else target.frameworks.push_back(entry);
            if (file.embed) {
                const std::string embedId = ids.add("plugin-embed:" + target.name + ":" + file.path, buildFiles, [&](const std::string& id) {
                    return "\t\t" + id + " /* " + name + " in Embed Frameworks */ = {isa = PBXBuildFile; fileRef = " + fileId
                        + " /* " + name + " */; settings = {ATTRIBUTES = (CodeSignOnCopy, RemoveHeadersOnCopy, ); }; };\n";
                });
                target.embedded.push_back(embedId + " /* " + name + " in Embed Frameworks */");
            }
        }

        // The template's reference to a system framework, or a new one
        for (const std::string& framework : target.systemFrameworks) {
            const std::string fileName = framework + ".framework";
            const PbxRange frameworksPhase = findPbxObject(xcodeProject, target.frameworksPhaseId);
            if (xcodeProject.find("/* " + fileName + " in Frameworks */", frameworksPhase.start) < frameworksPhase.end) continue;
            std::string& fileId = systemFrameworkIds[framework];
            const size_t existing = xcodeProject.find("path = System/Library/Frameworks/" + fileName + "; sourceTree = SDKROOT; };");
            if (!fileId.empty()) {
                // made for the other target
            } else if (existing != std::string::npos) {
                const size_t lineStart = xcodeProject.rfind('\n', existing) + 1;
                fileId = xcodeProject.substr(lineStart + 2, 24);
            } else {
                fileId = ids.add("plugin-system-framework:" + framework, fileReferences, [&](const std::string& id) {
                    return "\t\t" + id + " /* " + fileName + " */ = {isa = PBXFileReference; lastKnownFileType = wrapper.framework; name = "
                        + pbxString(fileName) + "; path = " + pbxString("System/Library/Frameworks/" + fileName) + "; sourceTree = SDKROOT; };\n";
                });
                newSystemFrameworks.push_back(fileId + " /* " + fileName + " */");
            }
            const std::string buildId = ids.add("plugin-build:" + target.name + ":system:" + framework, buildFiles, [&](const std::string& id) {
                return "\t\t" + id + " /* " + fileName + " in Frameworks */ = {isa = PBXBuildFile; fileRef = " + fileId
                    + " /* " + fileName + " */; };\n";
            });
            target.frameworks.push_back(buildId + " /* " + fileName + " in Frameworks */");
        }

        std::set<std::string> addedProducts;
        for (const PluginSwiftPackage& package : target.packages) {
            const std::string key = packageKey(package.url);
            const std::string packageEntry = packageIds[key];
            for (const std::string& product : package.products) {
                if (!addedProducts.insert(key + "\n" + product).second) continue;
                const std::string dependencyId = ids.add("plugin-product:" + target.name + ":" + key + ":" + product, productDependencies,
                    [&](const std::string& id) {
                        return "\t\t" + id + " /* " + product + " */ = {\n"
                            "\t\t\tisa = XCSwiftPackageProductDependency;\n"
                            "\t\t\tpackage = " + packageEntry + ";\n"
                            "\t\t\tproductName = " + pbxString(product) + ";\n"
                            "\t\t};\n";
                    });
                const std::string dependency = dependencyId + " /* " + product + " */";
                target.productDependencies.push_back(dependency);
                const std::string buildId = ids.add("plugin-build:" + target.name + ":product:" + key + ":" + product, buildFiles,
                    [&](const std::string& id) {
                        return "\t\t" + id + " /* " + product + " in Frameworks */ = {isa = PBXBuildFile; productRef = " + dependency + "; };\n";
                    });
                target.frameworks.push_back(buildId + " /* " + product + " in Frameworks */");
            }
        }
    }

    std::map<std::string, std::string> embedPhaseIds;
    std::set<std::string> newEmbedPhases;
    for (const Target& target : targets) {
        if (target.embedded.empty()) continue;
        const PbxRange targetRange = findPbxObject(xcodeProject, target.targetId);
        std::string phaseId = findXcodeTargetPhase(xcodeProject, targetRange, "PBXCopyFilesBuildPhase", "\t\t\tdstSubfolderSpec = 10;\n");
        if (phaseId.empty()) {
            phaseId = ids.add("plugin-embed-phase:" + target.name, copyPhases, [&](const std::string& id) {
                return "\t\t" + id + " /* Embed Frameworks */ = {\n"
                    "\t\t\tisa = PBXCopyFilesBuildPhase;\n"
                    "\t\t\tbuildActionMask = 2147483647;\n"
                    "\t\t\tdstPath = \"\";\n"
                    "\t\t\tdstSubfolderSpec = 10;\n"
                    "\t\t\tfiles = (\n"
                    "\t\t\t);\n"
                    "\t\t\tname = \"Embed Frameworks\";\n"
                    "\t\t\trunOnlyForDeploymentPostprocessing = 0;\n"
                    "\t\t};\n";
            });
            newEmbedPhases.insert(phaseId);
        }
        embedPhaseIds[target.name] = phaseId;
    }

    if (!packageReferences.empty()) {
        ensurePbxSection(xcodeProject, "XCRemoteSwiftPackageReference", "XCConfigurationList");
        ensurePbxSection(xcodeProject, "XCSwiftPackageProductDependency", "XCRemoteSwiftPackageReference");
    }
    auto insertObjects = [&](const std::string& section, const std::string& objects) {
        if (objects.empty()) return true;
        const size_t sectionEnd = xcodeProject.find("/* End " + section + " section */");
        if (sectionEnd == std::string::npos) {
            setError("Apple export template has no " + section + " section");
            return false;
        }
        xcodeProject.insert(sectionEnd, objects);
        return true;
    };
    if (!insertObjects("PBXBuildFile", buildFiles) || !insertObjects("PBXFileReference", fileReferences)
            || !insertObjects("PBXGroup", groups) || !insertObjects("PBXCopyFilesBuildPhase", copyPhases)
            || !insertObjects("XCRemoteSwiftPackageReference", packageReferences)
            || !insertObjects("XCSwiftPackageProductDependency", productDependencies)) {
        return false;
    }

    if (!folders[""].folders.empty() || !folders[""].files.empty()) {
        const PbxRange projectGroup = findPbxObjectContaining(xcodeProject, "PBXGroup", "\n\t\t\tpath = ../../project;\n");
        if (!addPbxListEntries(xcodeProject, projectGroup, "children", children(folders[""]))) {
            setError("Apple export template has no project group");
            return false;
        }
    }
    if (!newSystemFrameworks.empty()) {
        PbxRange frameworksGroup = findPbxObjectContaining(xcodeProject, "PBXGroup", "\n\t\t\tname = Frameworks;\n");
        if (!frameworksGroup.found()) frameworksGroup = findPbxObjectContaining(xcodeProject, "PBXGroup", "\n\t\t\tpath = ../../project;\n");
        addPbxListEntries(xcodeProject, frameworksGroup, "children", newSystemFrameworks);
    }
    if (!packageIds.empty()) {
        const std::string projectId = pbxValueId(xcodeProject, {0, xcodeProject.size()}, "rootObject");
        std::vector<std::string> entries;
        for (const auto& entry : packageIds) entries.push_back(entry.second);
        addPbxListEntries(xcodeProject, ensurePbxList(xcodeProject, projectId, "packageReferences", "productRefGroup"), "packageReferences", entries);
    }

    for (const Target& target : targets) {
        auto addToPhase = [&](const std::string& phaseId, const std::vector<std::string>& entries) {
            return entries.empty() || addPbxListEntries(xcodeProject, findPbxObject(xcodeProject, phaseId), "files", entries);
        };
        if (!addToPhase(target.sourcesPhaseId, target.sources) || !addToPhase(target.frameworksPhaseId, target.frameworks)
                || !addToPhase(target.resourcesPhaseId, target.resources)) {
            setError("Apple export template has a build phase without files in \"" + target.name + "\"");
            return false;
        }
        if (!target.embedded.empty()) {
            const std::string phaseId = embedPhaseIds[target.name];
            if (newEmbedPhases.count(phaseId)) {
                addPbxListEntries(xcodeProject, findPbxObject(xcodeProject, target.targetId), "buildPhases", {phaseId + " /* Embed Frameworks */"});
            }
            addToPhase(phaseId, target.embedded);
        }
        if (!target.productDependencies.empty()) {
            addPbxListEntries(xcodeProject, ensurePbxList(xcodeProject, target.targetId, "packageProductDependencies", "productName"),
                "packageProductDependencies", target.productDependencies);
        }

        std::vector<std::string> headerPaths;
        if (target.apple) headerPaths.push_back(xcodeSettingPath("platform/apple/plugin"));
        if (target.cpp) headerPaths.push_back(xcodeSettingPath("project/plugins"));
        std::vector<std::string> frameworkPaths, libraryPaths;
        for (const std::string& dir : target.frameworkSearchPaths) frameworkPaths.push_back(xcodeSettingPath("project/" + dir));
        for (const std::string& dir : target.librarySearchPaths) libraryPaths.push_back(xcodeSettingPath("project/" + dir));
        // static libraries' classes link whole only with -ObjC
        const bool libraries = !target.packages.empty() || std::any_of(target.files.begin(), target.files.end(), [](const File& file) {
            return file.role == Role::Library || file.role == Role::Framework;
        });
        for (const std::string& configurationId : target.configurationIds) {
            addXcodeSettingList(xcodeProject, configurationId, "HEADER_SEARCH_PATHS", headerPaths);
            addXcodeSettingList(xcodeProject, configurationId, "FRAMEWORK_SEARCH_PATHS", frameworkPaths);
            addXcodeSettingList(xcodeProject, configurationId, "LIBRARY_SEARCH_PATHS", libraryPaths);
            if (libraries) addXcodeSettingList(xcodeProject, configurationId, "OTHER_LDFLAGS", {pbxString("-ObjC")});
            if (target.swift) {
                // the plugins' header also brings what the app's own Swift needed
                setXcodeSetting(xcodeProject, configurationId, "SWIFT_OBJC_BRIDGING_HEADER",
                    xcodeSettingPath("project/plugins/Plugins-Bridging-Header.h"));
                if (!hasXcodeSetting(xcodeProject, configurationId, "SWIFT_VERSION")) {
                    setXcodeSetting(xcodeProject, configurationId, "SWIFT_VERSION", "5.0");
                }
            }
        }
    }
    return true;
}

bool editor::Exporter::writeXcodeBuildSettings(std::string& xcodeProject) {
    // Like CMake, the engine library and the apps use the project's C++ standard
    const std::string standardKey = "\t\t\t\tCLANG_CXX_LANGUAGE_STANDARD = ";
    const std::string standard = "\"c++" + std::to_string(project->getCxxStandard()) + "\"";
    for (const std::string name : {"doriax-ios", "doriax-macos", "Doriax iOS", "Doriax macOS"}) {
        std::string sourcesPhaseId;
        std::vector<std::string> configurationIds;
        if (!findXcodeTarget(xcodeProject, name, sourcesPhaseId, configurationIds)) {
            setError("Apple export template has no \"" + name + "\" target");
            return false;
        }
        for (const std::string& configurationId : configurationIds) {
            const PbxRange settings = findPbxBuildSettings(xcodeProject, configurationId);
            const size_t key = xcodeProject.find(standardKey, settings.start);
            if (key >= settings.end) {
                setError("Apple export template has no C++ standard in \"" + name + "\"");
                return false;
            }
            const size_t value = key + standardKey.size();
            xcodeProject.replace(value, xcodeProject.find(';', value) - value, standard);
        }
    }

    // Like add_definitions() in CMake: the capacities size engine structs, so every target gets them
    const PbxRange projectObject = findPbxObject(xcodeProject, pbxValueId(xcodeProject, {0, xcodeProject.size()}, "rootObject"));
    const PbxRange configurationList = findPbxObject(xcodeProject, pbxValueId(xcodeProject, projectObject, "buildConfigurationList"));
    const std::vector<std::string> configurationIds = pbxListIds(xcodeProject, configurationList, "buildConfigurations");
    if (configurationIds.empty()) {
        setError("Apple export template has no project build configurations");
        return false;
    }
    std::vector<std::string> definitions;
    if (!project->getLoadingSettings().splash.enabled) {
        definitions.push_back("DORIAX_NO_SPLASH");
    }
    for (const auto& [macro, value] : getSceneMaxValues()) {
        definitions.push_back(pbxString(macro + "=" + std::to_string(value)));
    }
    for (const std::string& configurationId : configurationIds) {
        if (!addPbxListEntries(xcodeProject, findPbxBuildSettings(xcodeProject, configurationId), "GCC_PREPROCESSOR_DEFINITIONS", definitions)) {
            setError("Apple export template has no project GCC_PREPROCESSOR_DEFINITIONS");
            return false;
        }
    }

    std::error_code ec;
    if (fs::exists(getExportProjectRoot() / "ProjectBuild.cmake", ec)) {
        Out::warning("ProjectBuild.cmake applies to CMake builds only; the Xcode workspace ignores it");
    }
    return true;
}

bool editor::Exporter::writeWindowsResourceFile(bool includeIcon) {
    const WindowsProjectSettings& windows = project->getWindowsProjectSettings();
    const std::string productName = project->getApplicationName(windows.productName);
    const std::string companyName = windows.companyName;
    const std::string fileVersionText = project->getApplicationFileVersion(windows.fileVersion);
    const std::string productVersionText = project->getApplicationFileVersion(windows.productVersion);
    const std::array<int, 4> fileVersion = parseWindowsVersion(fileVersionText);
    const std::array<int, 4> productVersion = parseWindowsVersion(productVersionText);

    const fs::path projectRoot = getExportProjectRoot();
    std::error_code ec;
    fs::create_directories(projectRoot, ec);
    if (ec) {
        setError("Failed to create Windows resource directory: " + ec.message());
        return false;
    }

    std::ofstream f(projectRoot / "app_icon.rc", std::ios::binary);
    if (!f) {
        setError("Failed to write app_icon.rc");
        return false;
    }

    if (includeIcon) {
        f << "1 ICON \"app_icon.ico\"\n\n";
    }

    f << "#include <windows.h>\n\n";
    f << "1 VERSIONINFO\n";
    f << "FILEVERSION " << fileVersion[0] << "," << fileVersion[1] << "," << fileVersion[2] << "," << fileVersion[3] << "\n";
    f << "PRODUCTVERSION " << productVersion[0] << "," << productVersion[1] << "," << productVersion[2] << "," << productVersion[3] << "\n";
    f << "FILEFLAGSMASK 0x3fL\n";
    f << "FILEFLAGS 0x0L\n";
    f << "FILEOS 0x40004L\n";
    f << "FILETYPE 0x1L\n";
    f << "FILESUBTYPE 0x0L\n";
    f << "BEGIN\n";
    f << "    BLOCK \"StringFileInfo\"\n";
    f << "    BEGIN\n";
    f << "        BLOCK \"040904b0\"\n";
    f << "        BEGIN\n";
    if (!companyName.empty()) {
        f << "            VALUE \"CompanyName\", \"" << escapeWindowsRcString(companyName) << "\\0\"\n";
    }
    f << "            VALUE \"FileDescription\", \"" << escapeWindowsRcString(productName) << "\\0\"\n";
    f << "            VALUE \"FileVersion\", \"" << escapeWindowsRcString(fileVersionText) << "\\0\"\n";
    f << "            VALUE \"InternalName\", \"" << escapeWindowsRcString(getAppName()) << "\\0\"\n";
    f << "            VALUE \"OriginalFilename\", \"" << escapeWindowsRcString(getAppName()) << ".exe\\0\"\n";
    f << "            VALUE \"ProductName\", \"" << escapeWindowsRcString(productName) << "\\0\"\n";
    f << "            VALUE \"ProductVersion\", \"" << escapeWindowsRcString(productVersionText) << "\\0\"\n";
    f << "        END\n";
    f << "    END\n";
    f << "    BLOCK \"VarFileInfo\"\n";
    f << "    BEGIN\n";
    f << "        VALUE \"Translation\", 0x409, 1200\n";
    f << "    END\n";
    f << "END\n";

    return true;
}

bool editor::Exporter::writeAppIcon() {
    fs::path iconPath = project->getWindowIcon();
    if (iconPath.is_relative()) {
        iconPath = project->getProjectPath() / iconPath;
    }

    int srcWidth = 0, srcHeight = 0;
    const ImageFile::Pixels srcPixels = ImageFile::load(iconPath, srcWidth, srcHeight);
    if (!srcPixels) {
        Out::warning("Project icon could not be loaded, exporting without icon: %s", iconPath.string().c_str());
        return false;
    }

    const int maxDimension = std::max(srcWidth, srcHeight);

    // RGBA at a given square size, resized from the source (stretch: icons are
    // expected to be square). Gamma-aware so downscaled icons keep their tone.
    auto makeSize = [&](int size) -> std::vector<unsigned char> {
        std::vector<unsigned char> pixels((size_t)size * size * 4);
        if (size == srcWidth && size == srcHeight) {
            memcpy(pixels.data(), srcPixels.get(), pixels.size());
        } else {
            stbir_resize_uint8_srgb(srcPixels.get(), srcWidth, srcHeight, 0,
                                    pixels.data(), size, size, 0, STBIR_RGBA);
        }
        return pixels;
    };

    // Skip sizes larger than the source (upscaling only blurs); keep at least one.
    auto filterSizes = [&](std::initializer_list<int> wanted) {
        std::vector<int> sizes;
        for (int size : wanted) {
            if (size <= maxDimension) sizes.push_back(size);
        }
        if (sizes.empty()) sizes.push_back(*wanted.begin());
        return sizes;
    };

    // --- app_icon.h: RGBA images the window backends set at startup ---
    const std::vector<int> runtimeSizes = filterSizes({16, 32, 64, 128});
    std::string header;
    header += "// Generated by the Doriax editor export from the project icon. Do not edit.\n";
    header += "#ifndef DORIAX_APP_ICON_H\n#define DORIAX_APP_ICON_H\n\n";
    header += "typedef struct DoriaxAppIconImage { int width; int height; const unsigned char* pixels; } DoriaxAppIconImage;\n\n";
    for (int size : runtimeSizes) {
        std::vector<unsigned char> pixels = makeSize(size);
        header += "static const unsigned char doriax_app_icon_" + std::to_string(size) + "[] = {";
        char buf[8];
        for (size_t i = 0; i < pixels.size(); i++) {
            if (i % 32 == 0) header += "\n";
            snprintf(buf, sizeof(buf), "%u,", pixels[i]);
            header += buf;
        }
        header += "\n};\n\n";
    }
    header += "static const DoriaxAppIconImage DORIAX_APP_ICON_IMAGES[] = {\n";
    for (int size : runtimeSizes) {
        std::string s = std::to_string(size);
        header += "    {" + s + ", " + s + ", doriax_app_icon_" + s + "},\n";
    }
    header += "};\n\n";
    header += "#define DORIAX_APP_ICON_COUNT " + std::to_string(runtimeSizes.size()) + "\n\n";
    header += "#endif // DORIAX_APP_ICON_H\n";

    // --- app_icon.ico: PNG-compressed entries, embedded into the Windows exe ---
    const std::vector<int> icoSizes = filterSizes({16, 32, 48, 256});
    std::string ico;
    std::vector<std::string> icoPngs;
    auto appendPng = [](void* context, void* data, int size) {
        ((std::string*)context)->append((const char*)data, (size_t)size);
    };
    for (int size : icoSizes) {
        std::vector<unsigned char> pixels = makeSize(size);
        std::string png;
        if (!stbi_write_png_to_func(appendPng, &png, size, size, 4, pixels.data(), size * 4)) {
            Out::warning("Failed to encode project icon at %dx%d, exporting without icon", size, size);
            return false;
        }
        icoPngs.push_back(std::move(png));
    }

    // --- app_icon.png: launcher-size PNG for the Linux .desktop entry ---
    std::string launcherPng;
    {
        const int launcherSize = std::min(maxDimension, 256);
        std::vector<unsigned char> pixels = makeSize(launcherSize);
        if (!stbi_write_png_to_func(appendPng, &launcherPng, launcherSize, launcherSize, 4, pixels.data(), launcherSize * 4)) {
            Out::warning("Failed to encode project icon at %dx%d, exporting without icon", launcherSize, launcherSize);
            return false;
        }
    }

    auto appendU16 = [&ico](uint16_t value) {
        ico += (char)(value & 0xFF);
        ico += (char)((value >> 8) & 0xFF);
    };
    auto appendU32 = [&ico](uint32_t value) {
        ico += (char)(value & 0xFF);
        ico += (char)((value >> 8) & 0xFF);
        ico += (char)((value >> 16) & 0xFF);
        ico += (char)((value >> 24) & 0xFF);
    };

    appendU16(0);                            // reserved
    appendU16(1);                            // type: icon
    appendU16((uint16_t)icoSizes.size());    // image count
    uint32_t dataOffset = 6 + 16 * (uint32_t)icoSizes.size();
    for (size_t i = 0; i < icoSizes.size(); i++) {
        int size = icoSizes[i];
        ico += (char)(size >= 256 ? 0 : size); // width (0 = 256)
        ico += (char)(size >= 256 ? 0 : size); // height
        ico += (char)0;                        // palette colors
        ico += (char)0;                        // reserved
        appendU16(1);                          // color planes
        appendU16(32);                         // bits per pixel
        appendU32((uint32_t)icoPngs[i].size());
        appendU32(dataOffset);
        dataOffset += (uint32_t)icoPngs[i].size();
    }
    for (const std::string& png : icoPngs) {
        ico += png;
    }

    const fs::path projectRoot = getExportProjectRoot();
    std::error_code ec;
    fs::create_directories(projectRoot, ec);

    {
        std::ofstream f(projectRoot / "app_icon.h", std::ios::binary);
        if (!f) {
            Out::warning("Failed to write app_icon.h, exporting without icon");
            return false;
        }
        f << header;
    }
    {
        std::ofstream f(projectRoot / "app_icon.ico", std::ios::binary);
        if (!f) {
            Out::warning("Failed to write app_icon.ico, exporting without icon");
            return false;
        }
        f.write(ico.data(), (std::streamsize)ico.size());
    }
    {
        std::ofstream f(projectRoot / "app_icon.png", std::ios::binary);
        if (!f) {
            Out::warning("Failed to write app_icon.png, exporting without icon");
            return false;
        }
        f.write(launcherPng.data(), (std::streamsize)launcherPng.size());
    }

    return true;
}

std::vector<ShaderKey> editor::Exporter::getPairedShaderKeys(ShaderKey key) {
    key = ShaderPool::normalizeKey(key);
    std::vector<ShaderKey> keys;
    const auto type = ShaderPool::getShaderTypeFromKey(key);
    if (type == ShaderType::MESH || type == ShaderType::VOLUME_MESH) {
        key &= ~(ShaderKey(1) << 28);
        const auto properties = ShaderPool::getPropertiesFromKey(key);
        // Clustered lighting only exists on the local-light path.
        if ((properties & (1u << 3)) && !(properties & (1ull << 33))) {
            keys.push_back(key | (ShaderKey(1) << 28));
        }
    }
    keys.push_back(key);
    return keys;
}

bool editor::Exporter::buildAndSaveShaders() {
    setProgress("Building shaders...", 0.6f);

    // The splash is a runtime overlay and has no authored scene to supply its
    // shader keys. Keep these even for a game with no other UI.
    if (project && project->getLoadingSettings().splash.enabled) {
        for (bool textured : {false, true}) {
            ShaderKey key = ShaderPool::getShaderKey(ShaderType::UI, RenderSystem::getUIShaderProperties(textured, false, false));
            config.selectedShaderKeys.insert(key);
            config.shaderExclusions.erase(key);
        }
    }

    if (config.selectedShaderKeys.empty()) {
        setError("No shaders selected");
        return false;
    }

    // Drop retired/reserved property bits so keys collected before a feature bit was
    // retired collapse onto their current equivalent (the std::set dedupes them),
    // instead of exporting stale duplicate variants with '?' in their names.
    {
        std::set<ShaderKey> normalizedKeys;
        for (const ShaderKey& key : config.selectedShaderKeys) {
            for (ShaderKey variant : getPairedShaderKeys(key)) {
                normalizedKeys.insert(variant);
            }
        }
        for (ShaderKey key : config.shaderExclusions) {
            for (ShaderKey variant : getPairedShaderKeys(key)) {
                normalizedKeys.erase(variant);
            }
        }
        config.selectedShaderKeys = std::move(normalizedKeys);
    }

    // Shader-only generation writes straight into the requested dir
    fs::path shadersDst = project ? config.targetDir / "shaders" : config.targetDir;

    std::error_code ec;
    fs::create_directories(shadersDst, ec);
    if (ec) {
        setError("Failed to create shaders directory: " + ec.message());
        return false;
    }

    shadersDst = fs::absolute(shadersDst, ec);
    if (ec) {
        setError("Failed to resolve shaders directory: " + ec.message());
        return false;
    }

    // Default to glsl410 if no backend was selected
    std::vector<ShaderBackend> backends(config.selectedBackends.begin(), config.selectedBackends.end());
    if (backends.empty()) {
        backends.push_back(ShaderBackend::GLCore);
    }

    int total = (int)config.selectedShaderKeys.size() * backends.size();
    int current = 0;
    bool hadFailure = false;
    std::map<std::string, std::vector<ShaderHeaderBuilder::HeaderShader>> headerShaders;

    for (const ShaderKey& shaderKey : config.selectedShaderKeys) {
        ShaderType type = ShaderPool::getShaderTypeFromKey(shaderKey);
        uint64_t props = ShaderPool::getPropertiesFromKey(shaderKey);
        uint16_t customId = ShaderPool::getCustomIdFromKey(shaderKey);
        std::string shaderStr = ShaderPool::getShaderStr(type, props, customId);

        for (ShaderBackend backend : backends) {
            if (isCancelled()) { setError("Export cancelled"); return false; }
            float shaderProgress = 0.6f + (0.3f * (float)current / (float)std::max(total, 1));
            std::string fmtStr = ShaderPool::getShaderLangStr(backend);
            setProgress("Building shader: " + shaderStr + " (" + fmtStr + ")", shaderProgress);

            try {
                // Synchronous build without cache
                ShaderData resultData = shaderBuilder.buildShaderForExport(shaderKey, project, backend);
                // Spares the game compiling HLSL at every start; Json keeps the readable source
                if (backend == ShaderBackend::D3D11 && config.shaderOutputFormat != ShaderOutputFormat::Json) {
                    ShaderBuilder::compileHlslBytecode(resultData);
                }

                std::string basename = shaderStr + "_" + fmtStr;
                std::string err;

                // Persist with the storage key (customId stripped): the runtime assigns
                // its own session-local id, so the embedded key must not depend on it.
                ShaderKey storageKey = ShaderPool::getStorageKey(shaderKey);

                if (config.shaderOutputFormat == ShaderOutputFormat::Header) {
                    std::vector<unsigned char> sdatBytes;
                    if (!ShaderDataSerializer::writeToBytes(sdatBytes, storageKey, resultData, &err)) {
                        Out::warning("Failed to encode shader %s: %s", basename.c_str(), err.c_str());
                        hadFailure = true;
                    } else {
                        headerShaders[fmtStr].push_back({basename, Base64::encode(sdatBytes.data(), sdatBytes.size())});
                    }
                } else if (config.shaderOutputFormat == ShaderOutputFormat::Json) {
                    std::string filename = basename + ".json";
                    fs::path outputPath = shadersDst / filename;
                    if (!ShaderDataSerializer::writeJsonToFile(outputPath.string(), storageKey, resultData, &err)) {
                        Out::warning("Failed to save shader %s: %s", filename.c_str(), err.c_str());
                        hadFailure = true;
                    }
                } else {
                    std::string filename = basename + ".sdat";
                    fs::path outputPath = shadersDst / filename;
                    if (!ShaderDataSerializer::writeToFile(outputPath.string(), storageKey, resultData, &err)) {
                        Out::warning("Failed to save shader %s: %s", filename.c_str(), err.c_str());
                        hadFailure = true;
                    }
                }
            } catch (const std::exception& e) {
                Out::warning("Failed to build shader %s (%s): %s", shaderStr.c_str(), fmtStr.c_str(), e.what());
                hadFailure = true;
            }

            current++;
        }
    }

    if (config.shaderOutputFormat == ShaderOutputFormat::Header) {
        setProgress("Writing shader headers...", 0.95f);
        for (ShaderBackend backend : backends) {
            const std::string fmtStr = ShaderPool::getShaderLangStr(backend);
            std::string err;
            const auto it = headerShaders.find(fmtStr);
            const std::vector<ShaderHeaderBuilder::HeaderShader> emptyShaders;
            const std::vector<ShaderHeaderBuilder::HeaderShader>& shaders = it == headerShaders.end() ? emptyShaders : it->second;
            if (!ShaderHeaderBuilder::writeShaderHeader(shadersDst / (fmtStr + ".h"), fmtStr, shaders, err)) {
                Out::warning("Failed to write shader header %s.h: %s", fmtStr.c_str(), err.c_str());
                hadFailure = true;
            }
        }
    }

    if (hadFailure) {
        setError("One or more shaders failed to build or save");
        return false;
    }

    return true;
}

// Static helpers for UI display

std::string editor::Exporter::getShaderDisplayName(ShaderType type, uint64_t properties, uint16_t customId) {
    std::string name = ShaderPool::getShaderTypeName(type);

    // Distinguish shader files (same type/props, different source) in the list.
    std::string customName = ShaderPool::getCustomShaderName(customId);
    if (!customName.empty()) {
        name += " [" + customName + "]";
    }

    int propCount = ShaderPool::getShaderPropertyCount(type);

    std::string props;
    for (int i = 0; i < propCount; i++) {
        if (properties & ((uint64_t)1 << i)) {
            if (!props.empty()) props += ", ";
            props += ShaderPool::getShaderPropertyName(type, i, true);
        }
    }

    if (!props.empty()) {
        name += " (" + props + ")";
    }

    return name;
}

std::string editor::Exporter::getCMakeGraphicBackend(::doriax::ShaderBackend backend) {
    switch (backend) {
        case ShaderBackend::GLES3:      return "gles3";
        case ShaderBackend::D3D11:      return "d3d11";
        case ShaderBackend::MetalMacOS:
        case ShaderBackend::MetalIOS:   return "metal";
        case ShaderBackend::Vulkan:     return "vulkan";
        default:                        return "glcore";
    }
}

editor::EmsdkInfo editor::Exporter::detectEmsdk(const std::string& overridePath) {
    EmsdkInfo info;

#ifdef _WIN32
    // emcmake.bat before Emscripten 6.0
    const char* emcmakeNames[] = {"emcmake.exe", "emcmake.bat"};
#else
    const char* emcmakeNames[] = {"emcmake"};
#endif

    auto tryRoot = [&](const fs::path& root, const std::string& source) -> bool {
        if (root.empty()) return false;
        std::error_code ec;
        for (const char* emcmakeName : emcmakeNames) {
            // Accept both the emsdk root and the emscripten dir pointed at directly.
            const fs::path candidates[] = {
                root / "upstream" / "emscripten" / emcmakeName,
                root / emcmakeName
            };
            for (const fs::path& candidate : candidates) {
                if (fs::exists(candidate, ec)) {
                    info.found = true;
                    info.emcmake = candidate.string();
                    info.description = "from " + source;
                    return true;
                }
            }
        }
        return false;
    };

    // An explicit override is an explicit choice: when set, it alone decides.
    if (!overridePath.empty()) {
        tryRoot(fs::path(overridePath), "configured path");
        return info;
    }

    const char* emsdkEnv = std::getenv("EMSDK");
    if (emsdkEnv && tryRoot(fs::path(emsdkEnv), "EMSDK environment variable")) {
        return info;
    }

#ifdef _WIN32
    if (!CommandRunner::runCaptureNoWindow("where emcmake.exe emcmake.bat 2>nul").empty()) {
        info.found = true;
        info.emcmake = "emcmake";
        info.description = "on PATH";
    }
#else
    if (std::system("command -v emcmake >/dev/null 2>&1") == 0) {
        info.found = true;
        info.emcmake = "emcmake";
        info.description = "on PATH";
    }
#endif

    return info;
}

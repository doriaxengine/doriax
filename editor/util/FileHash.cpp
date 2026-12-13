// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "util/FileHash.h"

#include "util/FileUtils.h"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace doriax::editor {

namespace {

constexpr uint64_t FNV_OFFSET = 1469598103934665603ull;
constexpr uint64_t FNV_PRIME = 1099511628211ull;

struct FileStamp {
    uintmax_t size = 0;
    fs::file_time_type time;
    std::string hash;
};

std::mutex cacheMutex;
std::unordered_map<std::string, FileStamp> fileStamps;

void hashBytes(uint64_t& hash, const char* data, size_t count) {
    for (size_t i = 0; i < count; i++) {
        hash ^= static_cast<unsigned char>(data[i]);
        hash *= FNV_PRIME;
    }
}

std::string toHex(uint64_t hash) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

std::string hashContents(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return {};
    }
    uint64_t hash = FNV_OFFSET;
    std::vector<char> chunk(1 << 16);
    while (file) {
        file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        hashBytes(hash, chunk.data(), static_cast<size_t>(file.gcount()));
    }
    if (file.bad()) {
        return {};
    }
    return toHex(hash);
}

}

std::string hashFile(const fs::path& path) {
    std::error_code ec;
    const uintmax_t size = fs::file_size(path, ec);
    if (ec) {
        return {};
    }
    const fs::file_time_type time = fs::last_write_time(path, ec);
    if (ec) {
        return {};
    }

    const std::string key = FileUtils::pathToGenericUtf8(path.lexically_normal());
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        auto it = fileStamps.find(key);
        if (it != fileStamps.end() && it->second.size == size && it->second.time == time) {
            return it->second.hash;
        }
    }

    std::string hash = hashContents(path);
    if (!hash.empty()) {
        std::lock_guard<std::mutex> lock(cacheMutex);
        fileStamps[key] = {size, time, hash};
    }
    return hash;
}

std::string hashFileContents(const fs::path& path) {
    return hashContents(path);
}

std::string hashText(const std::string& text) {
    uint64_t hash = FNV_OFFSET;
    hashBytes(hash, text.data(), text.size());
    return toHex(hash);
}

}

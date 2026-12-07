// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <string>

namespace doriax::editor {

    // FNV-1a of the contents, since mtimes do not survive a git clone.
    // Cached until the file's size or mtime changes; empty when it cannot be read.
    std::string hashFile(const std::filesystem::path& path);

    std::string hashText(const std::string& text);

}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <string>

namespace doriax::editor {

    // FNV-1a, mtimes do not survive a clone; empty on failure
    std::string hashFile(const std::filesystem::path& path);
    // The same, read again whatever the size and time say
    std::string hashFileContents(const std::filesystem::path& path);

    std::string hashText(const std::string& text);

}

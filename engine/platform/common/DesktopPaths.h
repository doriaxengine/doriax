// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT
// Where an exported desktop build finds its content and keeps its saves.

#ifndef DesktopPaths_h
#define DesktopPaths_h

#include <exception>
#include <filesystem>
#include <string>
#include <system_error>

#ifndef DORIAX_STORAGE_ID
#define DORIAX_STORAGE_ID "Doriax"
#endif

namespace doriax {

    class DesktopPaths {
    public:

        // The content is beside the executable, which can be started from any folder
        static void enterContentFolder(const std::filesystem::path& executable) {
            std::error_code error;
            const std::filesystem::path folder = executable.parent_path();
            // folders only, as /usr/bin has a lua program
            if (std::filesystem::is_directory(folder / "assets", error) || std::filesystem::is_directory(folder / "lua", error) ||
                std::filesystem::exists(folder / "resources.pak", error)) {
                std::filesystem::current_path(folder, error);
            }
        }

        // The project's own folder in the user's data, or the working directory without one
        static std::string makeUserDataFolder(const std::string& userData) {
            const std::string folder = userData + "/" + DORIAX_STORAGE_ID;
            try {
                if (!userData.empty()) {
                    std::filesystem::create_directories(folder);
                    return folder;
                }
            } catch (const std::exception&) {
            }
            return ".";
        }
    };

}

#endif /* DesktopPaths_h */

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <vector>
#include <string>
#include "Backend.h"
#include "imgui.h"
#include "nfd.hpp"
#include "util/PluginScripts.h"
#include "util/Util.h"

namespace doriax::editor{

    enum FileDialogType {
        FILE_DIALOG_ALL = 0,
        FILE_DIALOG_IMAGE = 1 << 0,
        FILE_DIALOG_FONT = 1 << 1,
        FILE_DIALOG_MODEL = 1 << 2,
        FILE_DIALOG_AUDIO = 1 << 3,
        FILE_DIALOG_SHADER = 1 << 4,
        FILE_DIALOG_SCRIPT = 1 << 5,
        FILE_DIALOG_BUNDLE = 1 << 6,
        FILE_DIALOG_MATERIAL = 1 << 7,
        FILE_DIALOG_SHEET = 1 << 8 // with images
    };

    class FileDialogs{

    public:
        // scriptFilter, as "ts", lists those scripts only
        inline static std::string openFileDialog(std::string defaultPath = "", int filterFlags = FILE_DIALOG_ALL, bool selectDirectory = false, const std::string& scriptFilter = "") {
            std::string retPath;

            if (selectDirectory) {
                // Directory selection
                nfdu8char_t* outPath;
                nfdpickfolderu8args_t args = {0};
                args.defaultPath = defaultPath.c_str();
                args.parentWindow = *static_cast<nfdwindowhandle_t*>(Backend::getNFDWindowHandle());

                // Use NFD_PickFolderU8_With for consistency with other functions
                nfdresult_t result = NFD_PickFolderU8_With(&outPath, &args);

                if (result == NFD_OKAY) {
                    retPath = outPath;
                    NFD_FreePathU8(outPath);
                } else if (result == NFD_ERROR) {
                    printf("Error: %s\n", NFD_GetError());
                }
            } else {
                // File selection
                nfdu8char_t* path;
                nfdopendialogu8args_t args = {0};

                std::string imageExtensions;
                std::string fontExtensions;
                std::string modelExtensions;
                std::string audioExtensions;
                std::string shaderExtensions;
                std::string scriptExtensions;
                std::string bundleExtensions;
                std::string materialExtensions;
                std::vector<nfdfilteritem_t> filterItems;
                if (filterFlags & FILE_DIALOG_IMAGE) {
                    imageExtensions = Util::getImageExtensions() + ((filterFlags & FILE_DIALOG_SHEET) ? ",sheet" : "");
                    filterItems.push_back({ "Image files", imageExtensions.c_str() });
                }
                if (filterFlags & FILE_DIALOG_FONT) {
                    fontExtensions = Util::getFontExtensions();
                    filterItems.push_back({ "Font files", fontExtensions.c_str() });
                }
                if (filterFlags & FILE_DIALOG_MODEL) {
                    modelExtensions = Util::getModelExtensions();
                    filterItems.push_back({ "Model files", modelExtensions.c_str() });
                }
                if (filterFlags & FILE_DIALOG_AUDIO) {
                    audioExtensions = Util::getAudioExtensions();
                    filterItems.push_back({ "Sound files", audioExtensions.c_str() });
                }
                if (filterFlags & FILE_DIALOG_SHADER) {
                    shaderExtensions = Util::getShaderExtensions();
                    filterItems.push_back({ "Shader files", shaderExtensions.c_str() });
                }
                if (filterFlags & FILE_DIALOG_SCRIPT) {
                    scriptExtensions = scriptFilter;
                    if (scriptExtensions.empty()) {
                        scriptExtensions = Util::getScriptExtensions();
                        const std::string pluginExtensions = PluginScripts::getExtensionList();
                        if (!pluginExtensions.empty()) scriptExtensions += "," + pluginExtensions;
                    }
                    filterItems.push_back({ "Script files", scriptExtensions.c_str() });
                }
                if (filterFlags & FILE_DIALOG_BUNDLE) {
                    bundleExtensions = Util::getBundleExtensions();
                    filterItems.push_back({ "Entity bundles", bundleExtensions.c_str() });
                }
                if (filterFlags & FILE_DIALOG_MATERIAL) {
                    materialExtensions = Util::getMaterialExtensions();
                    filterItems.push_back({ "Material files", materialExtensions.c_str() });
                }

                if (!filterItems.empty()) {
                    args.filterCount = (nfdfiltersize_t)filterItems.size();
                    args.filterList = filterItems.data();
                }

                args.defaultPath = defaultPath.c_str();
                args.parentWindow = *static_cast<nfdwindowhandle_t*>(Backend::getNFDWindowHandle());

                const nfdresult_t res = NFD_OpenDialogU8_With(&path, &args);
                switch (res) {
                    case NFD_OKAY:
                        retPath = path;
                        NFD_FreePathU8(path);
                        break;
                    case NFD_ERROR:
                        printf("Error: %s", NFD_GetError());
                        break;
                    default:
                        break;
                }
            }

            return retPath;
        }

        inline static std::vector<std::string> openFileDialogMultiple(){
            std::vector<std::string> filePaths;
            const nfdpathset_t* pathSet;
            nfdopendialogu8args_t args = {0};

            args.parentWindow = *static_cast<nfdwindowhandle_t*>(Backend::getNFDWindowHandle());

            const nfdresult_t res = NFD_OpenDialogMultipleU8_With(&pathSet, &args);
            switch (res) {
                case NFD_OKAY:
                    nfdpathsetsize_t num_paths;
                    if (NFD_PathSet_GetCount(pathSet, &num_paths) != NFD_OKAY) {
                        printf("Error: NFD_PathSet_GetCount failed: %s\n", NFD_GetError());
                        break;
                    }
                    nfdpathsetsize_t i;
                    for (i = 0; i != num_paths; ++i) {
                        char* path;
                        if (NFD_PathSet_GetPathU8(pathSet, i, &path) != NFD_OKAY) {
                            printf("Error: NFD_PathSet_GetPathU8 failed: %s\n", NFD_GetError());
                            break;
                        }
                        filePaths.push_back(path);
                        NFD_PathSet_FreePathU8(path);
                    }
                    NFD_PathSet_Free(pathSet);

                    break;
                case NFD_ERROR:
                    printf("Error: %s", NFD_GetError());
                    break;
                default:
                    break;
            }

            return filePaths;
        }

        inline static std::vector<std::string> pickFolderDialogMultiple(){
            std::vector<std::string> folderPaths;
            const nfdpathset_t* pathSet;
            nfdpickfolderu8args_t args = {0};

            args.parentWindow = *static_cast<nfdwindowhandle_t*>(Backend::getNFDWindowHandle());

            const nfdresult_t res = NFD_PickFolderMultipleU8_With(&pathSet, &args);
            switch (res) {
                case NFD_OKAY:
                    nfdpathsetsize_t num_paths;
                    if (NFD_PathSet_GetCount(pathSet, &num_paths) != NFD_OKAY) {
                        printf("Error: NFD_PathSet_GetCount failed: %s\n", NFD_GetError());
                        break;
                    }
                    nfdpathsetsize_t i;
                    for (i = 0; i != num_paths; ++i) {
                        char* path;
                        if (NFD_PathSet_GetPathU8(pathSet, i, &path) != NFD_OKAY) {
                            printf("Error: NFD_PathSet_GetPathU8 failed: %s\n", NFD_GetError());
                            break;
                        }
                        folderPaths.push_back(path);
                        NFD_PathSet_FreePathU8(path);
                    }
                    NFD_PathSet_Free(pathSet);

                    break;
                case NFD_ERROR:
                    printf("Error: %s", NFD_GetError());
                    break;
                default:
                    break;
            }

            return folderPaths;
        }

        inline static std::string saveFileDialog(std::string defaultPath = "", std::string defaultName = "", bool sceneOnly = false) {
            std::string retPath;
            char* path;
            nfdsavedialogu8args_t args = {0};

            if (sceneOnly) {
                nfdfilteritem_t filterItem[1] = {
                    { "Scene files", "scene" }
                };
                args.filterCount = 1;
                args.filterList = filterItem;
            }
            args.defaultPath = defaultPath.c_str();
            args.defaultName = defaultName.c_str();  // Set the default filename
            args.parentWindow = *static_cast<nfdwindowhandle_t*>(Backend::getNFDWindowHandle());

            const nfdresult_t res = NFD_SaveDialogU8_With(&path, &args);
            switch (res) {
                case NFD_OKAY:
                    retPath = path;
                    NFD_FreePathU8(path);
                    break;
                case NFD_ERROR:
                    printf("Error: %s", NFD_GetError());
                    break;
                default:
                    break;
            }

            return retPath;
        }
    };

}

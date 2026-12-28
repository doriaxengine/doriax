// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "AppSettings.h"
#include "Exporter.h"
#include "imgui.h"

#include <string>
#include <filesystem>
#include <functional>
#include <set>
#include <vector>

namespace doriax::editor {

    namespace fs = std::filesystem;

    class ExportWindow {
    private:
        // Modal flow: pick a mode card, configure it, watch the export run.
        enum class Step {
            ModeSelect,
            Settings,
            Progress
        };

        bool m_isOpen = false;
        bool m_closeRequested = false;
        Step m_step = Step::ModeSelect;
        ExportMode m_mode = ExportMode::SourceCode;
        Project* m_project = nullptr;

        // UI state
        char m_targetDirBuffer[512] = "";
        fs::path m_targetDir;
        bool m_targetDirFromDefault = false;
        bool m_projectSettingsDirty = false;

        // Start scene
        uint32_t m_startSceneId = NULL_PROJECT_SCENE;

        // Shader list includes excluded entries so they can be restored.
        struct ShaderEntry {
            ShaderKey key;
            ShaderType type;
            uint64_t properties;
            std::string displayName;
            bool fromScene = false;
        };
        std::vector<ShaderEntry> m_shaderEntries;
        int m_selectedShaderIndex = -1;
        std::set<ShaderKey> m_shaderAdditions;
        std::set<ShaderKey> m_shaderExclusions;
        std::set<ShaderKey> m_unusedShaders;

        // Add Shader dialog state
        bool m_addShaderOpen = false;
        int m_addShaderTypeIndex = 0;
        bool m_addShaderProps[64] = {};

        // Graphic backend selection (Source Code mode only)
        struct BackendEntry {
            ShaderBackend backend;
            std::string name;
            bool selected;
        };
        std::vector<BackendEntry> m_backendEntries;
        bool m_sourceBackendsConfigured = false;
        bool m_selectSourceBackendTab = true;
        bool m_sourcePlatformWindows = false;
        bool m_sourcePlatformLinux = false;
        bool m_sourcePlatformMacOS = false;
        bool m_sourcePlatformIOS = false;
        bool m_sourcePlatformAndroid = false;
        bool m_sourcePlatformWeb = false;
        std::set<ShaderBackend> m_sourcePresetBackends;

        // Desktop backend selection. The entries themselves are host-specific
        // and live in ExportWindow.cpp.
        int m_graphicBackendIndex = 0;
        bool m_desktopBackendConfigured = false;
        int m_desktopBuildJobs = 1;
        LocalBuildSettings m_buildSettings;    // mirrors AppSettings::getBuildSettings()

        // Cached tool checks: both spawn processes, so never probe per-frame.
        std::string m_emsdkOverride;           // mirrors AppSettings::getEmsdkPath()
        EmsdkInfo m_emsdkInfo;
        std::string m_missingBuildTools;       // Generator::checkBuildTools() result
        std::string m_missingFiles;            // as they were when the mode was selected, or once the imports ended
        bool m_missingFilesChecked = false;

        Exporter m_exporter;

        const char* localExportMode() const;
        void refreshShaderSelection();
        void includeShader(ShaderKey key);
        void populateShaderList();
        void populateShaderListFromKeys(const std::vector<ShaderKey>& shaderKeys);
        void populateBackendList();
        void refreshEmsdkStatus();
        void selectMode(ExportMode mode);
        void loadSettingsFromProject();
        bool saveCurrentSettingsToProject(bool saveProjectFile = true);
        void drawModeSelect();
        bool drawModeCard(const char* id, const char* icon, const char* title, const char* description,
                          const ImVec2& size, const char* disabledText = nullptr);
        void drawSettings();
        void drawOutputDirRow(const char* label);
        void drawStartSceneRow();
        void drawGraphicBackendRow();
        void drawDesktopKitRows();
        void drawShaderSection();
        void drawBackendSection();
        void applySourcePlatformPresets();
        void drawProgress();
        void drawAddShaderDialog();
        void drawOverwriteConfirmDialog();
        void startConfiguredExport(bool overwriteTarget);

    public:
        ExportWindow() = default;
        ~ExportWindow() = default;

        void open(Project* project);
        bool isRunning() const { return m_exporter.isRunning(); }
        bool dismissProgress();
        void cancel() { m_exporter.cancelExport(); }
        void shutdown() { m_exporter.shutdown(); }
        void show();
        bool isOpen() const { return m_isOpen; }
    };

}

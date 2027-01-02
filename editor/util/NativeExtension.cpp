// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "NativeExtension.h"

#include "AppSettings.h"
#include "ExtensionManager.h"
#include "ExtensionGizmo.h"
#include "ExtensionUI.h"
#include "Generator.h"
#include "Out.h"
#include "Project.h"
#include "util/CrashHandler.h"
#include "util/FileUtils.h"
#include "util/NativePlugins.h"
#include "ai/EditorActionRegistry.h"

#include "extension_api_files.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

using namespace doriax;

namespace fs = std::filesystem;
using Json = editor::ai::Json;

namespace {

    const std::set<std::string> watchedExtensions = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".cmake"};
    const char* buildType = "RelWithDebInfo";
    const char* targetName = "editor_plugin";

#ifdef _WIN32
    const char* libraryExtension = ".dll";
#elif defined(__APPLE__)
    const char* libraryExtension = ".dylib";
#else
    const char* libraryExtension = ".so";
#endif

    editor::NativeExtension* self(void* host) {
        return static_cast<editor::NativeExtension*>(host);
    }

    const char* orEmpty(const char* text) {
        return text ? text : "";
    }

    // Inside the double quotes of a command line
    std::string commandPath(const fs::path& path) {
        const std::string text = editor::FileUtils::pathToGenericUtf8(path);
#ifdef _WIN32
        return text;
#else
        std::string escaped;
        for (char c : text) {
            if (c == '\\' || c == '"' || c == '$' || c == '`') escaped += '\\';
            escaped += c;
        }
        return escaped;
#endif
    }

    // A quoted CMake argument, which reads no ;, $ or \\ of the path
    std::string cmakePath(const fs::path& path) {
        std::string quoted = "\"";
        for (char c : editor::FileUtils::pathToGenericUtf8(path)) {
            if (c == '\\' || c == '"' || c == '$' || c == ';') quoted += '\\';
            quoted += c;
        }
        return quoted + "\"";
    }

    void* openLibrary(const fs::path& path, std::string& error) {
#ifdef _WIN32
        fs::path native = path;
        native.make_preferred();
        HMODULE handle = LoadLibraryExW(native.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!handle) error = "error code " + std::to_string(GetLastError());
        return handle;
#else
        void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) error = orEmpty(dlerror());
        return handle;
#endif
    }

    void closeLibrary(void* handle) {
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
    }

    void* findFunction(void* handle, const char* name) {
#ifdef _WIN32
        return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(handle), name));
#else
        return dlsym(handle, name);
#endif
    }

    void apiLog(void* host, int level, const char* text) {
        using Level = editor::EditorExtension::LogLevel;
        self(host)->log(level == DORIAX_EDITOR_LOG_ERROR ? Level::Error : (level == DORIAX_EDITOR_LOG_WARNING ? Level::Warning : Level::Info), orEmpty(text));
    }

    void apiFail(void* host, const char* error) {
        self(host)->failed(orEmpty(error));
    }

    const char* apiPluginName(void* host) {
        return self(host)->getPlugin().c_str();
    }

    const char* apiAddMenuItemShortcut(void* host, const char* path, const char* shortcut, DoriaxEditorCallback run, void* user) {
        editor::NativeExtension* extension = self(host);
        if (!run) return extension->answer("Editor.addMenuItem needs a function");
        return extension->answer(extension->addMenuItem(orEmpty(path), [extension, run, user]() {
            extension->enter();
            run(user);
            extension->leave();
        }, orEmpty(shortcut)));
    }

    const char* apiAddMenuSeparator(void* host, const char* path) {
        editor::NativeExtension* extension = self(host);
        return extension->answer(extension->addMenuSeparator(orEmpty(path)));
    }

    const char* apiAddMenuItem(void* host, const char* path, DoriaxEditorCallback run, void* user) {
        return apiAddMenuItemShortcut(host, path, nullptr, run, user);
    }

    const char* apiAddWindow(void* host, const char* title, DoriaxEditorCallback draw, void* user, int open) {
        editor::NativeExtension* extension = self(host);
        if (!draw) return extension->answer("Editor.addWindow needs a function");
        return extension->answer(extension->addWindow(orEmpty(title), [extension, draw, user]() {
            extension->enter();
            draw(user);
            extension->leave();
        }, open != 0));
    }

    const char* apiOn(void* host, const char* event, DoriaxEditorEventCallback run, void* user) {
        editor::NativeExtension* extension = self(host);
        if (!run) return extension->answer("Editor.on needs a function");
        return extension->answer(extension->on(orEmpty(event), [extension, run, user](const std::vector<std::string>& args) {
            std::vector<const char*> list;
            for (const std::string& arg : args) list.push_back(arg.c_str());
            extension->lastError.clear();
            extension->enter();
            const std::string stopped = orEmpty(run(user, list.data(), static_cast<int>(list.size())));
            extension->leave();
            // an exception stops an export too; it is in the Output window already
            return extension->lastError.empty() ? stopped : std::string("its error is above");
        }));
    }

    int apiSetWindowOpen(void* host, const char* title, int open) {
        return self(host)->setWindowOpen(orEmpty(title), open != 0) ? 1 : 0;
    }

    void apiAddGizmo(void* host, DoriaxEditorGizmoCallback draw, void* user) {
        editor::NativeExtension* extension = self(host);
        if (!draw) return;
        extension->addGizmo([extension, draw, user](const editor::EditorExtension::GizmoView& view) {
            DoriaxEditorGizmoView info;
            info.sceneId = view.sceneId;
            info.path = view.path.c_str();
            info.type = view.type.c_str();
            info.selected = view.selected.data();
            info.selectedCount = static_cast<int>(view.selected.size());
            extension->enter();
            draw(user, &info);
            extension->leave();
        });
    }

    int apiCall(void* host, const char* action, const char* arguments, const char** result, const char** message) {
        editor::NativeExtension* extension = self(host);
        extension->resultText.clear();
        extension->messageText.clear();
        int status = DORIAX_EDITOR_CALL_BAD_ARGUMENTS;
        Json json = Json::object();
        if (arguments && *arguments) json = Json::parse(arguments, nullptr, false);
        if (!json.is_object()) {
            extension->messageText = "the arguments must be the JSON of an object";
        } else {
            editor::ai::ActionResult answer;
            const editor::EditorExtension::CallState state = extension->call(orEmpty(action), json, answer);
            if (state == editor::EditorExtension::CallState::NoProject) {
                status = DORIAX_EDITOR_CALL_NO_PROJECT;
                extension->messageText = "no project is open";
            } else if (state == editor::EditorExtension::CallState::Busy) {
                status = DORIAX_EDITOR_CALL_BUSY;
                extension->messageText = "the editor is saving, building or starting Play: call again later";
            } else {
                status = answer.success ? DORIAX_EDITOR_CALL_OK : DORIAX_EDITOR_CALL_FAILED;
                extension->messageText = answer.message;
                if (answer.success) extension->resultText = answer.data.dump(-1, ' ', false, Json::error_handler_t::replace);
            }
        }
        if (result) *result = extension->resultText.c_str();
        if (message) *message = extension->messageText.c_str();
        return status;
    }

    const char* apiTools(void* host) {
        Json list = Json::array();
        for (const editor::ai::ToolDefinition& tool : editor::ai::EditorActionRegistry::tools()) {
            list.push_back({{"name", tool.name}, {"description", tool.description}, {"changes", !tool.readOnly}, {"undo", tool.undo}, {"parameters", tool.parameters}});
        }
        self(host)->resultText = list.dump(-1, ' ', false, Json::error_handler_t::replace);
        return self(host)->resultText.c_str();
    }

    int apiRun(void* host, const char* command, const char* const* program, int programCount, const char* folder,
               DoriaxEditorRunCallback done, DoriaxEditorLineCallback line, void* user) {
        editor::NativeExtension* extension = self(host);
        fs::path path;
        if (!done || !extension->getRunFolder(orEmpty(folder), path)) return 0;
        std::vector<std::string> list;
        for (int i = 0; program && i < programCount; i++) list.push_back(orEmpty(program[i]));
        std::function<void(const std::string&)> onLine;
        if (line) {
            onLine = [extension, line, user](const std::string& text) {
                extension->enter();
                line(user, text.c_str());
                extension->leave();
            };
        }
        return extension->run(orEmpty(command), list, path, [extension, done, user](const std::string& output, int code) {
            extension->enter();
            done(user, output.c_str(), code);
            extension->leave();
        }, onLine);
    }

    int apiCancel(void* host, int id) {
        return self(host)->cancel(id) ? 1 : 0;
    }

    bool drawing(void* host) {
        return self(host)->getManager().isDrawing();
    }

    void apiUiText(void* host, const char* text) {
        if (drawing(host)) editor::ExtensionUI::text(orEmpty(text));
    }

    void apiUiTextWrapped(void* host, const char* text) {
        if (drawing(host)) editor::ExtensionUI::textWrapped(orEmpty(text));
    }

    void apiUiTextDisabled(void* host, const char* text) {
        if (drawing(host)) editor::ExtensionUI::textDisabled(orEmpty(text));
    }

    void apiUiSeparator(void* host) {
        if (drawing(host)) editor::ExtensionUI::separator();
    }

    void apiUiSameLine(void* host) {
        if (drawing(host)) editor::ExtensionUI::sameLine();
    }

    void apiUiSpacing(void* host) {
        if (drawing(host)) editor::ExtensionUI::spacing();
    }

    int apiUiButton(void* host, const char* label) {
        return drawing(host) && editor::ExtensionUI::button(orEmpty(label));
    }

    int apiUiCollapsingHeader(void* host, const char* label, int open) {
        return drawing(host) && editor::ExtensionUI::collapsingHeader(orEmpty(label), open != 0);
    }

    int apiUiCheckbox(void* host, const char* label, int* value) {
        if (!drawing(host) || !value) return 0;
        bool checked = *value != 0;
        const bool changed = editor::ExtensionUI::checkbox(orEmpty(label), checked);
        *value = checked ? 1 : 0;
        return changed;
    }

    int apiUiInputText(void* host, const char* label, char* text, int size) {
        if (!drawing(host) || !text || size <= 0) return 0;
        std::string value(text);
        const bool changed = editor::ExtensionUI::inputText(orEmpty(label), value);
        std::snprintf(text, static_cast<size_t>(size), "%s", value.c_str());
        return changed;
    }

    int apiUiInputPath(void* host, const char* label, char* path, int size, int folder) {
        if (!drawing(host) || !path || size <= 0) return 0;
        std::string value(path);
        const bool changed = editor::ExtensionUI::inputPath(orEmpty(label), value, folder != 0);
        std::snprintf(path, static_cast<size_t>(size), "%s", value.c_str());
        return changed;
    }

    int apiUiInputFloat(void* host, const char* label, float* value) {
        return drawing(host) && value && editor::ExtensionUI::inputFloat(orEmpty(label), *value);
    }

    int apiUiInputInt(void* host, const char* label, int* value) {
        return drawing(host) && value && editor::ExtensionUI::inputInt(orEmpty(label), *value);
    }

    int apiUiSliderFloat(void* host, const char* label, float* value, float minValue, float maxValue) {
        return drawing(host) && value && editor::ExtensionUI::sliderFloat(orEmpty(label), *value, minValue, maxValue);
    }

    int apiUiCombo(void* host, const char* label, int* index, const char* const* items, int count) {
        if (!drawing(host) || !index) return 0;
        std::vector<std::string> list;
        for (int i = 0; items && i < count; i++) list.push_back(orEmpty(items[i]));
        return editor::ExtensionUI::combo(orEmpty(label), *index, list);
    }

    Vector4 toColor(const DoriaxEditorColor* color) {
        return color ? Vector4(color->r, color->g, color->b, color->a) : editor::ExtensionGizmo::getDefaultColor();
    }

    void apiGizmoLine(void*, DoriaxEditorVec3 from, DoriaxEditorVec3 to, const DoriaxEditorColor* color, float width) {
        if (!editor::ExtensionGizmo::isDrawing()) return;
        editor::ExtensionGizmo::line(Vector3(from.x, from.y, from.z), Vector3(to.x, to.y, to.z), toColor(color), width);
    }

    void apiGizmoText(void*, DoriaxEditorVec3 position, const char* text, const DoriaxEditorColor* color) {
        if (!editor::ExtensionGizmo::isDrawing()) return;
        editor::ExtensionGizmo::text(Vector3(position.x, position.y, position.z), orEmpty(text), toColor(color));
    }

    int apiGizmoPoint(void*, const char* id, DoriaxEditorVec3* position, const DoriaxEditorColor* color, float size, int plane) {
        if (!editor::ExtensionGizmo::isDrawing() || !position) return 0;
        Vector3 at(position->x, position->y, position->z);
        if (plane < DORIAX_EDITOR_PLANE_VIEW || plane > DORIAX_EDITOR_PLANE_YZ) plane = DORIAX_EDITOR_PLANE_VIEW;
        const editor::ExtensionGizmo::Drag drag = editor::ExtensionGizmo::point(orEmpty(id), at, toColor(color), size,
            static_cast<editor::ExtensionGizmo::Plane>(plane));
        position->x = at.x;
        position->y = at.y;
        position->z = at.z;
        return (drag.changed ? DORIAX_EDITOR_POINT_CHANGED : 0) | (drag.released ? DORIAX_EDITOR_POINT_RELEASED : 0);
    }

    std::function<void(const editor::EditorExtension::Context&)> contextFunction(editor::NativeExtension* extension, DoriaxEditorContextCallback run, void* user) {
        return [extension, run, user](const editor::EditorExtension::Context& context) {
            std::vector<const char*> files;
            for (const std::string& file : context.files) files.push_back(file.c_str());
            DoriaxEditorContext info;
            info.sceneId = context.sceneId;
            info.entities = context.entities.data();
            info.entityCount = static_cast<int>(context.entities.size());
            info.files = files.data();
            info.fileCount = static_cast<int>(files.size());
            extension->enter();
            run(user, &info);
            extension->leave();
        };
    }

    const char* apiAddContextItem(void* host, const char* menu, const char* path, DoriaxEditorContextCallback run, void* user) {
        editor::NativeExtension* extension = self(host);
        if (!run) return extension->answer("Editor.addContextItem needs a function");
        return extension->answer(extension->addContextItem(orEmpty(menu), orEmpty(path), contextFunction(extension, run, user)));
    }

    const char* apiAddInspector(void* host, const char* title, const char* const* components, int componentCount,
                                DoriaxEditorContextCallback draw, void* user) {
        editor::NativeExtension* extension = self(host);
        if (!draw) return extension->answer("Editor.addInspector needs a function");
        std::vector<std::string> list;
        for (int i = 0; components && i < componentCount; i++) list.push_back(orEmpty(components[i]));
        return extension->answer(extension->addInspector(orEmpty(title), list, contextFunction(extension, draw, user)));
    }

    const char* apiAddToolbarButton(void* host, const char* label, const char* tooltip, DoriaxEditorContextCallback run, void* user) {
        editor::NativeExtension* extension = self(host);
        if (!run) return extension->answer("Editor.addToolbarButton needs a function");
        return extension->answer(extension->addToolbarButton(orEmpty(label), orEmpty(tooltip), contextFunction(extension, run, user)));
    }

    const char* apiAddAssetType(void* host, const DoriaxEditorAssetType* info) {
        editor::NativeExtension* extension = self(host);
        if (!info) return extension->answer("Editor.addAssetType needs a type");
        editor::EditorExtension::AssetType type;
        type.name = orEmpty(info->name);
        for (int i = 0; info->extensions && i < info->extensionCount; i++) type.extensions.push_back(orEmpty(info->extensions[i]));
        type.icon = orEmpty(info->icon);
        type.version = orEmpty(info->version);
        type.shipSource = info->shipSource != 0;
        void* user = info->user;
        if (const DoriaxEditorLineCallback open = info->open) {
            type.open = [extension, open, user](const std::string& path) {
                extension->enter();
                open(user, path.c_str());
                extension->leave();
            };
        }
        if (const DoriaxEditorImportCallback importFile = info->importFile) {
            type.importFile = [extension, importFile, user](const std::string& path, const std::string& output, const std::string& asset) {
                extension->enter();
                const std::string reason = orEmpty(importFile(user, path.c_str(), output.c_str(), asset.c_str()));
                extension->leave();
                return reason;
            };
        }
        if (const DoriaxEditorDropCallback drop = info->drop) {
            type.drop = [extension, drop, user](const std::string& path, const editor::EditorExtension::AssetDrop& where) {
                DoriaxEditorDrop data;
                data.sceneId = where.sceneId;
                data.sceneType = where.sceneType.c_str();
                data.position = {where.x, where.y, where.z};
                data.entity = where.entity;
                data.asset = where.asset.c_str();
                extension->enter();
                drop(user, path.c_str(), &data);
                extension->leave();
            };
        }
        return extension->answer(extension->addAssetType(std::move(type)));
    }

    const char* apiSetThumbnail(void* host, const char* path, const char* image) {
        editor::NativeExtension* extension = self(host);
        return extension->answer(extension->setThumbnail(orEmpty(path), orEmpty(image)));
    }

    std::vector<std::string> texts(const char* const* list, int count) {
        std::vector<std::string> result;
        for (int i = 0; list && i < count; i++) result.push_back(orEmpty(list[i]));
        return result;
    }

    const char* apiAddLanguage(void* host, const DoriaxEditorLanguage* info) {
        editor::NativeExtension* extension = self(host);
        if (!info) return extension->answer("Editor.addLanguage needs a language");
        editor::EditorExtension::Language language;
        language.name = orEmpty(info->name);
        language.extensions = texts(info->extensions, info->extensionCount);
        language.keywords = texts(info->keywords, info->keywordCount);
        language.types = texts(info->types, info->typeCount);
        language.lineComment = orEmpty(info->lineComment);
        language.blockCommentStart = orEmpty(info->blockCommentStart);
        language.blockCommentEnd = orEmpty(info->blockCommentEnd);
        if (info->quotes) language.quotes = info->quotes;
        language.longStrings = texts(info->longStrings, info->longStringCount);
        return extension->answer(extension->addLanguage(std::move(language)));
    }

    const char* apiAddScriptType(void* host, const DoriaxEditorScriptType* info) {
        editor::NativeExtension* extension = self(host);
        if (!info) return extension->answer("Editor.addScriptType needs a type");
        editor::EditorExtension::ScriptType type;
        type.name = orEmpty(info->name);
        type.extensions = texts(info->extensions, info->extensionCount);
        type.templateText = orEmpty(info->templateText);
        type.target = orEmpty(info->target);
        return extension->answer(extension->addScriptType(std::move(type)));
    }

    const char* apiScriptOutputPath(void* host) {
        editor::NativeExtension* extension = self(host);
        const char* path = extension->answer(extension->getScriptOutputPath());
        return path ? path : "";
    }

    const char* apiSetScriptSource(void* host, const char* script, const char* source) {
        editor::NativeExtension* extension = self(host);
        return extension->answer(extension->setScriptSource(orEmpty(script), orEmpty(source)));
    }

    int apiStopPlay(void* host, const char* reason) {
        return self(host)->stopPlay(orEmpty(reason)) ? 1 : 0;
    }

    const char* apiRunSync(void* host, const char* command, const char* const* program, int programCount, const char* folder, int* code) {
        editor::NativeExtension* extension = self(host);
        fs::path path;
        if (!extension->getRunFolder(orEmpty(folder), path)) return nullptr;
        std::string output;
        const int ended = extension->getManager().runSync(orEmpty(command), texts(program, programCount), path, output);
        if (code) *code = ended;
        extension->resultText = std::move(output);
        return extension->resultText.c_str();
    }

    const char* apiExcludeFromExport(void* host, const char* const* patterns, int count) {
        editor::NativeExtension* extension = self(host);
        return extension->answer(extension->excludeFromExport(texts(patterns, count)));
    }

    const char* apiGetSetting(void* host, const char* name, int user) {
        editor::NativeExtension* extension = self(host);
        const Json value = extension->getSetting(orEmpty(name), user != 0);
        if (value.is_null()) return nullptr;
        extension->resultText = value.dump(-1, ' ', false, Json::error_handler_t::replace);
        return extension->resultText.c_str();
    }

    const char* apiSetSetting(void* host, const char* name, const char* value, int user) {
        editor::NativeExtension* extension = self(host);
        Json json = nullptr;
        if (value) {
            json = Json::parse(value, nullptr, false);
            if (json.is_discarded()) return extension->answer("Editor.setSetting: the value is not JSON");
        }
        return extension->answer(extension->setSetting(orEmpty(name), json, user != 0));
    }

    std::string embedded(const unsigned char* data, size_t size) {
        return std::string(reinterpret_cast<const char*>(data), size);
    }

}

editor::NativeExtension::NativeExtension(ExtensionManager& manager, const std::string& plugin, const fs::path& dir, const fs::path& projectPath)
    : EditorExtension(manager, plugin, dir), projectPath(projectPath) {
    api = DoriaxEditorApi();
    api.size = sizeof(DoriaxEditorApi);
    api.version = DORIAX_EDITOR_API_VERSION;
    api.host = this;
    api.log = apiLog;
    api.fail = apiFail;
    api.pluginName = apiPluginName;
    api.pluginPath = [](void* host) -> const char* {
        const char* path = self(host)->answer(FileUtils::pathToGenericUtf8(self(host)->getDir().parent_path()));
        return path ? path : "";
    };
    api.projectPath = [](void* host) -> const char* {
        Project* project = self(host)->getManager().getProject();
        const char* path = self(host)->answer(project ? FileUtils::pathToGenericUtf8(project->getProjectPath()) : "");
        return path ? path : "";
    };
    api.isHeadless = [](void* host) -> int {
        return self(host)->getManager().isHeadless() ? 1 : 0;
    };
    api.addMenuItem = apiAddMenuItem;
    api.addWindow = apiAddWindow;
    api.on = apiOn;
    api.setWindowOpen = apiSetWindowOpen;
    api.addGizmo = apiAddGizmo;
    api.call = apiCall;
    api.tools = apiTools;
    api.run = apiRun;
    api.cancel = apiCancel;
    api.uiText = apiUiText;
    api.uiTextWrapped = apiUiTextWrapped;
    api.uiTextDisabled = apiUiTextDisabled;
    api.uiSeparator = apiUiSeparator;
    api.uiSameLine = apiUiSameLine;
    api.uiSpacing = apiUiSpacing;
    api.uiButton = apiUiButton;
    api.uiCollapsingHeader = apiUiCollapsingHeader;
    api.uiCheckbox = apiUiCheckbox;
    api.uiInputText = apiUiInputText;
    api.uiInputFloat = apiUiInputFloat;
    api.uiInputInt = apiUiInputInt;
    api.uiSliderFloat = apiUiSliderFloat;
    api.uiCombo = apiUiCombo;
    api.gizmoLine = apiGizmoLine;
    api.gizmoText = apiGizmoText;
    api.gizmoPoint = apiGizmoPoint;
    api.addContextItem = apiAddContextItem;
    api.addInspector = apiAddInspector;
    api.addToolbarButton = apiAddToolbarButton;
    api.addAssetType = apiAddAssetType;
    api.setThumbnail = apiSetThumbnail;
    api.getSetting = apiGetSetting;
    api.setSetting = apiSetSetting;
    api.uiInputPath = apiUiInputPath;
    api.addLanguage = apiAddLanguage;
    api.excludeFromExport = apiExcludeFromExport;
    api.setScriptSource = apiSetScriptSource;
    api.addMenuItemShortcut = apiAddMenuItemShortcut;
    api.stopPlay = apiStopPlay;
    api.addScriptType = apiAddScriptType;
    api.scriptOutputPath = apiScriptOutputPath;
    api.addMenuSeparator = apiAddMenuSeparator;
    api.runSync = apiRunSync;
}

editor::NativeExtension::~NativeExtension() {
    stop();
}

bool editor::NativeExtension::hasSources(const fs::path& dir) {
    return !NativePlugins::listFiles(dir, NativePlugins::getSourceExtensions()).empty();
}

std::string editor::NativeExtension::getSourcesState() const {
    return getFilesState(NativePlugins::listFiles(getDir(), watchedExtensions));
}

void editor::NativeExtension::enter() {
    CrashHandler::setContext(("the C++ editor part of plugin " + getPlugin()).c_str());
}

void editor::NativeExtension::leave() {
    CrashHandler::setContext("");
}

const char* editor::NativeExtension::answer(const std::string& text) {
    answerText = text;
    return answerText.empty() ? nullptr : answerText.c_str();
}

fs::path editor::NativeExtension::getMarkerPath() const {
    return projectPath / ".doriax" / "user" / ("editor-plugin-loading-" + getPlugin());
}

std::string editor::NativeExtension::load() {
    std::error_code ec;
    if (fs::exists(getMarkerPath(), ec)) {
        fs::remove(getMarkerPath(), ec);
        return "Plugin " + getPlugin() + ": the editor closed while its C++ editor part started, so it stays off. "
            "Save one of its sources or use Project > Reload Plugins to try it again";
    }
    log(LogLevel::Info, "Building its C++ editor part...");
    runner = std::make_shared<CommandRunner>();
    // read here: the settings window writes them on this thread
    const LocalBuildSettings settings = AppSettings::getBuildSettings(projectPath / "project.yaml");
    build = std::async(std::launch::async, [plugin = getPlugin(), dir = getDir(), projectPath = projectPath, runner = runner, settings]() {
        try {
            return buildLibrary(plugin, dir, projectPath, runner, settings);
        } catch (const std::exception& e) {
            Out::error("[" + plugin + "] Its C++ editor part could not build: " + e.what());
        } catch (...) {
            Out::error("[" + plugin + "] Its C++ editor part could not build");
        }
        return Build();
    });
    return "";
}

bool editor::NativeExtension::isLoading() const {
    return build.valid();
}

void editor::NativeExtension::clearMarker() {
    std::error_code ec;
    fs::remove(getMarkerPath(), ec);
    markerFrames = 0;
}

void editor::NativeExtension::update() {
    if (markerFrames > 0 && --markerFrames == 0) clearMarker();
    if (!build.valid() || build.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    const Build result = build.get();
    runner.reset();
    starting = true;
    if (result.success) {
        loadLibrary(result.library);
    } else {
        failed("its C++ editor part did not build; the errors are above");
    }
    starting = false;
}

void editor::NativeExtension::loadLibrary(const fs::path& built) {
    // a copy under a new name, as the loader keeps what it has by path
    static std::atomic<unsigned long long> loads{0};
    std::error_code ec;
    const fs::path folder = built.parent_path() / "loaded";
    fs::create_directories(folder, ec);
    for (const auto& entry : fs::directory_iterator(folder, ec)) {
        std::error_code removeEc;
        fs::remove(entry.path(), removeEc);
    }
    const fs::path copy = folder / (std::string(targetName) + "_" + std::to_string(loads++) + "_"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + libraryExtension);
    fs::copy_file(built, copy, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        failed("could not copy its library to load it: " + ec.message());
        return;
    }

    // gone a few frames from now; found by the next editor after a crash,
    // as of global objects the library makes when it opens
    fs::create_directories(getMarkerPath().parent_path(), ec);
    std::ofstream(getMarkerPath()) << getPlugin() << "\n";
    markerFrames = 3;

    std::string error;
    enter();
    void* handle = openLibrary(copy, error);
    leave();
    if (!handle) {
        failed("could not load its C++ editor part: " + error);
        fs::remove(copy, ec);
        clearMarker();
        return;
    }
    using StartFunction = int (*)(const DoriaxEditorApi*);
    const StartFunction start = reinterpret_cast<StartFunction>(findFunction(handle, "doriaxEditorStart"));
    stopFunction = reinterpret_cast<void (*)()>(findFunction(handle, "doriaxEditorStop"));
    if (!start || !stopFunction) {
        failed("its C++ editor part has no doriaxEditorStart and doriaxEditorStop; DORIAX_EDITOR_PLUGIN() defines them");
        stopFunction = nullptr;
        closeLibrary(handle);
        fs::remove(copy, ec);
        clearMarker();
        return;
    }
    library = handle;
    libraryCopy = copy;

    enter();
    const int status = start(&api);
    leave();
    if (status == 2) {
        failed("its C++ editor part was built for a newer editor");
    }
    if (status != 0) {
        if (startError.empty()) failed("its C++ editor part did not start");
        EditorExtension::stop();
        // what did not start is not stopped
        stopFunction = nullptr;
        unloadLibrary();
        return;
    }
    log(LogLevel::Info, "C++ editor part loaded");
}

void editor::NativeExtension::unloadLibrary() {
    if (markerFrames > 0) clearMarker();
    if (!library) return;
    if (stopFunction) {
        enter();
        stopFunction();
        leave();
    }
    closeLibrary(library);
    library = nullptr;
    stopFunction = nullptr;
    std::error_code ec;
    fs::remove(libraryCopy, ec);
    libraryCopy.clear();
}

void editor::NativeExtension::stop() {
    if (build.valid()) {
        if (runner) runner->cancel();
        build.wait();
        build = {};
        runner.reset();
    }
    EditorExtension::stop();
    unloadLibrary();
}

editor::NativeExtension::Build editor::NativeExtension::buildLibrary(std::string plugin, fs::path dir, fs::path projectPath, std::shared_ptr<CommandRunner> runner,
                                                                     LocalBuildSettings settings) {
    Build result;
    const std::string prefix = "[" + plugin + "] ";
    // one spelling of the paths, as "-p ." gives "/project/.", so the
    // generated files and the stamp stay the same whichever opened it
    const auto spelled = [](const fs::path& path) {
        std::error_code ec;
        const fs::path real = fs::weakly_canonical(path, ec);
        return ec ? path.lexically_normal() : real;
    };
    projectPath = spelled(projectPath);
    dir = spelled(dir);
    const fs::path apiDir = projectPath / ".doriax" / "editor-api";
    const fs::path buildDir = projectPath / ".doriax" / "editor-build" / plugin;
    const fs::path cmakeDir = buildDir / "cmake";
    std::error_code ec;
    fs::create_directories(apiDir, ec);
    fs::create_directories(buildDir, ec);

    {
        // plugins build at the same time and share these
        static std::mutex headersMutex;
        std::lock_guard<std::mutex> lock(headersMutex);
        const std::pair<const char*, std::string> headers[] = {
            {"doriax_editor.h", embedded(doriax_editor_api_c, sizeof(doriax_editor_api_c))},
            {"DoriaxEditor.h", embedded(doriax_editor_api_cpp, sizeof(doriax_editor_api_cpp))}};
        for (const auto& [name, text] : headers) {
            std::ifstream current(apiDir / name, std::ios::binary);
            const std::string had((std::istreambuf_iterator<char>(current)), std::istreambuf_iterator<char>());
            if (had != text) FileUtils::writeFileReplacing(apiDir / name, text);
        }
    }

    std::string cmake;
    cmake += "# Generated by the Doriax editor. Do not edit.\n";
    cmake += "cmake_minimum_required(VERSION 3.15)\n";
    cmake += "project(" + plugin + "Editor LANGUAGES C CXX)\n\n";
    cmake += "set(CMAKE_CXX_STANDARD 17)\n";
    cmake += "set(CMAKE_CXX_STANDARD_REQUIRED ON)\n";
    cmake += "set(CMAKE_POSITION_INDEPENDENT_CODE ON)\n";
    cmake += "set(CMAKE_C_VISIBILITY_PRESET hidden)\n";
    cmake += "set(CMAKE_CXX_VISIBILITY_PRESET hidden)\n\n";
    cmake += "set(DORIAX_EDITOR_PART_DIR " + cmakePath(dir) + ")\n";
    // each source by name: a path can hold what a glob reads, as [ or *
    cmake += "add_library(" + std::string(targetName) + " SHARED\n";
    for (const fs::path& source : NativePlugins::listFiles(dir, NativePlugins::getSourceExtensions())) {
        cmake += "    " + cmakePath(dir / source) + "\n";
    }
    cmake += ")\n";
    cmake += "target_include_directories(" + std::string(targetName) + " PRIVATE " + cmakePath(apiDir) + " \"${DORIAX_EDITOR_PART_DIR}\")\n";
    cmake += "set_target_properties(" + std::string(targetName) + " PROPERTIES PREFIX \"\" OUTPUT_NAME \"" + targetName + "\")\n";
    cmake += "# one folder for every generator and configuration\n";
    cmake += "foreach(config \"\" _DEBUG _RELEASE _RELWITHDEBINFO _MINSIZEREL)\n";
    cmake += "    set_target_properties(" + std::string(targetName) + " PROPERTIES\n";
    cmake += "        LIBRARY_OUTPUT_DIRECTORY${config} \"${CMAKE_BINARY_DIR}/out\"\n";
    cmake += "        RUNTIME_OUTPUT_DIRECTORY${config} \"${CMAKE_BINARY_DIR}/out\")\n";
    cmake += "endforeach()\n";
    cmake += "# GCC's unique symbols tie a reloaded build to the first one\n";
    cmake += "if(CMAKE_CXX_COMPILER_ID STREQUAL \"GNU\" AND NOT WIN32 AND NOT APPLE)\n";
    cmake += "    target_compile_options(" + std::string(targetName) + " PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-gnu-unique>)\n";
    cmake += "endif()\n";
    cmake += "# The plugin's own additions to the target\n";
    cmake += "set(DORIAX_EDITOR_TARGET " + std::string(targetName) + ")\n";
    cmake += "if(EXISTS \"${DORIAX_EDITOR_PART_DIR}/" + std::string(NativePlugins::cppBuildFileName) + "\")\n";
    cmake += "    include(\"${DORIAX_EDITOR_PART_DIR}/" + std::string(NativePlugins::cppBuildFileName) + "\")\n";
    cmake += "endif()\n";
    FileUtils::writeIfChanged(buildDir / "CMakeLists.txt", cmake);

    CMakeKit kit;
    kit.cCompiler = settings.cCompiler;
    kit.cxxCompiler = settings.cxxCompiler;
    kit.generator = settings.generator;
    const bool defaultKit = kit.cCompiler.empty() && kit.cxxCompiler.empty() && kit.generator.empty();
    std::string missing = Generator::checkBuildTools(defaultKit, &kit);
    if (!missing.empty() && defaultKit) missing = Generator::checkBuildTools(false, &kit);
    if (!missing.empty()) {
        Out::error(prefix + "Its C++ editor part needs build tools that were not found:\n" + missing);
        return result;
    }

    const auto print = [&prefix](const std::string& line) {
        Out::build(prefix + line);
    };
    // another compiler, or a project moved or copied, starts from an
    // empty build folder: the old one has the paths of the first
    const std::string kitName = kit.generator + "|" + kit.cCompiler + "|" + kit.cxxCompiler + "|"
        + FileUtils::pathToGenericUtf8(buildDir) + "|" + FileUtils::pathToGenericUtf8(dir);
    std::string builtKit;
    {
        std::ifstream in(buildDir / "kit.txt");
        std::getline(in, builtKit);
    }
    if (builtKit != kitName) {
        fs::remove_all(cmakeDir, ec);
        std::ofstream(buildDir / "kit.txt") << kitName << "\n";
    }

    const std::string environment = CommandRunner::msvcEnvPrefix(kit.generator);
    runner->setQuiet(true);
    if (!fs::exists(cmakeDir / "CMakeCache.txt", ec)) {
        std::string configure = Generator::cmakeExecutable() + " ";
        if (!kit.generator.empty()) configure += "-G \"" + kit.generator + "\" ";
        const std::string platform = Generator::getGeneratorPlatform(kit.generator);
        if (!platform.empty()) configure += "-A " + platform + " ";
        if (!kit.cCompiler.empty()) configure += "-DCMAKE_C_COMPILER=\"" + commandPath(fs::u8path(kit.cCompiler)) + "\" ";
        if (!kit.cxxCompiler.empty()) configure += "-DCMAKE_CXX_COMPILER=\"" + commandPath(fs::u8path(kit.cxxCompiler)) + "\" ";
        configure += std::string("-DCMAKE_BUILD_TYPE=") + buildType + " ";
        configure += "-S \"" + commandPath(buildDir) + "\" -B \"" + commandPath(cmakeDir) + "\"";
        if (!runner->run(environment + configure, buildDir, print)) {
            if (!runner->isCancelRequested()) Out::error(prefix + "CMake could not configure its C++ editor part");
            fs::remove(cmakeDir / "CMakeCache.txt", ec);
            return result;
        }
    }

    std::vector<std::string> errors;
    const std::string command = Generator::cmakeExecutable() + " --build \"" + commandPath(cmakeDir) + "\" --config " + buildType
        + " --parallel " + std::to_string(settings.buildJobs > 0 ? settings.buildJobs : Generator::getAutomaticParallelBuildJobs());
    const bool built = runner->run(environment + command, buildDir, [&](const std::string& line) {
        print(line);
        CommandRunner::collectBuildError(line, errors);
    });
    if (!built) {
        if (!runner->isCancelRequested()) {
            for (const std::string& error : errors) Out::error(prefix + error);
        }
        return result;
    }

    result.library = cmakeDir / "out" / (std::string(targetName) + libraryExtension);
    result.success = fs::exists(result.library, ec);
    if (!result.success) Out::error(prefix + "Its C++ editor part built no library");
    return result;
}

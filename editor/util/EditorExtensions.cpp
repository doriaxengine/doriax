// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "EditorExtensions.h"

#include "Project.h"
#include "AppSettings.h"
#include "Out.h"
#include "Theme.h"
#include "util/FileUtils.h"
#include "util/NativePlugins.h"
#include "util/TextEncoding.h"
#include "util/UIUtils.h"
#include "ai/EditorActionExecutor.h"
#include "ai/EditorActionRegistry.h"
#include "ai/HttpClient.h"

#include "imgui.h"
#include "lua.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>

using namespace doriax;

namespace fs = std::filesystem;
using Json = editor::ai::Json;

namespace {

    const char* managerKey = "doriax.editorExtensions";
    const char* extensionKey = "doriax.editorExtension";
    const int maxJsonDepth = 64;

    editor::EditorExtensions* getManager(lua_State* L) {
        lua_getfield(L, LUA_REGISTRYINDEX, managerKey);
        auto* manager = static_cast<editor::EditorExtensions*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        return manager;
    }

    editor::EditorExtensions::Extension* getExtension(lua_State* L) {
        lua_getfield(L, LUA_REGISTRYINDEX, extensionKey);
        auto* extension = static_cast<editor::EditorExtensions::Extension*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        return extension;
    }

    // print()'s text; Lua builds it, as __tostring can raise
    std::string logLine(lua_State* L) {
        const std::string& plugin = getExtension(L)->plugin;
        const int count = lua_gettop(L);
        luaL_Buffer buffer;
        luaL_buffinit(L, &buffer);
        for (int i = 1; i <= count; i++) {
            if (i > 1) luaL_addchar(&buffer, '\t');
            luaL_tolstring(L, i, nullptr);
            luaL_addvalue(&buffer);
        }
        luaL_pushresult(&buffer);
        size_t length = 0;
        const char* text = lua_tolstring(L, -1, &length);
        return "[" + plugin + "] " + std::string(text, length);
    }

    int luaLog(lua_State* L) {
        editor::Out::info(logLine(L));
        return 0;
    }

    int luaWarn(lua_State* L) {
        editor::Out::warning(logLine(L));
        return 0;
    }

    int luaError(lua_State* L) {
        editor::Out::error(logLine(L));
        return 0;
    }

    int luaAddMenuItem(lua_State* L) {
        const char* path = luaL_checkstring(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        if (getManager(L)->isDrawing()) return luaL_error(L, "Editor.addMenuItem can't run while a window draws");
        // "Group/Item", with no empty names
        const size_t length = std::strlen(path);
        if (length == 0 || path[0] == '/' || path[length - 1] == '/' || std::strstr(path, "//")) {
            return luaL_error(L, "Editor.addMenuItem(\"%s\"): every part of the path needs a name", path);
        }
        lua_pushvalue(L, 2);
        const int callback = luaL_ref(L, LUA_REGISTRYINDEX);
        getExtension(L)->menuItems.push_back({path, callback});
        return 0;
    }

    int luaAddWindow(lua_State* L) {
        const char* title = luaL_checkstring(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        const bool open = lua_toboolean(L, 3) != 0;
        if (getManager(L)->isDrawing()) return luaL_error(L, "Editor.addWindow can't run while a window draws");
        lua_pushvalue(L, 2);
        const int callback = luaL_ref(L, LUA_REGISTRYINDEX);
        auto& windows = getExtension(L)->windows;
        for (auto& window : windows) {
            if (window.title == title) {
                luaL_unref(L, LUA_REGISTRYINDEX, window.callback);
                window.callback = callback;
                window.open = window.open || open;
                window.error.clear();
                return 0;
            }
        }
        windows.push_back({title, callback, open, ""});
        return 0;
    }

    const char* eventNames[] = {
        "fileCreated", "fileChanged", "fileDeleted", "fileRenamed",
        "sceneOpened", "sceneSaved", "sceneClosed", "playStarted", "playStopped",
        "beforeExport", "afterExport", "projectClosed"
    };

    // Editor.on(event, callback)
    int luaOn(lua_State* L) {
        const char* event = luaL_checkstring(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        const auto known = std::find_if(std::begin(eventNames), std::end(eventNames),
            [event](const char* name) { return std::strcmp(name, event) == 0; });
        if (known == std::end(eventNames)) {
            return luaL_error(L, "Editor.on(\"%s\"): no event with this name", event);
        }
        lua_pushvalue(L, 2);
        const int callback = luaL_ref(L, LUA_REGISTRYINDEX);
        getExtension(L)->handlers.push_back({event, callback});
        return 0;
    }

    // Editor.run(command, callback, options): its id
    int luaRun(lua_State* L) {
        // a shell command, or a program and its arguments
        const bool list = lua_istable(L, 1);
        const char* command = list ? "" : luaL_checkstring(L, 1);
        const lua_Integer count = list ? static_cast<lua_Integer>(lua_rawlen(L, 1)) : 0;
        if (list && count == 0) return luaL_error(L, "Editor.run: the list needs a program");
        for (lua_Integer i = 1; i <= count; i++) {
            size_t length = 0;
            const bool text = lua_rawgeti(L, 1, i) == LUA_TSTRING;
            if (!text || std::strlen(lua_tolstring(L, -1, &length)) != length) {
                return luaL_error(L, "Editor.run: item %d of the list must be a string, with no zero byte", static_cast<int>(i));
            }
            lua_pop(L, 1);
        }
        luaL_checktype(L, 2, LUA_TFUNCTION);
        const bool options = !lua_isnoneornil(L, 3);
        if (options) luaL_checktype(L, 3, LUA_TTABLE);
        lua_settop(L, 3);
        for (const char* field : {"folder", "onLine"}) {
            if (options) lua_getfield(L, 3, field);
            else lua_pushnil(L);
        }
        if (!lua_isnil(L, 4) && lua_type(L, 4) != LUA_TSTRING) return luaL_error(L, "Editor.run: folder must be a string");
        if (!lua_isnil(L, 5) && !lua_isfunction(L, 5)) return luaL_error(L, "Editor.run: onLine must be a function");
        // C++ objects end before a Lua error unwinds this function
        {
            editor::EditorExtensions* manager = getManager(L);
            editor::Project* project = manager->getProject();
            fs::path folder = project ? project->getProjectPath() : fs::path();
            std::error_code ec;
            if (lua_isstring(L, 4)) folder /= fs::u8path(lua_tostring(L, 4));
            if (lua_isnil(L, 4) || fs::is_directory(folder, ec)) {
                int lineCallback = 0;
                if (lua_isfunction(L, 5)) {
                    lua_pushvalue(L, 5);
                    lineCallback = luaL_ref(L, LUA_REGISTRYINDEX);
                }
                lua_pushvalue(L, 2);
                const int callback = luaL_ref(L, LUA_REGISTRYINDEX);
                std::vector<std::string> program;
                for (lua_Integer i = 1; i <= count; i++) {
                    lua_rawgeti(L, 1, i);
                    program.push_back(lua_tostring(L, -1));
                    lua_pop(L, 1);
                }
                lua_pushinteger(L, manager->startRun(*getExtension(L), command, program, folder, callback, lineCallback));
                return 1;
            }
        }
        return luaL_error(L, "Editor.run: no folder \"%s\"", lua_tostring(L, 4));
    }

    // Editor.cancel(id): whether the program was still running
    int luaCancel(lua_State* L) {
        const lua_Integer id = luaL_checkinteger(L, 1);
        lua_pushboolean(L, getManager(L)->cancelRun(*getExtension(L), static_cast<int>(id)));
        return 1;
    }

    int setWindowOpen(lua_State* L, bool open) {
        const char* title = luaL_checkstring(L, 1);
        for (auto& window : getExtension(L)->windows) {
            if (window.title == title) {
                window.open = open;
                lua_pushboolean(L, 1);
                return 1;
            }
        }
        lua_pushboolean(L, 0);
        return 1;
    }

    int luaOpenWindow(lua_State* L) {
        return setWindowOpen(L, true);
    }

    int luaCloseWindow(lua_State* L) {
        return setWindowOpen(L, false);
    }

    int luaPluginName(lua_State* L) {
        lua_pushstring(L, getExtension(L)->plugin.c_str());
        return 1;
    }

    int luaPluginPath(lua_State* L) {
        lua_pushstring(L, editor::FileUtils::pathToGenericUtf8(getExtension(L)->dir.parent_path()).c_str());
        return 1;
    }

    int luaProjectPath(lua_State* L) {
        editor::Project* project = getManager(L)->getProject();
        lua_pushstring(L, project ? editor::FileUtils::pathToGenericUtf8(project->getProjectPath()).c_str() : "");
        return 1;
    }

    void pushJson(lua_State* L, const Json& value, int depth) {
        if (depth > maxJsonDepth || !lua_checkstack(L, 4)) {
            lua_pushnil(L);
            return;
        }
        if (value.is_object()) {
            lua_createtable(L, 0, static_cast<int>(value.size()));
            for (auto it = value.begin(); it != value.end(); ++it) {
                pushJson(L, it.value(), depth + 1);
                lua_setfield(L, -2, it.key().c_str());
            }
        } else if (value.is_array()) {
            lua_createtable(L, static_cast<int>(value.size()), 0);
            lua_Integer index = 1;
            for (const Json& item : value) {
                pushJson(L, item, depth + 1);
                lua_rawseti(L, -2, index++);
            }
        } else if (value.is_boolean()) {
            lua_pushboolean(L, value.get<bool>());
        } else if (value.is_number_integer()) {
            lua_pushinteger(L, static_cast<lua_Integer>(value.get<long long>()));
        } else if (value.is_number()) {
            lua_pushnumber(L, value.get<double>());
        } else if (value.is_string()) {
            const std::string& text = value.get_ref<const std::string&>();
            lua_pushlstring(L, text.data(), text.size());
        } else {
            lua_pushnil(L);
        }
    }

    // A table with keys 1 to n is an array, any other one an object
    bool toJson(lua_State* L, int index, int depth, Json& out, std::string& error) {
        index = lua_absindex(L, index);
        switch (lua_type(L, index)) {
            case LUA_TNIL: out = nullptr; return true;
            case LUA_TBOOLEAN: out = lua_toboolean(L, index) != 0; return true;
            case LUA_TNUMBER:
                if (lua_isinteger(L, index)) out = static_cast<long long>(lua_tointeger(L, index));
                else out = static_cast<double>(lua_tonumber(L, index));
                return true;
            case LUA_TSTRING: {
                size_t length = 0;
                const char* text = lua_tolstring(L, index, &length);
                out = std::string(text, length);
                return true;
            }
            case LUA_TTABLE: {
                if (depth > maxJsonDepth || !lua_checkstack(L, 4)) {
                    error = "the table is nested too deep";
                    return false;
                }
                const lua_Unsigned length = lua_rawlen(L, index);
                size_t count = 0;
                bool array = true;
                lua_pushnil(L);
                while (lua_next(L, index) != 0) {
                    count++;
                    if (!lua_isinteger(L, -2) || lua_tointeger(L, -2) < 1 || static_cast<lua_Unsigned>(lua_tointeger(L, -2)) > length) array = false;
                    lua_pop(L, 1);
                }
                out = (array && count > 0) ? Json::array() : Json::object();
                if (array && count > 0) {
                    for (lua_Unsigned i = 1; i <= length; i++) {
                        lua_rawgeti(L, index, static_cast<lua_Integer>(i));
                        Json item;
                        const bool converted = toJson(L, -1, depth + 1, item, error);
                        lua_pop(L, 1);
                        if (!converted) return false;
                        out.push_back(std::move(item));
                    }
                    return true;
                }
                lua_pushnil(L);
                while (lua_next(L, index) != 0) {
                    std::string key;
                    if (lua_type(L, -2) == LUA_TSTRING) {
                        size_t length = 0;
                        const char* text = lua_tolstring(L, -2, &length);
                        key.assign(text, length);
                    } else if (lua_isinteger(L, -2)) {
                        key = std::to_string(lua_tointeger(L, -2));
                    } else {
                        lua_pop(L, 2);
                        error = "table keys must be strings or integers";
                        return false;
                    }
                    Json item;
                    const bool converted = toJson(L, -1, depth + 1, item, error);
                    lua_pop(L, 1);
                    if (!converted) {
                        lua_pop(L, 1);
                        return false;
                    }
                    out[key] = std::move(item);
                }
                return true;
            }
            default:
                error = std::string("a ") + luaL_typename(L, index) + " can't go to the editor";
                return false;
        }
    }

    // An empty table is {}, which the tool's schema can tell is []
    void fixEmptyArrays(Json& value, const Json& schema, int depth) {
        if (depth > maxJsonDepth || !schema.is_object()) return;
        if (value.is_object() && value.empty() && schema.value("type", Json()) == "array") {
            value = Json::array();
        } else if (value.is_object()) {
            const auto properties = schema.find("properties");
            if (properties == schema.end() || !properties->is_object()) return;
            for (auto it = value.begin(); it != value.end(); ++it) {
                const auto property = properties->find(it.key());
                if (property != properties->end()) fixEmptyArrays(it.value(), *property, depth + 1);
            }
        } else if (value.is_array()) {
            const auto items = schema.find("items");
            if (items == schema.end()) return;
            for (Json& item : value) fixEmptyArrays(item, *items, depth + 1);
        }
    }

    // Editor.call(tool, args): data and message, or nil and message
    int luaCall(lua_State* L) {
        const char* name = luaL_checkstring(L, 1);
        bool busy = false;
        // C++ objects end before a Lua error unwinds this function
        {
            std::string error;
            Json arguments = Json::object();
            if (!lua_isnoneornil(L, 2)) {
                if (!lua_istable(L, 2) || !toJson(L, 2, 0, arguments, error)) {
                    if (error.empty()) error = "the arguments must be a table";
                } else if (!arguments.is_object()) {
                    error = "the arguments must be a table of named values";
                } else {
                    fixEmptyArrays(arguments, editor::ai::EditorActionRegistry::getTool(name).parameters, 0);
                }
            }
            editor::EditorExtensions* manager = getManager(L);
            editor::Project* project = manager->getProject();
            if (error.empty() && !project) {
                error = "no project is open";
            }
            if (error.empty()) {
                if (editor::ai::EditorActionExecutor::mustWait(project, name, arguments)) {
                    busy = true;
                } else {
                    const std::string source = "Plugin " + getExtension(L)->plugin;
                    editor::ai::HttpClient httpClient;
                    editor::ai::EditorActionExecutor executor(project, manager->getResourcesWindow(), &httpClient);
                    const editor::ai::ActionResult result = executor.execute(name, arguments);
                    if (result.success && !editor::ai::EditorActionRegistry::isReadOnly(name)) {
                        editor::Out::info(source + ": " + name);
                    }
                    editor::ai::EditorActionExecutor::logFailure(result, source);
                    if (!lua_checkstack(L, 2)) {
                        error = "out of Lua stack";
                    } else if (result.success) {
                        pushJson(L, result.data, 0);
                        lua_pushlstring(L, result.message.data(), result.message.size());
                        return 2;
                    } else {
                        lua_pushnil(L);
                        lua_pushlstring(L, result.message.data(), result.message.size());
                        return 2;
                    }
                }
            }
            if (!busy) {
                // what luaL_error would raise, with the caller's line first
                luaL_where(L, 1);
                lua_pushfstring(L, "Editor.call(\"%s\"): %s", name, error.c_str());
                lua_concat(L, 2);
            }
        }
        if (busy) {
            lua_pushnil(L);
            lua_pushstring(L, "the editor is saving, building or starting Play: call again later");
            return 2;
        }
        return lua_error(L);
    }

    // Editor.tools(): what Editor.call takes
    int luaTools(lua_State* L) {
        const std::vector<editor::ai::ToolDefinition> tools = editor::ai::EditorActionRegistry::tools();
        lua_createtable(L, static_cast<int>(tools.size()), 0);
        lua_Integer index = 1;
        for (const editor::ai::ToolDefinition& tool : tools) {
            lua_createtable(L, 0, 4);
            lua_pushstring(L, tool.name.c_str());
            lua_setfield(L, -2, "name");
            lua_pushstring(L, tool.description.c_str());
            lua_setfield(L, -2, "description");
            lua_pushboolean(L, !tool.readOnly);
            lua_setfield(L, -2, "changes");
            pushJson(L, tool.parameters, 0);
            lua_setfield(L, -2, "parameters");
            lua_rawseti(L, -2, index++);
        }
        return 1;
    }

    void checkDrawing(lua_State* L) {
        if (!getManager(L)->isDrawing()) luaL_error(L, "UI functions run only while a window draws");
    }

    int uiText(lua_State* L) {
        checkDrawing(L);
        size_t length = 0;
        const char* text = luaL_checklstring(L, 1, &length);
        ImGui::TextUnformatted(text, text + length);
        return 0;
    }

    int uiTextWrapped(lua_State* L) {
        checkDrawing(L);
        ImGui::TextWrapped("%s", luaL_checkstring(L, 1));
        return 0;
    }

    int uiTextDisabled(lua_State* L) {
        checkDrawing(L);
        ImGui::TextDisabled("%s", luaL_checkstring(L, 1));
        return 0;
    }

    int uiSeparator(lua_State* L) {
        checkDrawing(L);
        ImGui::Separator();
        return 0;
    }

    int uiSameLine(lua_State* L) {
        checkDrawing(L);
        ImGui::SameLine();
        return 0;
    }

    int uiSpacing(lua_State* L) {
        checkDrawing(L);
        ImGui::Spacing();
        return 0;
    }

    int uiButton(lua_State* L) {
        checkDrawing(L);
        lua_pushboolean(L, ImGui::Button(luaL_checkstring(L, 1)));
        return 1;
    }

    int uiCollapsingHeader(lua_State* L) {
        checkDrawing(L);
        const ImGuiTreeNodeFlags flags = lua_toboolean(L, 2) ? ImGuiTreeNodeFlags_DefaultOpen : 0;
        lua_pushboolean(L, ImGui::CollapsingHeader(luaL_checkstring(L, 1), flags));
        return 1;
    }

    // Widgets that edit a value return it, then whether it changed this frame
    int uiCheckbox(lua_State* L) {
        checkDrawing(L);
        bool value = lua_toboolean(L, 2) != 0;
        const bool changed = ImGui::Checkbox(luaL_checkstring(L, 1), &value);
        lua_pushboolean(L, value);
        lua_pushboolean(L, changed);
        return 2;
    }

    int uiInputText(lua_State* L) {
        checkDrawing(L);
        const char* label = luaL_checkstring(L, 1);
        size_t length = 0;
        const char* text = luaL_optlstring(L, 2, "", &length);
        char buffer[4096];
        const size_t copied = std::min(length, sizeof(buffer) - 1);
        std::memcpy(buffer, text, copied);
        buffer[copied] = '\0';
        const bool changed = ImGui::InputText(label, buffer, sizeof(buffer));
        lua_pushstring(L, buffer);
        lua_pushboolean(L, changed);
        return 2;
    }

    int uiInputFloat(lua_State* L) {
        checkDrawing(L);
        float value = static_cast<float>(luaL_optnumber(L, 2, 0));
        const bool changed = editor::UIUtils::inputFloat(luaL_checkstring(L, 1), &value);
        lua_pushnumber(L, value);
        lua_pushboolean(L, changed);
        return 2;
    }

    int uiInputInt(lua_State* L) {
        checkDrawing(L);
        int value = static_cast<int>(luaL_optinteger(L, 2, 0));
        const bool changed = editor::UIUtils::inputInt(luaL_checkstring(L, 1), &value);
        lua_pushinteger(L, value);
        lua_pushboolean(L, changed);
        return 2;
    }

    int uiSliderFloat(lua_State* L) {
        checkDrawing(L);
        float value = static_cast<float>(luaL_optnumber(L, 2, 0));
        const float minValue = static_cast<float>(luaL_optnumber(L, 3, 0));
        const float maxValue = static_cast<float>(luaL_optnumber(L, 4, 1));
        const bool changed = editor::UIUtils::sliderFloat(luaL_checkstring(L, 1), &value, minValue, maxValue);
        lua_pushnumber(L, value);
        lua_pushboolean(L, changed);
        return 2;
    }

    // UI.combo(label, index, items): index starts at 1, as Lua lists do
    int uiCombo(lua_State* L) {
        checkDrawing(L);
        const char* label = luaL_checkstring(L, 1);
        int index = static_cast<int>(luaL_optinteger(L, 2, 1)) - 1;
        luaL_checktype(L, 3, LUA_TTABLE);
        // the texts first, in Lua, as __tostring can raise
        const lua_Unsigned length = lua_rawlen(L, 3);
        lua_createtable(L, static_cast<int>(std::min<lua_Unsigned>(length, 1024)), 0);
        const int texts = lua_gettop(L);
        for (lua_Unsigned i = 1; i <= length; i++) {
            lua_rawgeti(L, 3, static_cast<lua_Integer>(i));
            luaL_tolstring(L, -1, nullptr);
            lua_rawseti(L, texts, static_cast<lua_Integer>(i));
            lua_pop(L, 1);
        }
        std::vector<std::string> items;
        for (lua_Unsigned i = 1; i <= length; i++) {
            lua_rawgeti(L, texts, static_cast<lua_Integer>(i));
            size_t textLength = 0;
            const char* text = lua_tolstring(L, -1, &textLength);
            items.emplace_back(text, textLength);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        bool changed = false;
        const char* preview = (index >= 0 && index < static_cast<int>(items.size())) ? items[index].c_str() : "";
        if (ImGui::BeginCombo(label, preview)) {
            for (int i = 0; i < static_cast<int>(items.size()); i++) {
                ImGui::PushID(i);
                if (ImGui::Selectable(items[i].c_str(), i == index)) {
                    changed = (i != index);
                    index = i;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        lua_pushinteger(L, index + 1);
        lua_pushboolean(L, changed);
        return 2;
    }

    int traceback(lua_State* L) {
        const char* message = lua_tostring(L, 1);
        luaL_traceback(L, L, message ? message : "error", 1);
        return 1;
    }

    const luaL_Reg editorFunctions[] = {
        {"addMenuItem", luaAddMenuItem},
        {"addWindow", luaAddWindow},
        {"on", luaOn},
        {"openWindow", luaOpenWindow},
        {"closeWindow", luaCloseWindow},
        {"call", luaCall},
        {"run", luaRun},
        {"cancel", luaCancel},
        {"tools", luaTools},
        {"log", luaLog},
        {"warn", luaWarn},
        {"error", luaError},
        {"pluginName", luaPluginName},
        {"pluginPath", luaPluginPath},
        {"projectPath", luaProjectPath},
        {nullptr, nullptr}
    };

    const luaL_Reg uiFunctions[] = {
        {"text", uiText},
        {"textWrapped", uiTextWrapped},
        {"textDisabled", uiTextDisabled},
        {"separator", uiSeparator},
        {"sameLine", uiSameLine},
        {"spacing", uiSpacing},
        {"button", uiButton},
        {"collapsingHeader", uiCollapsingHeader},
        {"checkbox", uiCheckbox},
        {"inputText", uiInputText},
        {"inputFloat", uiInputFloat},
        {"inputInt", uiInputInt},
        {"sliderFloat", uiSliderFloat},
        {"combo", uiCombo},
        {nullptr, nullptr}
    };

    // A menu path as nested submenus
    editor::PlatformMenuItem& submenu(std::vector<editor::PlatformMenuItem>& items, const std::string& label) {
        for (auto& item : items) {
            if (item.type == editor::PlatformMenuItemType::Submenu && item.label == label) return item;
        }
        editor::PlatformMenuItem item;
        item.type = editor::PlatformMenuItemType::Submenu;
        item.label = label;
        items.push_back(item);
        return items.back();
    }

}

editor::EditorExtensions::~EditorExtensions() {
    unload();
}

editor::Project* editor::EditorExtensions::getProject() const {
    return project;
}

editor::ResourcesWindow* editor::EditorExtensions::getResourcesWindow() const {
    return resourcesWindow;
}

bool editor::EditorExtensions::isDrawing() const {
    return drawing;
}

void editor::EditorExtensions::reload() {
    reloadRequested = true;
}

std::vector<std::string> editor::EditorExtensions::takeTrustRequest() {
    if (trustAsked || untrustedPlugins.empty()) return {};
    trustAsked = true;
    return untrustedPlugins;
}

void editor::EditorExtensions::post(const std::string& event, const std::vector<std::string>& args) {
    std::lock_guard<std::mutex> lock(eventsMutex);
    events.push_back({event, args});
}

void editor::EditorExtensions::run(const std::string& event, const std::vector<std::string>& args) {
    dispatch({event, args});
}

void editor::EditorExtensions::closeProject() {
    // what the project did last, then its end
    dispatchPending();
    updateRuns();
    run("projectClosed");
    unload();
    loadedProjectPath.clear();
}

void editor::EditorExtensions::dispatch(const Event& event) {
    for (auto& extension : extensions) {
        // a handler can add others
        const std::vector<Handler> handlers = extension->handlers;
        for (const Handler& handler : handlers) {
            if (handler.event == event.name) runCallback(*extension, handler.callback, event.args);
        }
    }
}

void editor::EditorExtensions::dispatchPending() {
    std::vector<Event> pending;
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        pending.swap(events);
    }
    for (const Event& event : pending) {
        dispatch(event);
    }
}

int editor::EditorExtensions::startRun(Extension& extension, const std::string& command, const std::vector<std::string>& program,
                                       const fs::path& folder, int callback, int lineCallback) {
    auto run = std::make_unique<Run>();
    Run* state = run.get();
    run->id = ++extension.lastRun;
    run->callback = callback;
    run->lineCallback = lineCallback;
    // whole, with its empty lines
    run->runner.setRawOutput(true);
    run->runner.setQuiet(true);
    run->thread = std::thread([state, command, program, folder]() {
        const auto read = [state](const std::string& text) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->pending += text;
        };
        if (program.empty()) state->runner.run(command, folder, read);
        else state->runner.runProgram(program, folder, read);
        std::lock_guard<std::mutex> lock(state->mutex);
        state->done = true;
    });
    extension.runs.push_back(std::move(run));
    return state->id;
}

bool editor::EditorExtensions::cancelRun(Extension& extension, int id) {
    for (auto& run : extension.runs) {
        if (run->id != id || run->cancelled) continue;
        // updateRuns() takes it away, without its function
        run->cancelled = true;
        run->runner.cancel();
        return true;
    }
    return false;
}

void editor::EditorExtensions::stopRuns(Extension& extension) {
    for (auto& run : extension.runs) {
        run->runner.cancel();
    }
    for (auto& run : extension.runs) {
        run->thread.join();
    }
    extension.runs.clear();
}

void editor::EditorExtensions::updateRuns() {
    for (auto& extension : extensions) {
        // a function can start or cancel others
        for (size_t i = 0; i < extension->runs.size(); i++) {
            Run* run = extension->runs[i].get();
            bool done = false;
            {
                std::lock_guard<std::mutex> lock(run->mutex);
                run->output += run->pending;
                run->pending.clear();
                done = run->done;
            }
            // whole lines, and at the end what is left
            while (run->lineCallback && !run->cancelled) {
                size_t end = run->output.find('\n', run->lineStart);
                if (end == std::string::npos) {
                    if (!done || run->lineStart == run->output.size()) break;
                    end = run->output.size();
                }
                std::string line = run->output.substr(run->lineStart, end - run->lineStart);
                run->lineStart = std::min(end + 1, run->output.size());
                if (!line.empty() && line.back() == '\r') line.pop_back();
                runCallback(*extension, run->lineCallback, {TextEncoding::consoleToUtf8(line)});
            }
            if (!done) continue;

            // out of the list first: its function can't cancel it
            std::unique_ptr<Run> finished = std::move(extension->runs[i]);
            extension->runs.erase(extension->runs.begin() + i--);
            finished->thread.join();
            if (!finished->cancelled) {
                runCallback(*extension, finished->callback, {TextEncoding::consoleToUtf8(finished->output)}, finished->runner.getExitCode());
            }
            if (extension->state) {
                luaL_unref(extension->state, LUA_REGISTRYINDEX, finished->callback);
                if (finished->lineCallback) luaL_unref(extension->state, LUA_REGISTRYINDEX, finished->lineCallback);
            }
        }
    }
}

void editor::EditorExtensions::updateFiles(const fs::path& projectPath, double now) {
    const bool wanted = std::any_of(extensions.begin(), extensions.end(), [](const auto& extension) {
        return std::any_of(extension->handlers.begin(), extension->handlers.end(),
            [](const Handler& handler) { return handler.event.compare(0, 4, "file") == 0; });
    });

    if (filesScan.valid()) {
        if (filesScan.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        FileScan scan = filesScan.get();
        if (wanted) {
            files = std::move(scan.files);
            // a failed one gave the last snapshot back, to try again
            if (scan.complete) {
                filesKnown = true;
                std::lock_guard<std::mutex> lock(eventsMutex);
                events.insert(events.end(), scan.events.begin(), scan.events.end());
            }
        }
    }

    if (!wanted) {
        files.clear();
        filesKnown = false;
    } else if (now >= nextFilesScan) {
        nextFilesScan = now + 1.0;
        filesScan = std::async(std::launch::async, scanFiles, projectPath, std::move(files), filesKnown);
    }
}

void editor::EditorExtensions::stopFiles() {
    if (filesScan.valid()) filesScan.wait();
    filesScan = {};
    files.clear();
    filesKnown = false;
}

editor::EditorExtensions::FileScan editor::EditorExtensions::scanFiles(const fs::path& projectPath, std::map<std::string, fs::file_time_type> previous, bool known) {
    FileScan scan;
    const std::string root = FileUtils::pathToGenericUtf8(projectPath / "");
    // an unreadable folder or file keeps what it had
    const auto keep = [&](const std::string& prefix, bool folder) {
        for (auto it = previous.lower_bound(prefix); it != previous.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it) {
            if (folder || it->first == prefix) scan.files.insert(*it);
        }
    };
    std::vector<fs::path> folders = {projectPath};
    while (!folders.empty()) {
        const fs::path folder = folders.back();
        folders.pop_back();
        const std::string prefix = FileUtils::pathToGenericUtf8(folder / "").substr(root.size());
        std::error_code ec;
        fs::directory_iterator it(folder, ec);
        for (fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
            // hidden ones too, such as .doriax and .git
            const fs::path name = it->path().filename();
            if (!name.native().empty() && name.native()[0] == '.') continue;
            const std::string path = prefix + FileUtils::pathToGenericUtf8(name);
            std::error_code fileEc;
            if (it->is_directory(fileEc) && !it->is_symlink(fileEc)) {
                folders.push_back(it->path());
                continue;
            }
            const bool regular = it->is_regular_file(fileEc);
            const fs::file_time_type time = regular ? it->last_write_time(fileEc) : fs::file_time_type();
            // one deleted while listing is gone
            if (fileEc) {
                if (fileEc != std::errc::no_such_file_or_directory) keep(path, false);
            } else if (regular) {
                scan.files.emplace(path, time);
            }
        }
        if (ec) {
            if (folder == projectPath) {
                scan.files = std::move(previous);
                scan.complete = false;
                return scan;
            }
            keep(prefix, true);
        }
    }
    if (!known) return scan;

    // gone ones by write time, which a rename keeps
    std::multimap<fs::file_time_type, std::string> deleted;
    for (const auto& [path, time] : previous) {
        if (!scan.files.count(path)) deleted.emplace(time, path);
    }
    // and the name or the folder
    const auto renamed = [](const std::string& from, const std::string& to) {
        const size_t fromName = from.rfind('/') + 1;
        const size_t toName = to.rfind('/') + 1;
        return from.compare(fromName, std::string::npos, to, toName, std::string::npos) == 0 ||
            (fromName == toName && from.compare(0, fromName, to, 0, toName) == 0);
    };
    // each new path's one possible source, and each source's count
    std::vector<std::pair<std::string, std::string>> created;
    std::map<std::string, int> destinations;
    for (const auto& [path, time] : scan.files) {
        const auto old = previous.find(path);
        if (old != previous.end()) {
            if (old->second != time) scan.events.push_back({"fileChanged", {path}});
            continue;
        }
        std::string source;
        int sources = 0;
        const auto [first, last] = deleted.equal_range(time);
        for (auto candidate = first; candidate != last; ++candidate) {
            if (renamed(candidate->second, path)) {
                source = candidate->second;
                sources++;
                destinations[candidate->second]++;
            }
        }
        created.push_back({path, sources == 1 ? source : std::string()});
    }
    // a rename when each side has only the other
    std::set<std::string> moved;
    for (const auto& [path, source] : created) {
        if (!source.empty() && destinations[source] == 1) {
            scan.events.push_back({"fileRenamed", {source, path}});
            moved.insert(source);
        } else {
            scan.events.push_back({"fileCreated", {path}});
        }
    }
    for (const auto& [time, path] : deleted) {
        if (!moved.count(path)) scan.events.push_back({"fileDeleted", {path}});
    }
    return scan;
}

void editor::EditorExtensions::update(Project* project, ResourcesWindow* resourcesWindow) {
    this->project = project;
    this->resourcesWindow = resourcesWindow;

    const fs::path projectPath = project ? project->getProjectPath() : fs::path();
    // never under a running game, which would get a second copy
    if (modulesStale && !(project && project->isAnyScenePlaying())) {
        LuaBinding::clearLoadedProjectModules();
        modulesStale = false;
    }
    // another editor may have changed them
    if (projectPath != loadedProjectPath) {
        AppSettings::loadTrustedProjects();
        AppSettings::loadPluginLibrary();
    }
    const std::set<std::string> disabled = project ? project->getDisabledPlugins() : std::set<std::string>();
    const std::map<std::string, std::string> library = project ? project->getLibraryPlugins() : std::map<std::string, std::string>();
    const std::vector<fs::path> libraryFolders = AppSettings::getPluginLibraryFolders();
    const bool trusted = AppSettings::isTrustedProject(projectPath);
    if (reloadRequested || projectPath != loadedProjectPath || disabled != loadedDisabledPlugins || library != loadedLibraryPlugins
            || libraryFolders != loadedLibraryFolders || trusted != loadedTrusted) {
        reloadRequested = false;
        // the same project keeps its windows open
        std::map<std::string, std::set<std::string>> openWindows;
        if (projectPath == loadedProjectPath) {
            for (const auto& extension : extensions) {
                for (const Window& window : extension->windows) {
                    if (window.open) openWindows[extension->plugin].insert(window.title);
                }
            }
            // turned off by the user, so not asked again
            if (loadedTrusted && !trusted) trustAsked = true;
        } else {
            trustAsked = false;
        }
        unload();
        modulesStale = true;
        loadedProjectPath = projectPath;
        loadedDisabledPlugins = disabled;
        loadedLibraryPlugins = library;
        loadedLibraryFolders = libraryFolders;
        loadedTrusted = trusted;
        if (!projectPath.empty()) load(openWindows);
        return;
    }

    dispatchPending();
    updateRuns();

    const double now = ImGui::GetTime();
    updateFiles(projectPath, now);

    // An edited script restarts its plugin, checked once a second
    if (now < nextScriptsCheck) return;
    nextScriptsCheck = now + 1.0;
    for (auto& extension : extensions) {
        if (getScriptsTime(extension->dir) == extension->scriptsTime) continue;
        stop(*extension);
        start(*extension);
        Out::info("[" + extension->plugin + "] Editor scripts reloaded");
    }
}

void editor::EditorExtensions::load(const std::map<std::string, std::set<std::string>>& openWindows) {
    // what happened before they run
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        events.clear();
    }
    const std::vector<NativePluginInfo> plugins = NativePlugins::select(NativePlugins::scan(loadedProjectPath, loadedLibraryFolders),
        loadedDisabledPlugins, loadedLibraryPlugins);
    for (const NativePluginInfo& plugin : plugins) {
        // the editor runs scripts too, to read their properties
        if (plugin.hasLua && plugin.error.empty()) {
            LuaBinding::addModuleRoot(plugin.name, FileUtils::pathToUtf8(plugin.getLuaDir()));
        }
        if (!plugin.hasEditor) continue;
        if (!plugin.error.empty()) {
            Out::warning("Plugin " + plugin.name + " is left out of the editor: " + NativePlugins::descriptorName + " " + plugin.error);
            continue;
        }
        // a project's Lua waits for trust; the library's is the user's own
        if (!loadedTrusted && !plugin.library) {
            untrustedPlugins.push_back(plugin.name);
            continue;
        }
        auto extension = std::make_unique<Extension>();
        extension->plugin = plugin.name;
        extension->dir = plugin.getEditorDir();
        // open before the reload; start() opens them again by title
        const auto open = openWindows.find(plugin.name);
        if (open != openWindows.end()) {
            for (const std::string& title : open->second) extension->windows.push_back({title, 0, true, ""});
        }
        start(*extension);
        extensions.push_back(std::move(extension));
    }
}

void editor::EditorExtensions::unload() {
    stopFiles();
    for (auto& extension : extensions) {
        stop(*extension);
    }
    extensions.clear();
    untrustedPlugins.clear();
    LuaBinding::clearModuleRoots();
}

void editor::EditorExtensions::start(Extension& extension) {
    extension.scriptsTime = getScriptsTime(extension.dir);
    const fs::path script = extension.dir / NativePlugins::editorScriptName;
    std::ifstream in(script, std::ios::binary);
    if (!in) {
        // its windows wait for the script, showing why
        const std::string error = "Plugin " + extension.plugin + ": can't read " + NativePlugins::editorDirName + "/" + NativePlugins::editorScriptName;
        Out::error(error);
        for (Window& window : extension.windows) window.error = error;
        return;
    }
    const std::string code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    // windows stay open across reloads
    std::set<std::string> openWindows;
    for (const Window& window : extension.windows) {
        if (window.open) openWindows.insert(window.title);
    }
    extension.menuItems.clear();
    extension.windows.clear();
    extension.handlers.clear();

    lua_State* L = luaL_newstate();
    if (!L) {
        Out::error("Plugin " + extension.plugin + ": could not create its Lua state");
        return;
    }
    extension.state = L;
    luaL_openlibs(L);

    lua_pushlightuserdata(L, this);
    lua_setfield(L, LUA_REGISTRYINDEX, managerKey);
    lua_pushlightuserdata(L, &extension);
    lua_setfield(L, LUA_REGISTRYINDEX, extensionKey);

    // require() finds the other scripts of the folder
    const std::string dir = FileUtils::pathToGenericUtf8(extension.dir);
    lua_getglobal(L, "package");
    lua_pushstring(L, (dir + "/?.lua;" + dir + "/?/init.lua").c_str());
    lua_setfield(L, -2, "path");
    lua_pop(L, 1);

    luaL_newlib(L, editorFunctions);
    lua_setglobal(L, "Editor");
    luaL_newlib(L, uiFunctions);
    lua_setglobal(L, "UI");
    lua_pushcfunction(L, luaLog);
    lua_setglobal(L, "print");

    const std::string chunkName = "@" + extension.plugin + "/" + NativePlugins::editorDirName + "/" + NativePlugins::editorScriptName;

    lua_pushcfunction(L, traceback);
    const int handler = lua_gettop(L);
    int status = luaL_loadbufferx(L, code.data(), code.size(), chunkName.c_str(), "t");
    if (status == LUA_OK) {
        status = lua_pcall(L, 0, 0, handler);
    }
    if (status != LUA_OK) {
        const char* message = lua_tostring(L, -1);
        Out::error("Plugin " + extension.plugin + ": " + (message ? message : "error"));
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    for (Window& window : extension.windows) {
        if (openWindows.count(window.title)) window.open = true;
    }
}

void editor::EditorExtensions::stop(Extension& extension) {
    stopRuns(extension);
    if (extension.state) {
        lua_close(extension.state);
        extension.state = nullptr;
    }
    extension.menuItems.clear();
    extension.handlers.clear();
    for (Window& window : extension.windows) {
        window.callback = 0;
    }
}

std::string editor::EditorExtensions::runCallback(Extension& extension, int callback, const std::vector<std::string>& args, std::optional<int> number) {
    lua_State* L = extension.state;
    if (!L || !lua_checkstack(L, 4 + static_cast<int>(args.size()))) return "no Lua state";

    lua_pushcfunction(L, traceback);
    const int handler = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, callback);
    for (const std::string& arg : args) {
        lua_pushlstring(L, arg.data(), arg.size());
    }
    if (number) lua_pushinteger(L, *number);
    std::string error;
    if (lua_pcall(L, static_cast<int>(args.size()) + (number ? 1 : 0), 0, handler) != LUA_OK) {
        const char* message = lua_tostring(L, -1);
        error = message ? message : "error";
        lua_pop(L, 1);
        Out::error("Plugin " + extension.plugin + ": " + error);
    }
    lua_pop(L, 1);
    return error;
}

fs::file_time_type editor::EditorExtensions::getScriptsTime(const fs::path& dir) {
    // not zero: libstdc++ file times are negative, from 2174
    fs::file_time_type newest = fs::file_time_type::min();
    for (const fs::path& file : NativePlugins::listFiles(dir, {".lua"})) {
        std::error_code ec;
        const fs::file_time_type time = fs::last_write_time(dir / file, ec);
        if (!ec && time > newest) newest = time;
    }
    return newest;
}

editor::PlatformMenuItem editor::EditorExtensions::buildMenu(uint32_t commandId) const {
    PlatformMenuItem menu;
    menu.type = PlatformMenuItemType::Submenu;
    menu.label = "Plugins";

    auto command = [&](const std::string& label, const std::string& payload, bool checked) {
        PlatformMenuItem item;
        item.label = label;
        item.command.id = commandId;
        item.command.payload = payload;
        item.checked = checked;
        return item;
    };

    // library tools run in an untrusted project too
    if (!untrustedPlugins.empty()) {
        menu.children.push_back(command("Run Editor Extensions...", "trust", false));
        bool items = false;
        for (const auto& extension : extensions) {
            if (!extension->menuItems.empty()) items = true;
        }
        if (items) {
            PlatformMenuItem separator;
            separator.type = PlatformMenuItemType::Separator;
            menu.children.push_back(separator);
        }
    }

    for (size_t e = 0; e < extensions.size(); e++) {
        const Extension& extension = *extensions[e];
        for (size_t i = 0; i < extension.menuItems.size(); i++) {
            std::vector<PlatformMenuItem>* items = &menu.children;
            std::string path = extension.menuItems[i].path;
            size_t slash;
            while ((slash = path.find('/')) != std::string::npos) {
                items = &submenu(*items, path.substr(0, slash)).children;
                path = path.substr(slash + 1);
            }
            items->push_back(command(path, "item\n" + extension.plugin + "\n" + std::to_string(i), false));
        }
    }

    // a check item per window, by plugin
    bool windows = false;
    for (const auto& extension : extensions) {
        if (!extension->windows.empty()) windows = true;
    }
    if (windows) {
        if (!menu.children.empty()) {
            PlatformMenuItem separator;
            separator.type = PlatformMenuItemType::Separator;
            menu.children.push_back(separator);
        }
        for (const auto& extension : extensions) {
            for (size_t w = 0; w < extension->windows.size(); w++) {
                const Window& window = extension->windows[w];
                menu.children.push_back(command(window.title, "window\n" + extension->plugin + "\n" + std::to_string(w), window.open));
            }
        }
    }

    return menu;
}

void editor::EditorExtensions::runCommand(const std::string& payload) {
    if (payload == "trust") {
        // asked again on the next frame
        trustAsked = false;
        return;
    }

    const size_t first = payload.find('\n');
    const size_t second = (first == std::string::npos) ? std::string::npos : payload.find('\n', first + 1);
    if (second == std::string::npos) return;
    const std::string kind = payload.substr(0, first);
    const std::string plugin = payload.substr(first + 1, second - first - 1);
    const size_t index = std::strtoul(payload.c_str() + second + 1, nullptr, 10);

    for (auto& extension : extensions) {
        if (extension->plugin != plugin) continue;
        if (kind == "item" && index < extension->menuItems.size()) {
            runCallback(*extension, extension->menuItems[index].callback);
        } else if (kind == "window" && index < extension->windows.size()) {
            extension->windows[index].open = !extension->windows[index].open;
        }
        return;
    }
}

void editor::EditorExtensions::drawWindows() {
    int cascade = 0;
    for (auto& extension : extensions) {
        for (size_t w = 0; w < extension->windows.size(); w++) {
            if (!extension->windows[w].open) continue;
            const std::string title = extension->windows[w].title;
            // the id keeps plugins apart and docking across reloads
            const std::string name = title + "###plugin:" + extension->plugin + ":" + title;
            // the first time, each one a step from the last
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            const float step = Theme::dpi(28.0f) * static_cast<float>(cascade++ % 8);
            ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.3f + step,
                                           viewport->WorkPos.y + viewport->WorkSize.y * 0.2f + step), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(Theme::dpi(360.0f), Theme::dpi(280.0f)), ImGuiCond_FirstUseEver);
            bool open = true;
            if (ImGui::Begin(name.c_str(), &open)) {
                ImGui::PushID(name.c_str());
                Window& window = extension->windows[w];
                if (window.error.empty() && window.callback && extension->state) {
                    drawing = true;
                    const std::string error = runCallback(*extension, window.callback);
                    drawing = false;
                    extension->windows[w].error = error;
                } else if (!window.error.empty()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                    ImGui::TextWrapped("%s", window.error.c_str());
                    ImGui::PopStyleColor();
                    ImGui::TextDisabled("Fix the script; it reloads when saved.");
                }
                ImGui::PopID();
            }
            ImGui::End();
            extension->windows[w].open = open && extension->windows[w].open;
        }
    }
}

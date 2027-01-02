// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "LuaExtension.h"

#include "ExtensionManager.h"
#include "ExtensionGizmo.h"
#include "ExtensionUI.h"
#include "Project.h"
#include "util/FileUtils.h"
#include "util/NativePlugins.h"
#include "ai/EditorActionRegistry.h"

#include "lua.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

using namespace doriax;

namespace fs = std::filesystem;
using Json = editor::ai::Json;
using LogLevel = editor::EditorExtension::LogLevel;

namespace {

    const char* extensionKey = "doriax.editorExtension";
    const int maxJsonDepth = 64;

    editor::LuaExtension* getExtension(lua_State* L) {
        lua_getfield(L, LUA_REGISTRYINDEX, extensionKey);
        auto* extension = static_cast<editor::LuaExtension*>(lua_touserdata(L, -1));
        lua_pop(L, 1);
        return extension;
    }

    struct LuaFunction {
        // the state's main thread: a coroutine the call came from can go
        lua_State* L;
        int ref;
        std::shared_ptr<bool> open;

        LuaFunction(lua_State* from, int index) : open(getExtension(from)->getOpen()) {
            lua_rawgeti(from, LUA_REGISTRYINDEX, LUA_RIDX_MAINTHREAD);
            L = lua_tothread(from, -1);
            lua_pop(from, 1);
            lua_pushvalue(from, index);
            ref = luaL_ref(from, LUA_REGISTRYINDEX);
        }
        ~LuaFunction() {
            // nothing to give back to a closed state
            if (*open) luaL_unref(L, LUA_REGISTRYINDEX, ref);
        }
        LuaFunction(const LuaFunction&) = delete;
        LuaFunction& operator=(const LuaFunction&) = delete;
    };

    // Leaves print()'s text on the stack; Lua builds it, as __tostring can raise
    void pushLogLine(lua_State* L) {
        const int count = lua_gettop(L);
        luaL_Buffer buffer;
        luaL_buffinit(L, &buffer);
        for (int i = 1; i <= count; i++) {
            if (i > 1) luaL_addchar(&buffer, '\t');
            luaL_tolstring(L, i, nullptr);
            luaL_addvalue(&buffer);
        }
        luaL_pushresult(&buffer);
    }

    int log(lua_State* L, LogLevel level) {
        pushLogLine(L);
        size_t length = 0;
        const char* text = lua_tolstring(L, -1, &length);
        getExtension(L)->log(level, std::string(text, length));
        return 0;
    }

    int luaLog(lua_State* L) {
        return log(L, LogLevel::Info);
    }

    int luaWarn(lua_State* L) {
        return log(L, LogLevel::Warning);
    }

    int luaError(lua_State* L) {
        return log(L, LogLevel::Error);
    }

    // Raises the text pushError() left. Called with no C++ object
    // alive: a Lua error leaves the function without ending them
    int raise(lua_State* L, bool failed) {
        return failed ? lua_error(L) : 0;
    }

    bool pushError(lua_State* L, const std::string& error) {
        if (error.empty()) return false;
        lua_pushlstring(L, error.data(), error.size());
        return true;
    }

    int luaAddMenuItem(lua_State* L) {
        const char* path = luaL_checkstring(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        const bool options = !lua_isnoneornil(L, 3);
        if (options) luaL_checktype(L, 3, LUA_TTABLE);
        lua_settop(L, 3);
        if (options) lua_getfield(L, 3, "shortcut");
        else lua_pushnil(L);
        if (!lua_isnil(L, 4) && lua_type(L, 4) != LUA_TSTRING) return luaL_error(L, "Editor.addMenuItem: shortcut must be a string");
        const char* shortcut = lua_isnil(L, 4) ? "" : lua_tostring(L, 4);
        bool failed = false;
        {
            editor::LuaExtension* extension = getExtension(L);
            const auto function = std::make_shared<LuaFunction>(L, 2);
            failed = pushError(L, extension->addMenuItem(path, [extension, function]() {
                extension->callFunction(function->ref);
            }, shortcut));
        }
        return raise(L, failed);
    }

    int luaAddMenuSeparator(lua_State* L) {
        const char* path = luaL_optstring(L, 1, "");
        bool failed = false;
        {
            failed = pushError(L, getExtension(L)->addMenuSeparator(path));
        }
        return raise(L, failed);
    }

    int luaAddWindow(lua_State* L) {
        const char* title = luaL_checkstring(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        const bool open = lua_toboolean(L, 3) != 0;
        bool failed = false;
        {
            editor::LuaExtension* extension = getExtension(L);
            const auto function = std::make_shared<LuaFunction>(L, 2);
            failed = pushError(L, extension->addWindow(title, [extension, function]() {
                extension->callFunction(function->ref);
            }, open));
        }
        return raise(L, failed);
    }

    int luaOn(lua_State* L) {
        const char* event = luaL_checkstring(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        bool failed = false;
        {
            editor::LuaExtension* extension = getExtension(L);
            const auto function = std::make_shared<LuaFunction>(L, 2);
            failed = pushError(L, extension->on(event, [extension, function](const std::vector<std::string>& args) {
                extension->lastError.clear();
                std::string answer;
                extension->callFunction(function->ref, [&args](lua_State* L) {
                    if (!lua_checkstack(L, static_cast<int>(args.size()))) return 0;
                    for (const std::string& arg : args) lua_pushlstring(L, arg.data(), arg.size());
                    return static_cast<int>(args.size());
                }, &answer);
                // an error stops an export too; it is in the Output window already
                return extension->lastError.empty() ? answer : std::string("its error is above");
            }));
        }
        return raise(L, failed);
    }

    int luaAddGizmo(lua_State* L) {
        luaL_checktype(L, 1, LUA_TFUNCTION);
        editor::LuaExtension* extension = getExtension(L);
        const auto function = std::make_shared<LuaFunction>(L, 1);
        extension->addGizmo([extension, function](const editor::EditorExtension::GizmoView& view) {
            extension->callFunction(function->ref, [&view](lua_State* L) {
                lua_createtable(L, 0, 4);
                lua_pushinteger(L, view.sceneId);
                lua_setfield(L, -2, "sceneId");
                lua_pushlstring(L, view.path.data(), view.path.size());
                lua_setfield(L, -2, "path");
                lua_pushstring(L, view.type.c_str());
                lua_setfield(L, -2, "type");
                lua_createtable(L, static_cast<int>(view.selected.size()), 0);
                for (size_t i = 0; i < view.selected.size(); i++) {
                    lua_pushinteger(L, view.selected[i]);
                    lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
                }
                lua_setfield(L, -2, "selected");
                return 1;
            });
        });
        return 0;
    }

    void pushContext(lua_State* L, const editor::EditorExtension::Context& context) {
        lua_createtable(L, 0, 3);
        lua_pushinteger(L, context.sceneId);
        lua_setfield(L, -2, "sceneId");
        lua_createtable(L, static_cast<int>(context.entities.size()), 0);
        for (size_t i = 0; i < context.entities.size(); i++) {
            lua_pushinteger(L, context.entities[i]);
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(L, -2, "entities");
        lua_createtable(L, static_cast<int>(context.files.size()), 0);
        for (size_t i = 0; i < context.files.size(); i++) {
            lua_pushlstring(L, context.files[i].data(), context.files[i].size());
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(L, -2, "files");
    }

    int luaAddContextItem(lua_State* L) {
        const char* menu = luaL_checkstring(L, 1);
        const char* path = luaL_checkstring(L, 2);
        luaL_checktype(L, 3, LUA_TFUNCTION);
        bool failed = false;
        {
            editor::LuaExtension* extension = getExtension(L);
            const auto function = std::make_shared<LuaFunction>(L, 3);
            failed = pushError(L, extension->addContextItem(menu, path, [extension, function](const editor::EditorExtension::Context& context) {
                extension->callFunction(function->ref, [&context](lua_State* L) {
                    pushContext(L, context);
                    return 1;
                });
            }));
        }
        return raise(L, failed);
    }

    int luaAddInspector(lua_State* L) {
        const char* title = luaL_checkstring(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        const bool options = !lua_isnoneornil(L, 3);
        if (options) luaL_checktype(L, 3, LUA_TTABLE);
        lua_settop(L, 3);
        int count = 0;
        if (options && lua_getfield(L, 3, "components") != LUA_TNIL) {
            luaL_checktype(L, 4, LUA_TTABLE);
            count = static_cast<int>(lua_rawlen(L, 4));
            luaL_checkstack(L, count + 4, "too many components");
            for (int i = 1; i <= count; i++) {
                if (lua_rawgeti(L, 4, i) != LUA_TSTRING) return luaL_error(L, "Editor.addInspector: components is a list of names");
            }
        }
        bool failed = false;
        {
            std::vector<std::string> components;
            for (int i = 0; i < count; i++) components.push_back(lua_tostring(L, 5 + i));
            editor::LuaExtension* extension = getExtension(L);
            const auto function = std::make_shared<LuaFunction>(L, 2);
            failed = pushError(L, extension->addInspector(title, components, [extension, function](const editor::EditorExtension::Context& context) {
                extension->callFunction(function->ref, [&context](lua_State* L) {
                    pushContext(L, context);
                    return 1;
                });
            }));
        }
        return raise(L, failed);
    }

    int luaAddToolbarButton(lua_State* L) {
        const char* label = luaL_checkstring(L, 1);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        const char* tooltip = luaL_optstring(L, 3, "");
        bool failed = false;
        {
            editor::LuaExtension* extension = getExtension(L);
            const auto function = std::make_shared<LuaFunction>(L, 2);
            failed = pushError(L, extension->addToolbarButton(label, tooltip, [extension, function](const editor::EditorExtension::Context& context) {
                extension->callFunction(function->ref, [&context](lua_State* L) {
                    pushContext(L, context);
                    return 1;
                });
            }));
        }
        return raise(L, failed);
    }

    int luaAddAssetType(lua_State* L) {
        luaL_checktype(L, 1, LUA_TTABLE);
        lua_settop(L, 1);
        // 2 name, 3 extensions, 4 icon, 5 version, 6 open, 7 import, 8 drop
        for (const char* field : {"name", "extensions", "icon", "version", "open", "import", "drop"}) lua_getfield(L, 1, field);
        if (lua_type(L, 2) != LUA_TSTRING) return luaL_error(L, "Editor.addAssetType: name is a text");
        if (!lua_isnil(L, 4) && lua_type(L, 4) != LUA_TSTRING) return luaL_error(L, "Editor.addAssetType: icon is a text");
        if (!lua_isnil(L, 5) && !lua_isstring(L, 5)) return luaL_error(L, "Editor.addAssetType: version is a text or a number");
        const char* functions[] = {"open", "import", "drop"};
        for (int i = 0; i < 3; i++) {
            if (!lua_isnil(L, 6 + i) && !lua_isfunction(L, 6 + i)) return luaL_error(L, "Editor.addAssetType: %s is a function", functions[i]);
        }
        // the extensions from 9
        int count = 1;
        if (lua_istable(L, 3)) {
            count = static_cast<int>(lua_rawlen(L, 3));
            luaL_checkstack(L, count + 4, "too many extensions");
            for (int i = 1; i <= count; i++) {
                if (lua_rawgeti(L, 3, i) != LUA_TSTRING) return luaL_error(L, "Editor.addAssetType: extensions is a list of texts, as \".txt\"");
            }
        } else if (lua_type(L, 3) == LUA_TSTRING) {
            lua_pushvalue(L, 3);
        } else {
            return luaL_error(L, "Editor.addAssetType: extensions is a text or a list of texts, as \".txt\"");
        }
        if (!lua_isnil(L, 5)) lua_tostring(L, 5);
        // read with no C++ object alive, as its __index can raise
        lua_getfield(L, 1, "shipSource");
        const bool shipSource = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        bool failed = false;
        {
            editor::EditorExtension::AssetType type;
            type.name = lua_tostring(L, 2);
            type.shipSource = shipSource;
            for (int i = 0; i < count; i++) type.extensions.push_back(lua_tostring(L, 9 + i));
            if (lua_isstring(L, 4)) type.icon = lua_tostring(L, 4);
            if (!lua_isnil(L, 5)) type.version = lua_tostring(L, 5);
            editor::LuaExtension* extension = getExtension(L);
            if (lua_isfunction(L, 6)) {
                const auto function = std::make_shared<LuaFunction>(L, 6);
                type.open = [extension, function](const std::string& path) {
                    extension->callFunction(function->ref, {path});
                };
            }
            if (lua_isfunction(L, 7)) {
                const auto function = std::make_shared<LuaFunction>(L, 7);
                type.importFile = [extension, function](const std::string& path, const std::string& output, const std::string& asset) {
                    extension->lastError.clear();
                    std::string answer;
                    extension->callFunction(function->ref, [&](lua_State* L) {
                        if (!lua_checkstack(L, 3)) return 0;
                        lua_pushlstring(L, path.data(), path.size());
                        lua_pushlstring(L, output.data(), output.size());
                        lua_pushlstring(L, asset.data(), asset.size());
                        return 3;
                    }, &answer, "it returned false");
                    return extension->lastError.empty() ? answer : std::string("its error is above");
                };
            }
            if (lua_isfunction(L, 8)) {
                const auto function = std::make_shared<LuaFunction>(L, 8);
                type.drop = [extension, function](const std::string& path, const editor::EditorExtension::AssetDrop& drop) {
                    extension->callFunction(function->ref, [&](lua_State* L) {
                        if (!lua_checkstack(L, 4)) return 0;
                        lua_pushlstring(L, path.data(), path.size());
                        lua_createtable(L, 0, 5);
                        lua_pushinteger(L, drop.sceneId);
                        lua_setfield(L, -2, "sceneId");
                        lua_pushstring(L, drop.sceneType.c_str());
                        lua_setfield(L, -2, "sceneType");
                        lua_createtable(L, 0, 3);
                        lua_pushnumber(L, drop.x);
                        lua_setfield(L, -2, "x");
                        lua_pushnumber(L, drop.y);
                        lua_setfield(L, -2, "y");
                        lua_pushnumber(L, drop.z);
                        lua_setfield(L, -2, "z");
                        lua_setfield(L, -2, "position");
                        if (drop.entity) {
                            lua_pushinteger(L, drop.entity);
                            lua_setfield(L, -2, "entity");
                        }
                        lua_pushlstring(L, drop.asset.data(), drop.asset.size());
                        lua_setfield(L, -2, "asset");
                        return 2;
                    });
                };
            }
            failed = pushError(L, extension->addAssetType(std::move(type)));
        }
        return raise(L, failed);
    }

    int luaSetThumbnail(lua_State* L) {
        const char* path = luaL_checkstring(L, 1);
        const char* image = luaL_optstring(L, 2, "");
        bool failed = false;
        {
            failed = pushError(L, getExtension(L)->setThumbnail(path, image));
        }
        return raise(L, failed);
    }

    // a field that is a text or a list of texts, pushed from the top
    int pushTexts(lua_State* L, int table, const char* field, const char* function) {
        const int type = lua_getfield(L, table, field);
        if (type == LUA_TNIL) {
            lua_pop(L, 1);
            return 0;
        }
        if (type == LUA_TSTRING) return 1;
        if (type != LUA_TTABLE) return luaL_error(L, "%s: %s is a text or a list of texts", function, field);
        const int list = lua_gettop(L);
        const int count = static_cast<int>(lua_rawlen(L, list));
        luaL_checkstack(L, count + 4, "too many texts");
        for (int i = 1; i <= count; i++) {
            if (lua_rawgeti(L, list, i) != LUA_TSTRING) return luaL_error(L, "%s: %s is a list of texts", function, field);
        }
        lua_remove(L, list);
        return count;
    }

    std::vector<std::string> takeTexts(lua_State* L, int first, int count) {
        std::vector<std::string> texts;
        for (int i = 0; i < count; i++) texts.push_back(lua_tostring(L, first + i));
        return texts;
    }

    int luaAddLanguage(lua_State* L) {
        luaL_checktype(L, 1, LUA_TTABLE);
        lua_settop(L, 1);
        const char* function = "Editor.addLanguage";
        // 2 name, 3 lineComment, 4 quotes, then the lists
        for (const char* field : {"name", "lineComment", "quotes"}) {
            const int type = lua_getfield(L, 1, field);
            if (type != LUA_TNIL && type != LUA_TSTRING) return luaL_error(L, "%s: %s is a text", function, field);
        }
        if (!lua_isstring(L, 2)) return luaL_error(L, "%s: name is a text", function);
        const int extensions = lua_gettop(L) + 1;
        const int extensionCount = pushTexts(L, 1, "extensions", function);
        const int keywords = lua_gettop(L) + 1;
        const int keywordCount = pushTexts(L, 1, "keywords", function);
        const int types = lua_gettop(L) + 1;
        const int typeCount = pushTexts(L, 1, "types", function);
        const int block = lua_gettop(L) + 1;
        const int blockCount = pushTexts(L, 1, "blockComment", function);
        if (blockCount != 0 && blockCount != 2) return luaL_error(L, "%s: blockComment is a start and an end, as {\"/*\", \"*/\"}", function);
        const int longStrings = lua_gettop(L) + 1;
        const int longStringCount = pushTexts(L, 1, "longStrings", function);
        bool failed = false;
        {
            editor::EditorExtension::Language language;
            language.name = lua_tostring(L, 2);
            if (lua_isstring(L, 3)) language.lineComment = lua_tostring(L, 3);
            if (lua_isstring(L, 4)) language.quotes = lua_tostring(L, 4);
            language.extensions = takeTexts(L, extensions, extensionCount);
            language.keywords = takeTexts(L, keywords, keywordCount);
            language.types = takeTexts(L, types, typeCount);
            if (blockCount == 2) {
                language.blockCommentStart = lua_tostring(L, block);
                language.blockCommentEnd = lua_tostring(L, block + 1);
            }
            language.longStrings = takeTexts(L, longStrings, longStringCount);
            failed = pushError(L, getExtension(L)->addLanguage(std::move(language)));
        }
        return raise(L, failed);
    }

    int luaAddScriptType(lua_State* L) {
        luaL_checktype(L, 1, LUA_TTABLE);
        lua_settop(L, 1);
        const char* function = "Editor.addScriptType";
        // 2 name, 3 template, 4 target, then the extensions
        for (const char* field : {"name", "template", "target"}) {
            const int type = lua_getfield(L, 1, field);
            if (type != LUA_TNIL && type != LUA_TSTRING) return luaL_error(L, "%s: %s is a text", function, field);
        }
        if (!lua_isstring(L, 2)) return luaL_error(L, "%s: name is a text", function);
        const int extensions = lua_gettop(L) + 1;
        const int extensionCount = pushTexts(L, 1, "extensions", function);
        bool failed = false;
        {
            editor::EditorExtension::ScriptType type;
            type.name = lua_tostring(L, 2);
            if (lua_isstring(L, 3)) type.templateText = lua_tostring(L, 3);
            if (lua_isstring(L, 4)) type.target = lua_tostring(L, 4);
            type.extensions = takeTexts(L, extensions, extensionCount);
            failed = pushError(L, getExtension(L)->addScriptType(std::move(type)));
        }
        return raise(L, failed);
    }

    int luaScriptOutputPath(lua_State* L) {
        lua_pushstring(L, getExtension(L)->getScriptOutputPath().c_str());
        return 1;
    }

    int luaSetScriptSource(lua_State* L) {
        const char* script = luaL_checkstring(L, 1);
        const char* source = luaL_optstring(L, 2, "");
        bool failed = false;
        {
            failed = pushError(L, getExtension(L)->setScriptSource(script, source));
        }
        return raise(L, failed);
    }

    int luaExcludeFromExport(lua_State* L) {
        lua_settop(L, 1);
        int count = 1;
        if (lua_istable(L, 1)) {
            count = static_cast<int>(lua_rawlen(L, 1));
            luaL_checkstack(L, count + 2, "too many patterns");
            for (int i = 1; i <= count; i++) {
                if (lua_rawgeti(L, 1, i) != LUA_TSTRING) return luaL_error(L, "Editor.excludeFromExport: a list of texts, as {\"*.ts\", \"tsconfig.json\"}");
            }
        } else {
            luaL_checktype(L, 1, LUA_TSTRING);
            lua_pushvalue(L, 1);
        }
        bool failed = false;
        {
            failed = pushError(L, getExtension(L)->excludeFromExport(takeTexts(L, 2, count)));
        }
        return raise(L, failed);
    }

    bool checkUserScope(lua_State* L, int index) {
        static const char* const scopes[] = {"project", "user", nullptr};
        return luaL_checkoption(L, index, "project", scopes) == 1;
    }

    void pushJson(lua_State* L, const Json& value, int depth);
    bool toJson(lua_State* L, int index, int depth, Json& out, std::string& error);

    int luaGetSetting(lua_State* L) {
        const char* name = luaL_checkstring(L, 1);
        const bool user = checkUserScope(L, 3);
        lua_settop(L, 2);
        bool found = false;
        {
            const Json value = getExtension(L)->getSetting(name, user);
            found = !value.is_null();
            if (found) pushJson(L, value, 0);
        }
        if (!found) lua_pushvalue(L, 2);
        return 1;
    }

    int luaSetSetting(lua_State* L) {
        const char* name = luaL_checkstring(L, 1);
        luaL_checkany(L, 2);
        const bool user = checkUserScope(L, 3);
        bool failed = false;
        {
            std::string error;
            Json value;
            if (!toJson(L, 2, 0, value, error)) error = "Editor.setSetting: " + error;
            else error = getExtension(L)->setSetting(name, value, user);
            failed = pushError(L, error);
        }
        return raise(L, failed);
    }

    // the size of the list with a program, 0 for a command
    lua_Integer checkProgram(lua_State* L, const char* function) {
        if (!lua_istable(L, 1)) {
            luaL_checkstring(L, 1);
            return 0;
        }
        const lua_Integer count = static_cast<lua_Integer>(lua_rawlen(L, 1));
        if (count == 0) return luaL_error(L, "%s: the list needs a program", function);
        for (lua_Integer i = 1; i <= count; i++) {
            size_t length = 0;
            const bool text = lua_rawgeti(L, 1, i) == LUA_TSTRING;
            if (!text || std::strlen(lua_tolstring(L, -1, &length)) != length) {
                return luaL_error(L, "%s: item %d of the list must be a string, with no zero byte", function, static_cast<int>(i));
            }
            lua_pop(L, 1);
        }
        return count;
    }

    std::vector<std::string> readProgram(lua_State* L, lua_Integer count) {
        std::vector<std::string> program;
        for (lua_Integer i = 1; i <= count; i++) {
            // the options' __index may have changed the list since
            lua_rawgeti(L, 1, i);
            const char* text = lua_tostring(L, -1);
            program.push_back(text ? text : "");
            lua_pop(L, 1);
        }
        return program;
    }

    int luaRun(lua_State* L) {
        const lua_Integer count = checkProgram(L, "Editor.run");
        const char* command = count > 0 ? "" : lua_tostring(L, 1);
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
        {
            editor::LuaExtension* extension = getExtension(L);
            fs::path folder;
            if (extension->getRunFolder(lua_isstring(L, 4) ? lua_tostring(L, 4) : "", folder)) {
                const std::vector<std::string> program = readProgram(L, count);
                const auto done = std::make_shared<LuaFunction>(L, 2);
                std::function<void(const std::string&)> line;
                if (lua_isfunction(L, 5)) {
                    const auto function = std::make_shared<LuaFunction>(L, 5);
                    line = [extension, function](const std::string& text) {
                        extension->callFunction(function->ref, {text});
                    };
                }
                lua_pushinteger(L, extension->run(command, program, folder, [extension, done](const std::string& output, int code) {
                    extension->callFunction(done->ref, {output}, code);
                }, line));
                return 1;
            }
        }
        return luaL_error(L, "Editor.run: no folder \"%s\"", lua_tostring(L, 4));
    }

    int luaRunSync(lua_State* L) {
        const lua_Integer count = checkProgram(L, "Editor.runSync");
        const char* command = count > 0 ? "" : lua_tostring(L, 1);
        const bool options = !lua_isnoneornil(L, 2);
        if (options) luaL_checktype(L, 2, LUA_TTABLE);
        lua_settop(L, 2);
        if (options) lua_getfield(L, 2, "folder");
        else lua_pushnil(L);
        if (!lua_isnil(L, 3) && lua_type(L, 3) != LUA_TSTRING) return luaL_error(L, "Editor.runSync: folder must be a string");
        {
            editor::LuaExtension* extension = getExtension(L);
            fs::path folder;
            if (extension->getRunFolder(lua_isstring(L, 3) ? lua_tostring(L, 3) : "", folder)) {
                std::string output;
                const int code = extension->getManager().runSync(command, readProgram(L, count), folder, output);
                lua_pushlstring(L, output.data(), output.size());
                lua_pushinteger(L, code);
                return 2;
            }
        }
        return luaL_error(L, "Editor.runSync: no folder \"%s\"", lua_tostring(L, 3));
    }

    int luaStopPlay(lua_State* L) {
        const char* reason = luaL_optstring(L, 1, "");
        lua_pushboolean(L, getExtension(L)->stopPlay(reason));
        return 1;
    }

    int luaCancel(lua_State* L) {
        const lua_Integer id = luaL_checkinteger(L, 1);
        lua_pushboolean(L, getExtension(L)->cancel(static_cast<int>(id)));
        return 1;
    }

    int luaOpenWindow(lua_State* L) {
        lua_pushboolean(L, getExtension(L)->setWindowOpen(luaL_checkstring(L, 1), true));
        return 1;
    }

    int luaCloseWindow(lua_State* L) {
        lua_pushboolean(L, getExtension(L)->setWindowOpen(luaL_checkstring(L, 1), false));
        return 1;
    }

    int luaPluginName(lua_State* L) {
        lua_pushstring(L, getExtension(L)->getPlugin().c_str());
        return 1;
    }

    int luaPluginPath(lua_State* L) {
        lua_pushstring(L, editor::FileUtils::pathToGenericUtf8(getExtension(L)->getDir().parent_path()).c_str());
        return 1;
    }

    int luaProjectPath(lua_State* L) {
        editor::Project* project = getExtension(L)->getManager().getProject();
        lua_pushstring(L, project ? editor::FileUtils::pathToGenericUtf8(project->getProjectPath()).c_str() : "");
        return 1;
    }

    int luaIsHeadless(lua_State* L) {
        lua_pushboolean(L, getExtension(L)->getManager().isHeadless());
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

    int luaCall(lua_State* L) {
        const char* name = luaL_checkstring(L, 1);
        bool busy = false;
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
            if (error.empty()) {
                editor::ai::ActionResult result;
                const editor::EditorExtension::CallState state = getExtension(L)->call(name, arguments, result);
                if (state == editor::EditorExtension::CallState::NoProject) {
                    error = "no project is open";
                } else if (state == editor::EditorExtension::CallState::Busy) {
                    busy = true;
                } else if (!lua_checkstack(L, 2)) {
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

    int luaTools(lua_State* L) {
        const std::vector<editor::ai::ToolDefinition> tools = editor::ai::EditorActionRegistry::tools();
        lua_createtable(L, static_cast<int>(tools.size()), 0);
        lua_Integer index = 1;
        for (const editor::ai::ToolDefinition& tool : tools) {
            lua_createtable(L, 0, 5);
            lua_pushstring(L, tool.name.c_str());
            lua_setfield(L, -2, "name");
            lua_pushstring(L, tool.description.c_str());
            lua_setfield(L, -2, "description");
            lua_pushboolean(L, !tool.readOnly);
            lua_setfield(L, -2, "changes");
            lua_pushstring(L, tool.undo.c_str());
            lua_setfield(L, -2, "undo");
            pushJson(L, tool.parameters, 0);
            lua_setfield(L, -2, "parameters");
            lua_rawseti(L, -2, index++);
        }
        return 1;
    }

    void checkDrawing(lua_State* L) {
        if (!getExtension(L)->getManager().isDrawing()) luaL_error(L, "UI functions run only while a window draws");
    }

    int uiText(lua_State* L) {
        checkDrawing(L);
        size_t length = 0;
        const char* text = luaL_checklstring(L, 1, &length);
        editor::ExtensionUI::text(std::string(text, length));
        return 0;
    }

    int uiTextWrapped(lua_State* L) {
        checkDrawing(L);
        editor::ExtensionUI::textWrapped(luaL_checkstring(L, 1));
        return 0;
    }

    int uiTextDisabled(lua_State* L) {
        checkDrawing(L);
        editor::ExtensionUI::textDisabled(luaL_checkstring(L, 1));
        return 0;
    }

    int uiSeparator(lua_State* L) {
        checkDrawing(L);
        editor::ExtensionUI::separator();
        return 0;
    }

    int uiSameLine(lua_State* L) {
        checkDrawing(L);
        editor::ExtensionUI::sameLine();
        return 0;
    }

    int uiSpacing(lua_State* L) {
        checkDrawing(L);
        editor::ExtensionUI::spacing();
        return 0;
    }

    int uiButton(lua_State* L) {
        checkDrawing(L);
        lua_pushboolean(L, editor::ExtensionUI::button(luaL_checkstring(L, 1)));
        return 1;
    }

    int uiCollapsingHeader(lua_State* L) {
        checkDrawing(L);
        lua_pushboolean(L, editor::ExtensionUI::collapsingHeader(luaL_checkstring(L, 1), lua_toboolean(L, 2) != 0));
        return 1;
    }

    int uiCheckbox(lua_State* L) {
        checkDrawing(L);
        bool value = lua_toboolean(L, 2) != 0;
        const bool changed = editor::ExtensionUI::checkbox(luaL_checkstring(L, 1), value);
        lua_pushboolean(L, value);
        lua_pushboolean(L, changed);
        return 2;
    }

    int uiInputText(lua_State* L) {
        checkDrawing(L);
        const char* label = luaL_checkstring(L, 1);
        size_t length = 0;
        const char* text = luaL_optlstring(L, 2, "", &length);
        std::string value(text, length);
        const bool changed = editor::ExtensionUI::inputText(label, value);
        lua_pushlstring(L, value.data(), value.size());
        lua_pushboolean(L, changed);
        return 2;
    }

    int uiInputPath(lua_State* L) {
        checkDrawing(L);
        const char* label = luaL_checkstring(L, 1);
        size_t length = 0;
        const char* text = luaL_optlstring(L, 2, "", &length);
        const bool folder = lua_toboolean(L, 3) != 0;
        bool changed = false;
        {
            std::string value(text, length);
            changed = editor::ExtensionUI::inputPath(label, value, folder);
            lua_pushlstring(L, value.data(), value.size());
        }
        lua_pushboolean(L, changed);
        return 2;
    }

    int uiInputFloat(lua_State* L) {
        checkDrawing(L);
        float value = static_cast<float>(luaL_optnumber(L, 2, 0));
        const bool changed = editor::ExtensionUI::inputFloat(luaL_checkstring(L, 1), value);
        lua_pushnumber(L, value);
        lua_pushboolean(L, changed);
        return 2;
    }

    int uiInputInt(lua_State* L) {
        checkDrawing(L);
        int value = static_cast<int>(luaL_optinteger(L, 2, 0));
        const bool changed = editor::ExtensionUI::inputInt(luaL_checkstring(L, 1), value);
        lua_pushinteger(L, value);
        lua_pushboolean(L, changed);
        return 2;
    }

    int uiSliderFloat(lua_State* L) {
        checkDrawing(L);
        float value = static_cast<float>(luaL_optnumber(L, 2, 0));
        const float minValue = static_cast<float>(luaL_optnumber(L, 3, 0));
        const float maxValue = static_cast<float>(luaL_optnumber(L, 4, 1));
        const bool changed = editor::ExtensionUI::sliderFloat(luaL_checkstring(L, 1), value, minValue, maxValue);
        lua_pushnumber(L, value);
        lua_pushboolean(L, changed);
        return 2;
    }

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
        const bool changed = editor::ExtensionUI::combo(label, index, items);
        lua_pushinteger(L, index + 1);
        lua_pushboolean(L, changed);
        return 2;
    }

    void checkGizmo(lua_State* L) {
        if (!editor::ExtensionGizmo::isDrawing()) luaL_error(L, "Gizmo functions run only while a gizmo draws");
    }

    bool getNumber(lua_State* L, int table, const char* name, int place, float& value) {
        if (lua_getfield(L, table, name) == LUA_TNIL) {
            lua_pop(L, 1);
            lua_geti(L, table, place);
        }
        const bool found = lua_type(L, -1) == LUA_TNUMBER;
        if (found) value = static_cast<float>(lua_tonumber(L, -1));
        lua_pop(L, 1);
        return found;
    }

    Vector3 checkPosition(lua_State* L, int index) {
        luaL_checktype(L, index, LUA_TTABLE);
        Vector3 position(0, 0, 0);
        if (!getNumber(L, index, "x", 1, position.x) || !getNumber(L, index, "y", 2, position.y)) {
            luaL_argerror(L, index, "a position needs x and y");
        }
        getNumber(L, index, "z", 3, position.z);
        return position;
    }

    Vector4 optColor(lua_State* L, int index) {
        Vector4 color = editor::ExtensionGizmo::getDefaultColor();
        if (lua_isnoneornil(L, index)) return color;
        luaL_checktype(L, index, LUA_TTABLE);
        if (!getNumber(L, index, "r", 1, color.x) || !getNumber(L, index, "g", 2, color.y) || !getNumber(L, index, "b", 3, color.z)) {
            luaL_argerror(L, index, "a color needs r, g and b");
        }
        getNumber(L, index, "a", 4, color.w);
        return color;
    }

    void pushPosition(lua_State* L, const Vector3& position) {
        lua_createtable(L, 0, 3);
        lua_pushnumber(L, position.x);
        lua_setfield(L, -2, "x");
        lua_pushnumber(L, position.y);
        lua_setfield(L, -2, "y");
        lua_pushnumber(L, position.z);
        lua_setfield(L, -2, "z");
    }

    int gizmoLine(lua_State* L) {
        checkGizmo(L);
        const Vector3 from = checkPosition(L, 1);
        const Vector3 to = checkPosition(L, 2);
        const Vector4 color = optColor(L, 3);
        const float width = static_cast<float>(luaL_optnumber(L, 4, 1.5));
        editor::ExtensionGizmo::line(from, to, color, width);
        return 0;
    }

    int gizmoText(lua_State* L) {
        checkGizmo(L);
        const Vector3 position = checkPosition(L, 1);
        size_t length = 0;
        const char* text = luaL_checklstring(L, 2, &length);
        const Vector4 color = optColor(L, 3);
        editor::ExtensionGizmo::text(position, std::string(text, length), color);
        return 0;
    }

    int gizmoPoint(lua_State* L) {
        checkGizmo(L);
        const char* id = luaL_checkstring(L, 1);
        Vector3 position = checkPosition(L, 2);
        Vector4 color = editor::ExtensionGizmo::getDefaultColor();
        float size = 5.0f;
        static const char* const planes[] = {"view", "xy", "xz", "yz"};
        int plane = 0;
        if (!lua_isnoneornil(L, 3)) {
            luaL_checktype(L, 3, LUA_TTABLE);
            lua_getfield(L, 3, "color");
            color = optColor(L, lua_gettop(L));
            lua_getfield(L, 3, "size");
            size = static_cast<float>(luaL_optnumber(L, -1, size));
            if (lua_getfield(L, 3, "plane") != LUA_TNIL) {
                const char* name = lua_tostring(L, -1);
                for (plane = 0; plane < 4 && (!name || std::strcmp(name, planes[plane]) != 0); plane++) {}
                if (plane == 4) return luaL_error(L, "Gizmo.point: plane is \"view\", \"xy\", \"xz\" or \"yz\"");
            }
            lua_pop(L, 3);
        }
        const editor::ExtensionGizmo::Drag drag = editor::ExtensionGizmo::point(id, position, color, size,
            static_cast<editor::ExtensionGizmo::Plane>(plane));
        pushPosition(L, position);
        lua_pushboolean(L, drag.changed);
        lua_pushboolean(L, drag.released);
        return 3;
    }

    int traceback(lua_State* L) {
        const char* message = lua_tostring(L, 1);
        luaL_traceback(L, L, message ? message : "error", 1);
        return 1;
    }

    const luaL_Reg editorFunctions[] = {
        {"addMenuItem", luaAddMenuItem},
        {"addMenuSeparator", luaAddMenuSeparator},
        {"addWindow", luaAddWindow},
        {"on", luaOn},
        {"addGizmo", luaAddGizmo},
        {"addContextItem", luaAddContextItem},
        {"addInspector", luaAddInspector},
        {"addToolbarButton", luaAddToolbarButton},
        {"addAssetType", luaAddAssetType},
        {"setThumbnail", luaSetThumbnail},
        {"addLanguage", luaAddLanguage},
        {"addScriptType", luaAddScriptType},
        {"scriptOutputPath", luaScriptOutputPath},
        {"excludeFromExport", luaExcludeFromExport},
        {"setScriptSource", luaSetScriptSource},
        {"getSetting", luaGetSetting},
        {"setSetting", luaSetSetting},
        {"openWindow", luaOpenWindow},
        {"closeWindow", luaCloseWindow},
        {"call", luaCall},
        {"run", luaRun},
        {"runSync", luaRunSync},
        {"cancel", luaCancel},
        {"stopPlay", luaStopPlay},
        {"tools", luaTools},
        {"log", luaLog},
        {"warn", luaWarn},
        {"error", luaError},
        {"pluginName", luaPluginName},
        {"pluginPath", luaPluginPath},
        {"projectPath", luaProjectPath},
        {"isHeadless", luaIsHeadless},
        {nullptr, nullptr}
    };

    const luaL_Reg gizmoFunctions[] = {
        {"line", gizmoLine},
        {"text", gizmoText},
        {"point", gizmoPoint},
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
        {"inputPath", uiInputPath},
        {"inputFloat", uiInputFloat},
        {"inputInt", uiInputInt},
        {"sliderFloat", uiSliderFloat},
        {"combo", uiCombo},
        {nullptr, nullptr}
    };

}

editor::LuaExtension::~LuaExtension() {
    stop();
}

void editor::LuaExtension::stop() {
    // its functions leave the registry before the state ends
    EditorExtension::stop();
    if (state) {
        // what a finalizer adds while it closes keeps no reference
        *open = false;
        lua_close(state);
        state = nullptr;
        EditorExtension::stop();
    }
}

std::shared_ptr<bool> editor::LuaExtension::getOpen() const {
    return open;
}

std::string editor::LuaExtension::getSourcesState() const {
    return getFilesState(NativePlugins::listFiles(getDir(), {".lua"}));
}

std::string editor::LuaExtension::load() {
    const fs::path script = getDir() / NativePlugins::editorScriptName;
    std::ifstream in(script, std::ios::binary);
    if (!in) {
        return "Plugin " + getPlugin() + ": can't read " + NativePlugins::editorDirName + "/" + NativePlugins::editorScriptName;
    }
    const std::string code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    lua_State* L = luaL_newstate();
    if (!L) {
        return "Plugin " + getPlugin() + ": could not create its Lua state";
    }
    state = L;
    // a new flag: functions of an earlier state keep theirs
    open = std::make_shared<bool>(true);
    luaL_openlibs(L);

    lua_pushlightuserdata(L, this);
    lua_setfield(L, LUA_REGISTRYINDEX, extensionKey);

    const std::string dir = FileUtils::pathToGenericUtf8(getDir());
    lua_getglobal(L, "package");
    lua_pushstring(L, (dir + "/?.lua;" + dir + "/?/init.lua").c_str());
    lua_setfield(L, -2, "path");
    lua_pop(L, 1);

    luaL_newlib(L, editorFunctions);
    lua_setglobal(L, "Editor");
    luaL_newlib(L, uiFunctions);
    lua_setglobal(L, "UI");
    luaL_newlib(L, gizmoFunctions);
    lua_setglobal(L, "Gizmo");
    lua_pushcfunction(L, luaLog);
    lua_setglobal(L, "print");

    // the path of the file, so that Output makes a link of an error
    const Project* project = getManager().getProject();
    const fs::path relative = project ? script.lexically_relative(project->getProjectPath()) : fs::path();
    const bool inProject = !relative.empty() && *relative.begin() != "..";
    const std::string chunkName = "@" + FileUtils::pathToGenericUtf8(inProject ? relative : script);

    lua_pushcfunction(L, traceback);
    const int handler = lua_gettop(L);
    int status = luaL_loadbufferx(L, code.data(), code.size(), chunkName.c_str(), "t");
    if (status == LUA_OK) {
        status = lua_pcall(L, 0, 0, handler);
    }
    std::string error;
    if (status != LUA_OK) {
        const char* message = lua_tostring(L, -1);
        error = "Plugin " + getPlugin() + ": " + (message ? message : "error");
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return error;
}

void editor::LuaExtension::callFunction(int function, const std::vector<std::string>& args, std::optional<int> number) {
    callFunction(function, [&args, &number](lua_State* L) {
        if (!lua_checkstack(L, 1 + static_cast<int>(args.size()))) return 0;
        for (const std::string& arg : args) {
            lua_pushlstring(L, arg.data(), arg.size());
        }
        if (number) lua_pushinteger(L, *number);
        return static_cast<int>(args.size()) + (number ? 1 : 0);
    });
}

void editor::LuaExtension::callFunction(int function, const std::function<int(lua_State*)>& push, std::string* answer, const char* falseAnswer) {
    lua_State* L = state;
    if (!L || !lua_checkstack(L, 8)) return;

    lua_pushcfunction(L, traceback);
    const int handler = lua_gettop(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, function);
    if (lua_pcall(L, push(L), answer ? 1 : 0, handler) == LUA_OK) {
        if (answer) {
            if (lua_type(L, -1) == LUA_TSTRING) *answer = lua_tostring(L, -1);
            else if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) *answer = falseAnswer;
            lua_pop(L, 1);
        }
    } else {
        const char* message = lua_tostring(L, -1);
        failed(message ? message : "error");
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}

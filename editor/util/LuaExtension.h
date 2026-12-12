// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "EditorExtension.h"

#include <optional>

typedef struct lua_State lua_State;

namespace doriax::editor {

    // An editor part in Lua: editor/main.lua in a state of its own
    class LuaExtension : public EditorExtension {
    public:
        using EditorExtension::EditorExtension;
        ~LuaExtension() override;

        void stop() override;
        std::filesystem::file_time_type getSourcesTime() const override;
        std::string getReloadText() const override { return "Editor scripts reloaded"; }
        const char* getKind() const override { return "lua"; }

        // Runs a function of the registry; an error goes to failed().
        // number: one more argument, after args
        void callFunction(int function, const std::vector<std::string>& args = {}, std::optional<int> number = {});
        // push leaves the arguments on the stack and returns how many
        // answer gets what the function returned to stop something:
        // its text, or falseAnswer for false
        void callFunction(int function, const std::function<int(lua_State*)>& push, std::string* answer = nullptr,
                          const char* falseAnswer = "it asked to stop");
        // Whether the state its functions are kept in is still open
        std::shared_ptr<bool> getOpen() const;

    protected:
        std::string load() override;

    private:
        lua_State* state = nullptr;
        std::shared_ptr<bool> open = std::make_shared<bool>(false);
    };

}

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
        std::string getSourcesState() const override;
        std::string getReloadText() const override { return "Editor scripts reloaded"; }
        const char* getKind() const override { return "lua"; }

        void callFunction(int function, const std::vector<std::string>& args = {}, std::optional<int> number = {});
        void callFunction(int function, const std::function<int(lua_State*)>& push, std::string* answer = nullptr,
                          const char* falseAnswer = "it asked to stop");
        std::shared_ptr<bool> getOpen() const;

    protected:
        std::string load() override;

    private:
        lua_State* state = nullptr;
        std::shared_ptr<bool> open = std::make_shared<bool>(false);
    };

}

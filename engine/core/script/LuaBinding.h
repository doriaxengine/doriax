// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef luabinding_h
#define luabinding_h

#ifndef DORIAX_LUA
#error "LuaBinding needs Lua, enabled in Project Settings > Build"
#endif

#include "Export.h"
#include "ecs/Entity.h"
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

typedef struct lua_State lua_State;
typedef int (*lua_CFunction) (lua_State *L);

namespace doriax {

    class Scene;
    struct ScriptEntry;

    class DORIAX_API LuaBinding {
        
        friend class Engine;
        friend class LuaFunctionBase;
        
    private:
        static lua_State *luastate;
        static unsigned int luaStateGeneration;
        static std::function<std::optional<std::string>(const std::string&)> scriptPathResolver;
        static std::vector<std::pair<std::string, std::string>> moduleRoots;
        static std::vector<std::string> luaRoots;
        
        static void createLuaState();
        static int setLuaPath(const char* path);
        static int setLuaSearcher(lua_CFunction f, bool cleanSearchers = false);
        static void configureProjectLuaLoader();

        static int luaRegisterEvent(lua_State* L);
        static int luaRegisterEngineEvent(lua_State* L);
        static int luaRegisterEventImpl(lua_State* L, int eventIndex, int selfIndex, const char* methodName, const char* tag);
        // method(self, ...) of an event subscription, both upvalues
        static int callEventMethod(lua_State* L);
        static std::string getScriptSubscriptionTag(int luaRef);

        static int moduleLoader(lua_State *L);
        static int handleLuaError(lua_State* L);
        static void registerClasses(lua_State *L);
        static void registerHelpersFunctions(lua_State *L);

        // in binding directory
        static void registerActionClasses(lua_State *L);
        static void registerCoreClasses(lua_State *L);
        static void registerECSClasses(lua_State *L);
        static void registerIOClasses(lua_State *L);
        static void registerMathClasses(lua_State *L);
        static void registerObjectClasses(lua_State *L);
        static void registerUtilClasses(lua_State *L);
        static void registerThreadClasses(lua_State *L);

        static void init();

        // For editor scripts use
        static std::string normalizePtrTypeName(std::string value);
        template <typename T>
        static bool pushEntityHandleTyped(lua_State* L, Scene* scene, Entity entity);
        static bool pushEntityHandleByType(lua_State* L, Scene* scene, Entity entity, const std::string& ptrTypeName);

    public:
        // maps a script path to a file, empty for the usual one, none to leave it out
        static void setScriptPathResolver(std::function<std::optional<std::string>(const std::string&)> resolver);

        static void addModuleRoot(const std::string& prefix, const std::string& dir);
        static void clearModuleRoots();
        // read after the Lua folder, as it is: Lua a tool made
        static void setLuaRoots(const std::vector<std::string>& dirs);

        LuaBinding();
        virtual ~LuaBinding();
        
        static lua_State* getLuaState();
        // grows each time the state is created
        static unsigned int getLuaStateGeneration();
        
        // old lua function call
        static void luaCallback(int nargs, int nresults, int msgh);

        // lua_pcall with stack traceback on error
        static int pcallWithTraceback(lua_State* L, int nargs, int nresults);

        static void stackDump (lua_State *L);

        static void cleanup();

        static void removeScriptSubscriptions(Scene* scene, int luaRef);
        static void releaseLuaRef(int luaRef);

        // Starts only the scripts not started yet, such as a spawned bundle's
        static void initializeLuaScripts(Scene* scene);
        static void cleanupLuaScripts(Scene* scene);
        static void cleanupLuaScripts(Scene* scene, Entity entity);
        static void clearLoadedProjectModules();
        // self:name() of a started script
        static void callScriptMethod(const ScriptEntry& entry, const std::string& name);

        static std::string getLuaStackErrorString(lua_State* L, int index = -1);
        
    };
    
}

#endif /* luabinding_h */

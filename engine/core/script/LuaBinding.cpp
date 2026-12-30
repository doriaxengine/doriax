// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "LuaBinding.h"
#include "LuaDebugger.h"

#include <mutex>
#include <set>
#include <tuple>

#include "Log.h"
#include "System.h"
#include "Engine.h"
#include "Scene.h"
#include "SceneManager.h"
#include "BundleManager.h"
#include "component/ScriptComponent.h"
#include "ScriptProperty.h"
#include "object/EntityHandle.h"
#include "object/Object.h"
#include "object/Mesh.h"
#include "object/Shape.h"
#include "object/Mirror.h"
#include "object/Model.h"
#include "object/MeshPolygon.h"
#include "object/Points.h"
#include "object/Lines.h"
#include "object/Sprite.h"
#include "object/Terrain.h"
#include "object/Tilemap.h"
#include "object/Light.h"
#include "object/Light2D.h"
#include "object/Occluder2D.h"
#include "object/Camera.h"
#include "object/Bone.h"
#include "object/Bone2D.h"
#include "object/IK2D.h"
#include "object/IK3D.h"
#include "object/environment/Fog.h"
#include "object/environment/ReflectionProbe.h"
#include "object/environment/SkyBox.h"
#include "object/environment/Water.h"
#include "object/environment/WaterExclusion.h"
#include "object/sound/Sound.h"
#include "object/ui/UILayout.h"
#include "object/ui/Container.h"
#include "object/ui/Polygon.h"
#include "object/ui/Text.h"
#include "object/ui/Image.h"
#include "object/ui/Button.h"
#include "object/ui/Panel.h"
#include "object/ui/Scrollbar.h"
#include "object/ui/Progressbar.h"
#include "object/ui/ScrollView.h"
#include "object/ui/TextEdit.h"
#ifdef DORIAX_PHYSICS_2D
#include "object/physics/Body2D.h"
#include "object/physics/Character2D.h"
#include "object/physics/Ragdoll2D.h"
#include "object/physics/Joint2D.h"
#endif
#ifdef DORIAX_PHYSICS_3D
#include "object/physics/Body3D.h"
#include "object/physics/Character3D.h"
#include "object/physics/Joint3D.h"
#include "object/physics/Ragdoll3D.h"
#include "object/physics/Vehicle3D.h"
#include "object/physics/SoftBody3D.h"
#endif
#include "action/Action.h"
#include "action/TimedAction.h"
#include "action/AlphaAction.h"
#include "action/ColorAction.h"
#include "action/PositionAction.h"
#include "action/RotationAction.h"
#include "action/ScaleAction.h"
#include "action/Animation.h"
#include "action/Particles.h"
#include "action/SpriteAnimation.h"
#include "action/keyframe/KeyframeTracks.h"
#include "action/keyframe/MorphTracks.h"
#include "action/keyframe/RotateTracks.h"
#include "action/keyframe/ScaleTracks.h"
#include "action/keyframe/TranslateTracks.h"

#include "lua.hpp"

#include "LuaBridge.h"
#include "LuaBridgeAddon.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <locale>
#include <set>
#include <vector>
#include <memory>

using namespace doriax;



lua_State *LuaBinding::luastate = NULL;
std::function<std::optional<std::string>(const std::string&)> LuaBinding::scriptPathResolver;
std::vector<std::pair<std::string, std::string>> LuaBinding::moduleRoots;
std::vector<std::string> LuaBinding::luaRoots;
// the editor sets them while Play's startup thread loads scripts
static std::mutex moduleRootsMutex;
unsigned int LuaBinding::luaStateGeneration = 0;

// modules the engine itself loads, anything after this is project code
static std::set<std::string> baselineLuaModules;

// require() reads this registry table, package.loaded is only an alias to it
static void collectLoadedModuleNames(lua_State* L, std::set<std::string>& out){
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);

    lua_pushnil(L);
    while (lua_next(L, -2) != 0) {
        // lua_tostring on a number key would break the traversal
        if (lua_type(L, -2) == LUA_TSTRING) {
            out.insert(lua_tostring(L, -2));
        }
        lua_pop(L, 1);
    }

    lua_pop(L, 1);
}


LuaBinding::LuaBinding() {

}

LuaBinding::~LuaBinding() {

}


void LuaBinding::createLuaState(){
    LuaBinding::luastate = luaL_newstate();
    luaStateGeneration++;

    registerClasses(luastate);
    configureProjectLuaLoader();
    registerHelpersFunctions(luastate);

    collectLoadedModuleNames(luastate, baselineLuaModules);

    #ifdef DORIAX_EDITOR
    LuaDebugger::attach(luastate);
    #endif
}

lua_State* LuaBinding::getLuaState(){
    return luastate;
}

unsigned int LuaBinding::getLuaStateGeneration(){
    return luaStateGeneration;
}

std::string LuaBinding::getLuaStackErrorString(lua_State* L, int index) {
    if (lua_isstring(L, index)) {
        size_t len = 0;
        const char* str = lua_tolstring(L, index, &len);
        return str ? std::string(str, len) : std::string();
    }

    if (luaL_callmeta(L, index, "__tostring")) {
        if (lua_isstring(L, -1)) {
            std::string result = lua_tostring(L, -1);
            lua_pop(L, 1);
            return result;
        }
        lua_pop(L, 1);
    }

    return std::string("(") + luaL_typename(L, index) + " error value)";
}

int LuaBinding::callEventMethod(lua_State* L){
    int nargs = lua_gettop(L);
    luaL_checkstack(L, nargs + 3, "too many event arguments");

    lua_pushvalue(L, lua_upvalueindex(1)); // method
    lua_pushvalue(L, lua_upvalueindex(2)); // self

    for (int i = 1; i <= nargs; ++i) {
        lua_pushvalue(L, i);
    }

    // lua_error below unwinds the script frames, get the traceback here
    if (pcallWithTraceback(L, 1 + nargs, LUA_MULTRET) != LUA_OK) {
        return lua_error(L);
    }
    // Filters like preSolve2D read what the method returns
    return lua_gettop(L) - nargs;
}

int LuaBinding::pcallWithTraceback(lua_State* L, int nargs, int nresults){
    //message handler goes below the function and its arguments
    int base = lua_gettop(L) - nargs;
    lua_pushcfunction(L, handleLuaError);
    lua_insert(L, base);

    int status = lua_pcall(L, nargs, nresults, base);
    lua_remove(L, base);

    return status;
}

void LuaBinding::luaCallback(int nargs, int nresults, int msgh){
    int status = lua_pcall(luastate, nargs, nresults, msgh);
    if (status != 0){
        Log::error("Lua Error: %s", getLuaStackErrorString(luastate, -1).c_str());
        lua_pop(luastate, 1);
    }
}

void LuaBinding::stackDump (lua_State *L) {
    int i = lua_gettop(L);
    Log::debug(" ----------------  Stack Dump ----------------" );
    while(  i   ) {
        int t = lua_type(L, i);
        switch (t) {
            case LUA_TSTRING:
                Log::debug("%d:`%s'", i, lua_tostring(L, i));
                break;
            case LUA_TBOOLEAN:
                Log::debug("%d: %s",i,lua_toboolean(L, i) ? "true" : "false");
                break;
            case LUA_TNUMBER:
                Log::debug("%d: %g",  i, lua_tonumber(L, i));
                break;
            default: Log::debug("%d: %s", i, lua_typename(L, t)); break;
        }
        i--;
    }
    Log::debug("--------------- Stack Dump Finished ---------------" );
}

int LuaBinding::setLuaSearcher(lua_CFunction f, bool cleanSearchers) {

    lua_State *L = luastate;

    // Add the package loader to the package.loaders table.
    lua_getglobal(L, "package");
    if(lua_isnil(L, -1))
        return luaL_error(L, "package table does not exist.");

    lua_getfield(L, -1, "searchers");
    if(lua_isnil(L, -1))
        return luaL_error(L, "package.loaders table does not exist.");

    size_t numloaders = lua_rawlen(L, -1);

    if (cleanSearchers) {
        //remove preconfigured loaders
        for (int i = 0; i < numloaders; i++) {
            lua_pushnil(L);
            lua_rawseti(L, -2, i + 1);
        }
        //add new loader
        lua_pushcfunction(L, f);
        lua_rawseti(L, -2, 1);
    }else{
        lua_pushcfunction(L, f);
        lua_rawseti(L, -2, numloaders+1);
    }

    lua_pop(L, 1);

    return 0;
}

// Common implementation for event registration
int LuaBinding::luaRegisterEventImpl(lua_State* L, int eventIndex, int selfIndex, const char* methodName, const char* tag) {
    // Look up self[methodName] using __index
    lua_pushvalue(L, selfIndex);
    lua_pushstring(L, methodName);
    lua_gettable(L, -2);
    lua_remove(L, -2);

    int methodFuncIndex = lua_gettop(L);
    if (!lua_isfunction(L, methodFuncIndex)) {
        return luaL_error(L, "Event registration: method '%s' not found on script", methodName);
    }

    // Tag stays on the Lua stack, error raises below longjmp past destructors
    if (tag) {
        lua_pushstring(L, tag);
    } else {
        lua_getfield(L, selfIndex, "__name");
        const char* typeName = lua_tostring(L, -1);
        if (!typeName) {
            lua_pop(L, 1);
            lua_getfield(L, selfIndex, "name");
            typeName = lua_tostring(L, -1);
        }
        if (!typeName)
            typeName = "Script";

        // Get pointer address of the table
        const void* ptr = lua_topointer(L, selfIndex);
        std::uintptr_t address = reinterpret_cast<std::uintptr_t>(ptr);

        // Format: ClassName_Address_MethodName
        std::string tagStr = std::string(typeName) + "_" + std::to_string(address) + "_" + methodName;
        lua_pushstring(L, tagStr.c_str());

        lua_remove(L, -2); // pop typeName
    }
    int tagIndex = lua_gettop(L);

    // Build closure: function(...) return method(self, ...) end
    lua_pushvalue(L, methodFuncIndex); // method
    lua_pushvalue(L, selfIndex);       // self
    lua_pushcclosure(L, callEventMethod, 2);
    int closureIndex = lua_gettop(L);

    // event:add(tag, closure)
    lua_getfield(L, eventIndex, "add");
    if (!lua_isfunction(L, -1)) {
        return luaL_error(L, "Event registration: event object has no 'add' method");
    }

    lua_pushvalue(L, eventIndex);
    lua_pushvalue(L, tagIndex);
    lua_pushvalue(L, closureIndex);

    if (pcallWithTraceback(L, 3, 0) != LUA_OK) {
        return lua_error(L);
    }

    return 0;
}

// Generic: RegisterEvent(self, event, methodName [, tag])
int LuaBinding::luaRegisterEvent(lua_State* L) {
    int top = lua_gettop(L);
    if (top < 3)
        return luaL_error(L, "RegisterEvent(self, event, methodName [, tag]) requires at least 3 arguments");

    if (!lua_istable(L, 1))
        return luaL_error(L, "RegisterEvent: 'self' must be a table");

    if (!lua_isstring(L, 3))
        return luaL_error(L, "RegisterEvent: methodName must be a string");

    const char* methodName = lua_tostring(L, 3);
    const char* tag = (top >= 4 && !lua_isnil(L, 4)) ? lua_tostring(L, 4) : nullptr;

    return luaRegisterEventImpl(L, 2, 1, methodName, tag);
}

// Engine-specific: RegisterEngineEvent(self, methodName [, tag])
int LuaBinding::luaRegisterEngineEvent(lua_State* L) {
    int top = lua_gettop(L);
    if (top < 2)
        return luaL_error(L, "RegisterEngineEvent(self, methodName [, tag]) requires at least 2 arguments");

    if (!lua_istable(L, 1))
        return luaL_error(L, "RegisterEngineEvent: 'self' must be a table");

    if (!lua_isstring(L, 2))
        return luaL_error(L, "RegisterEngineEvent: methodName must be a string");

    const char* methodName = lua_tostring(L, 2);
    const char* tag = (top >= 3 && !lua_isnil(L, 3)) ? lua_tostring(L, 3) : nullptr;

    // Map methodName to Engine event
    lua_getglobal(L, "Engine");
    if (!lua_istable(L, -1)) {
        return luaL_error(L, "RegisterEngineEvent: Engine table not found");
    }

    lua_getfield(L, -1, methodName);
    if (lua_isnil(L, -1)) {
        return luaL_error(L, "RegisterEngineEvent: Engine.%s not found", methodName);
    }

    int eventIndex = lua_gettop(L);

    return luaRegisterEventImpl(L, eventIndex, 1, methodName, tag);
}

// Note it can be done in the same way with Sol2: https://github.com/ThePhD/sol2/issues/692
void LuaBinding::setScriptPathResolver(std::function<std::optional<std::string>(const std::string&)> resolver) {
    scriptPathResolver = std::move(resolver);
}

void LuaBinding::addModuleRoot(const std::string& prefix, const std::string& dir) {
    std::lock_guard<std::mutex> lock(moduleRootsMutex);
    moduleRoots.emplace_back(prefix, dir);
}

void LuaBinding::clearModuleRoots() {
    std::lock_guard<std::mutex> lock(moduleRootsMutex);
    moduleRoots.clear();
}

void LuaBinding::setLuaRoots(const std::vector<std::string>& dirs) {
    std::lock_guard<std::mutex> lock(moduleRootsMutex);
    luaRoots = dirs;
}

int LuaBinding::setLuaPath(const char* path) {

    lua_State *L = luastate;

    lua_getglobal( L, "package" );
    if(lua_isnil(L, -1))
        return luaL_error(L, "package table does not exist.");

    lua_getfield( L, -1, "path" );
    if(lua_isnil(L, -1))
        return luaL_error(L, "package.path table does not exist.");

    std::string cur_path = lua_tostring( L, -1 );
    cur_path.append( ";" );
    cur_path.append( path );
    lua_pop( L, 1 );
    lua_pushstring( L, cur_path.c_str() );
    lua_setfield( L, -2, "path" );
    lua_pop( L, 1 );

    return 0;
}

int LuaBinding::moduleLoader(lua_State *L) {
    
    const char *filename = lua_tostring(L, 1);
    std::string separator(1, System::instance().getDirSeparator());
    filename = luaL_gsub(L, filename, ".", separator.c_str());
    
    std::string filepath;
    Data filedata;
    
    filepath = "lua://" + std::string("") + filename + ".lua";
    filedata.open(filepath.c_str());
    if (filedata.getMemPtr() != NULL) {
        
        luaL_loadbuffer(L, (const char *) filedata.getMemPtr(), filedata.length(),
                        filepath.c_str());
        
        return 1;
    }

    filepath = "lua://" + std::string("lua") + System::instance().getDirSeparator() + filename + ".lua";
    filedata.open(filepath.c_str());
    if (filedata.getMemPtr() != NULL) {
        
        luaL_loadbuffer(L, (const char *) filedata.getMemPtr(), filedata.length(),
                        filepath.c_str());
        
        return 1;
    }

    const std::string module = filename;
    std::vector<std::pair<std::string, std::string>> roots;
    std::vector<std::string> folders;
    {
        std::lock_guard<std::mutex> lock(moduleRootsMutex);
        roots = moduleRoots;
        folders = luaRoots;
    }
    // named as if it were in the Lua folder
    for (const std::string& dir : folders) {
        filedata.open((dir + separator + module + ".lua").c_str());
        if (filedata.getMemPtr() != NULL) {
            const std::string chunk = "lua://" + module + ".lua";
            luaL_loadbuffer(L, (const char *) filedata.getMemPtr(), filedata.length(), chunk.c_str());
            return 1;
        }
    }
    for (const auto& [prefix, dir] : roots) {
        if (module.size() <= prefix.size() || module.compare(0, prefix.size(), prefix) != 0
                || module.compare(prefix.size(), separator.size(), separator) != 0) {
            continue;
        }
        filepath = dir + separator + module.substr(prefix.size() + separator.size()) + ".lua";
        filedata.open(filepath.c_str());
        if (filedata.getMemPtr() != NULL) {
            luaL_loadbuffer(L, (const char *) filedata.getMemPtr(), filedata.length(), filepath.c_str());
            return 1;
        }
    }
    
    lua_pushstring(L, "\n\tno file in assets directory");
    
    return 1;
}

void LuaBinding::configureProjectLuaLoader(){
    // moduleLoader replaces the default searchers, so package.path is never used
    setLuaSearcher(moduleLoader, true);
}

//The same msghandler of lua.c
int LuaBinding::handleLuaError(lua_State* L) {
    const char *msg = lua_tostring(L, 1);
    if (msg == NULL) {  /* is error object not a string? */
    if (luaL_callmeta(L, 1, "__tostring") &&  /* does it have a metamethod */
        lua_type(L, -1) == LUA_TSTRING)  /* that produces a string? */
        return 1;  /* that is the message */
    else
        msg = lua_pushfstring(L, "(error object is a %s value)",
                                luaL_typename(L, 1));
    }
    if (strstr(msg, "stack traceback:") != NULL)
        return 1;  /* a nested handler already added one */

    #ifdef DORIAX_EDITOR
    LuaDebugger::onError(L, msg);
    #endif

    luaL_traceback(L, L, msg, 1);  /* append a standard traceback */
    return 1;  /* return the traceback */
}

void LuaBinding::init(){

    lua_State *L = luastate;

    std::string luadir = std::string("lua") + System::instance().getDirSeparator();

    std::string luafile = std::string("lua://") + "main.lua";
    std::string luafile_subdir = std::string("lua://") + luadir + "main.lua";

    Data filedata;

    //First try open on root assets dir
    if (filedata.open(luafile.c_str()) != FileErrors::FILEDATA_OK){
        //Second try to open on lua dir
        filedata.open(luafile_subdir.c_str());
    }

    //int luaL_dofile (lua_State *L, const char *filename);
    if (luaL_loadbuffer(L,(const char*)filedata.getMemPtr(),filedata.length(), luafile.c_str()) != 0 ||
        pcallWithTraceback(L, 0, LUA_MULTRET) != 0){
        Log::error("Lua Error: %s", getLuaStackErrorString(L, -1).c_str());
        lua_pop(L, 1);
    }

}

// print() goes to Log, stdout is not visible on every platform
static int luaPrint(lua_State* L){
    // Lua buffer: a __tostring error jumps out past C++ destructors
    const int count = lua_gettop(L);
    luaL_Buffer line;
    luaL_buffinit(L, &line);
    for (int i = 1; i <= count; i++){
        if (i > 1) luaL_addchar(&line, '\t');
        luaL_tolstring(L, i, nullptr);
        luaL_addvalue(&line);
    }
    luaL_pushresult(&line);
    Log::print("%s", lua_tostring(L, -1));
    return 0;
}

void LuaBinding::registerClasses(lua_State *L){
#ifndef DISABLE_LUA_BINDINGS
    // luaL_openlibs() open all libraries: base, string, io, os, package, table, debug
    luaL_openlibs(L);

    lua_pushcfunction(L, luaPrint);
    lua_setglobal(L, "print");

    registerCoreClasses(L);
    registerObjectClasses(L);
    registerActionClasses(L);
    registerECSClasses(L);
    registerIOClasses(L);
    registerMathClasses(L); 
    registerUtilClasses(L);
    registerThreadClasses(L);

#endif //DISABLE_LUA_BINDINGS
}

void LuaBinding::registerHelpersFunctions(lua_State *L){
    // Event helper table
    lua_newtable(L);

    lua_pushcfunction(L, luaRegisterEvent);
    lua_setglobal(L, "RegisterEvent");

    lua_pushcfunction(L, luaRegisterEngineEvent);
    lua_setglobal(L, "RegisterEngineEvent");
}


void LuaBinding::cleanup(){
    if (luastate) {
        lua_close(luastate);
        luastate = NULL;
    }
}

std::string LuaBinding::getScriptSubscriptionTag(int luaRef){
    if (!luastate) return "";

    lua_rawgeti(luastate, LUA_REGISTRYINDEX, luaRef);
    const void* ptr = lua_topointer(luastate, -1);
    std::string addr;
    if (ptr) {
        addr = "_" + std::to_string(reinterpret_cast<std::uintptr_t>(ptr)) + "_";
    }
    lua_pop(luastate, 1);

    return addr;
}

void LuaBinding::removeScriptSubscriptions(Scene* scene, int luaRef){
    std::string addr = getScriptSubscriptionTag(luaRef);
    if (addr.empty()) return;

    Engine::removeSubscriptionsByTag(addr);
    if (scene) {
        scene->removeSubscriptionsByTag(addr);
    }
}

void LuaBinding::releaseLuaRef(int luaRef){
    if (!luastate) return;
    luaL_unref(luastate, LUA_REGISTRYINDEX, luaRef);
}

std::string LuaBinding::normalizePtrTypeName(std::string value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
        value.erase(value.begin());
    while (!value.empty() && (std::isspace(static_cast<unsigned char>(value.back())) || value.back() == '*' || value.back() == '&'))
        value.pop_back();
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.pop_back();
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c){ return std::tolower(c); });
    return value;
}

template <typename T>
bool LuaBinding::pushEntityHandleTyped(lua_State* L, doriax::Scene* scene, doriax::Entity entity) {
    T handle(scene, entity);
    if (!luabridge::push<T>(L, handle)) {
        lua_pushnil(L);
        return false;
    }
    return true;
}

bool LuaBinding::pushEntityHandleByType(lua_State* L, doriax::Scene* scene, doriax::Entity entity, const std::string& ptrTypeName) {
    const std::string key = normalizePtrTypeName(ptrTypeName);

    #define DISPATCH_TYPE(Type, KeyName) \
        if (key == KeyName) return pushEntityHandleTyped<Type>(L, scene, entity)

    DISPATCH_TYPE(Fog, "fog");
    DISPATCH_TYPE(SkyBox, "skybox");
    DISPATCH_TYPE(ReflectionProbe, "reflectionprobe");
    DISPATCH_TYPE(Water, "water");
    DISPATCH_TYPE(WaterExclusion, "waterexclusion");
    DISPATCH_TYPE(Object, "object");
    DISPATCH_TYPE(Camera, "camera");
    DISPATCH_TYPE(Light, "light");
    DISPATCH_TYPE(Light2D, "light2d");
    DISPATCH_TYPE(Occluder2D, "occluder2d");
    DISPATCH_TYPE(Mesh, "mesh");
    DISPATCH_TYPE(Shape, "shape");
    DISPATCH_TYPE(Mirror, "mirror");
    DISPATCH_TYPE(Terrain, "terrain");
    DISPATCH_TYPE(Tilemap, "tilemap");
    DISPATCH_TYPE(Model, "model");
    DISPATCH_TYPE(MeshPolygon, "meshpolygon");
    DISPATCH_TYPE(Points, "points");
    DISPATCH_TYPE(Lines, "lines");
    DISPATCH_TYPE(Sprite, "sprite");
    DISPATCH_TYPE(Sound, "sound");
    DISPATCH_TYPE(UILayout, "uilayout");
    DISPATCH_TYPE(Container, "container");
    DISPATCH_TYPE(Polygon, "polygon");
    DISPATCH_TYPE(Text, "text");
    DISPATCH_TYPE(Image, "image");
    DISPATCH_TYPE(Button, "button");
    DISPATCH_TYPE(Panel, "panel");
    DISPATCH_TYPE(Scrollbar, "scrollbar");
    DISPATCH_TYPE(Progressbar, "progressbar");
    DISPATCH_TYPE(ScrollView, "scrollview");
    DISPATCH_TYPE(TextEdit, "textedit");
    DISPATCH_TYPE(Bone, "bone");
    DISPATCH_TYPE(Bone2D, "bone2d");
    DISPATCH_TYPE(IK2D, "ik2d");
    DISPATCH_TYPE(IK3D, "ik3d");
#ifdef DORIAX_PHYSICS_2D
    DISPATCH_TYPE(Body2D, "body2d");
    DISPATCH_TYPE(Character2D, "character2d");
    DISPATCH_TYPE(Joint2D, "joint2d");
    DISPATCH_TYPE(Ragdoll2D, "ragdoll2d");
#endif
#ifdef DORIAX_PHYSICS_3D
    DISPATCH_TYPE(Body3D, "body3d");
    DISPATCH_TYPE(Character3D, "character3d");
    DISPATCH_TYPE(Joint3D, "joint3d");
    DISPATCH_TYPE(SoftBody3D, "softbody3d");
    DISPATCH_TYPE(Ragdoll3D, "ragdoll3d");
    DISPATCH_TYPE(Vehicle3D, "vehicle3d");
#endif
    DISPATCH_TYPE(Action, "action");
    DISPATCH_TYPE(TimedAction, "timedaction");
    DISPATCH_TYPE(AlphaAction, "alphaaction");
    DISPATCH_TYPE(ColorAction, "coloraction");
    DISPATCH_TYPE(PositionAction, "positionaction");
    DISPATCH_TYPE(RotationAction, "rotationaction");
    DISPATCH_TYPE(ScaleAction, "scaleaction");
    DISPATCH_TYPE(Animation, "animation");
    DISPATCH_TYPE(Particles, "particles");
    DISPATCH_TYPE(SpriteAnimation, "spriteanimation");
    DISPATCH_TYPE(KeyframeTracks, "keyframetracks");
    DISPATCH_TYPE(MorphTracks, "morphtracks");
    DISPATCH_TYPE(RotateTracks, "rotatetracks");
    DISPATCH_TYPE(ScaleTracks, "scaletracks");
    DISPATCH_TYPE(TranslateTracks, "translatetracks");

    #undef DISPATCH_TYPE

    if (!key.empty() && key != "entityhandle") {
        Log::warn("pushEntityHandleByType: unknown type '%s', falling back to EntityHandle", ptrTypeName.c_str());
    }
    return pushEntityHandleTyped<EntityHandle>(L, scene, entity);
}

void LuaBinding::clearLoadedProjectModules() {
    lua_State* L = luastate;
    if (!L) return;

    std::set<std::string> loadedModules;
    collectLoadedModuleNames(L, loadedModules);

    lua_getfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);

    for (const std::string& moduleName : loadedModules) {
        if (baselineLuaModules.count(moduleName) > 0) continue;

        lua_pushnil(L);
        lua_setfield(L, -2, moduleName.c_str());
        Log::debug("Cleared Lua project module cache: %s", moduleName.c_str());
    }

    lua_pop(L, 1);
}

struct StartedLuaScript {
    Scene* scene;
    Entity entity;
    size_t index;
    int ref;
};

// entries whose module is running, a nested start must not load them again
static std::set<std::tuple<Scene*, Entity, size_t>> loadingLuaScripts;
// started while a module was running, the outer start finishes them
static std::vector<StartedLuaScript> deferredLuaScripts;

// found again after any Lua call, which can move components
static ScriptEntry* findLuaScriptEntry(Scene* scene, Entity entity, size_t index) {
    if (!scene->isEntityCreated(entity)) return nullptr;
    ScriptComponent* scriptComp = scene->findComponent<ScriptComponent>(entity);
    if (!scriptComp || index >= scriptComp->scripts.size()) return nullptr;
    ScriptEntry* scriptEntry = &scriptComp->scripts[index];
    return (scriptEntry->type == ScriptType::LUA && scriptEntry->enabled) ? scriptEntry : nullptr;
}

// null when stopped meanwhile
static ScriptEntry* findLuaScriptEntry(const StartedLuaScript& started) {
    ScriptEntry* scriptEntry = findLuaScriptEntry(started.scene, started.entity, started.index);
    if (!scriptEntry || scriptEntry->instance != reinterpret_cast<void*>(static_cast<intptr_t>(started.ref))) return nullptr;
    return scriptEntry;
}

void LuaBinding::initializeLuaScripts(Scene* scene) {
    if (!scene) return;

    lua_State* L = luastate;
    if (!L) {
        Log::error("Lua state not initialized");
        return;
    }

    std::vector<std::pair<Entity, size_t>> pending;
    auto scriptsArray = scene->getComponentArray<ScriptComponent>();
    for (size_t i = 0; i < scriptsArray->size(); i++) {
        const ScriptComponent& scriptComp = scriptsArray->getComponentFromIndex(i);

        for (size_t s = 0; s < scriptComp.scripts.size(); s++) {
            const ScriptEntry& scriptEntry = scriptComp.scripts[s];
            if (!scriptEntry.enabled || scriptEntry.type != ScriptType::LUA || scriptEntry.instance) continue;

            Entity entity = scriptsArray->getEntity(i);
            if (BundleManager::isStopping(scene, entity) || loadingLuaScripts.count({scene, entity, s})) continue;
            pending.push_back({entity, s});
        }
    }

    std::vector<StartedLuaScript> started;

    // PASS 1: Create the Lua script instances (without resolving EntityRef properties)
    for (const auto& [entity, index] : pending) {
        ScriptEntry* entry = findLuaScriptEntry(scene, entity, index);
        if (!entry || entry->instance) continue;

        const std::string path = entry->path;
        const std::string className = entry->className;

        // a tool may keep a script elsewhere than the Lua directory, or have none
        const std::optional<std::string> resolved = scriptPathResolver ? scriptPathResolver(path) : std::string();
        if (!resolved) continue;
        std::string luaFile = *resolved;
        if (luaFile.empty()) {
            luaFile = std::string("lua://") + path;
        }
        Data filedata;
        bool found = filedata.open(luaFile.c_str()) == FileErrors::FILEDATA_OK;
        if (!found) {
            std::lock_guard<std::mutex> lock(moduleRootsMutex);
            for (const std::string& dir : luaRoots) {
                if ((found = filedata.open((dir + "/" + path).c_str()) == FileErrors::FILEDATA_OK)) break;
            }
        }
        if (!found) {
            Log::error("Lua script file not found: %s", path.c_str());
            continue;
        }

        int status = luaL_loadbuffer(L, (const char*)filedata.getMemPtr(), filedata.length(), path.c_str());
        if (status != LUA_OK) {
            Log::error("Failed to load Lua file '%s': %s", path.c_str(), getLuaStackErrorString(L, -1).c_str());
            lua_pop(L, 1);
            continue;
        }

        loadingLuaScripts.insert({scene, entity, index});
        status = pcallWithTraceback(L, 0, 1);
        loadingLuaScripts.erase({scene, entity, index});
        if (status != LUA_OK) {
            Log::error("Failed to execute Lua module '%s': %s", className.c_str(), getLuaStackErrorString(L, -1).c_str());
            lua_pop(L, 1);
            continue;
        }

        if (!lua_istable(L, -1)) {
            Log::error("Lua module '%s' did not return a table", className.c_str());
            lua_pop(L, 1);
            continue;
        }

        entry = findLuaScriptEntry(scene, entity, index);
        if (!entry || entry->instance) {
            lua_pop(L, 1);
            continue;
        }
        ScriptEntry& scriptEntry = *entry;

        // Create instance table with module as prototype
        lua_newtable(L);
        lua_newtable(L);
        lua_pushvalue(L, -3);
        lua_setfield(L, -2, "__index");
        lua_setmetatable(L, -2);

        lua_pushstring(L, scriptEntry.className.c_str());
        lua_setfield(L, -2, "__name");

        if (!luabridge::push<Scene*>(L, scene)) {
            Log::error("Failed to push scene to Lua");
            lua_pop(L, 2);
            continue;
        }
        lua_setfield(L, -2, "scene");

        lua_pushinteger(L, static_cast<lua_Integer>(entity));
        lua_setfield(L, -2, "entity");

        // Set script properties (skip EntityReference for now — resolved in PASS 2)
        for (auto& prop : scriptEntry.properties) {
            if (prop.type == ScriptPropertyType::Button) continue;
            if (prop.type == ScriptPropertyType::EntityReference) {
                lua_pushnil(L);
                lua_setfield(L, -2, prop.name.c_str());
                continue;
            }
            if (std::holds_alternative<bool>(prop.value)) {
                lua_pushboolean(L, std::get<bool>(prop.value));
            } else if (std::holds_alternative<int>(prop.value)) {
                lua_pushinteger(L, std::get<int>(prop.value));
            } else if (std::holds_alternative<float>(prop.value)) {
                lua_pushnumber(L, std::get<float>(prop.value));
            } else if (std::holds_alternative<std::string>(prop.value)) {
                lua_pushstring(L, std::get<std::string>(prop.value).c_str());
            } else if (std::holds_alternative<Vector2>(prop.value)) {
                if (!luabridge::push<Vector2>(L, std::get<Vector2>(prop.value))) lua_pushnil(L);
            } else if (std::holds_alternative<Vector3>(prop.value)) {
                if (!luabridge::push<Vector3>(L, std::get<Vector3>(prop.value))) lua_pushnil(L);
            } else if (std::holds_alternative<Vector4>(prop.value)) {
                if (!luabridge::push<Vector4>(L, std::get<Vector4>(prop.value))) lua_pushnil(L);
            } else {
                lua_pushnil(L);
            }
            lua_setfield(L, -2, prop.name.c_str());
        }

        int ref = luaL_ref(L, LUA_REGISTRYINDEX);
        scriptEntry.instance = reinterpret_cast<void*>(static_cast<intptr_t>(ref));
        for (auto& prop : scriptEntry.properties) {
            prop.luaRef = ref;
        }
        started.push_back({scene, entity, index, ref});

        lua_pop(L, 1); // pop module
    }

    if (!loadingLuaScripts.empty()) {
        deferredLuaScripts.insert(deferredLuaScripts.end(), started.begin(), started.end());
        return;
    }
    started.insert(started.end(), deferredLuaScripts.begin(), deferredLuaScripts.end());
    deferredLuaScripts.clear();

    // PASS 2: Resolve Entity pointer properties
    for (const StartedLuaScript& startedScript : started) {
        ScriptEntry* entry = findLuaScriptEntry(startedScript);
        if (!entry) continue;
        ScriptEntry& scriptEntry = *entry;

        lua_rawgeti(L, LUA_REGISTRYINDEX, startedScript.ref);

        for (auto& prop : scriptEntry.properties) {
            if (prop.type != ScriptPropertyType::EntityReference) continue;

            if (!std::holds_alternative<EntityReference>(prop.value)) {
                lua_pushnil(L);
                lua_setfield(L, -2, prop.name.c_str());
                continue;
            }

            const auto& entRef = std::get<EntityReference>(prop.value);
            Entity targetEntity = entRef.entity;
            bool foundScript = false;

            if (targetEntity != NULL_ENTITY) {
                Scene* targetScene = startedScript.scene;
                if (entRef.sceneId != 0) {
                    targetScene = SceneManager::getScenePtr(entRef.sceneId);
                }
                if (targetScene) {
                    ScriptComponent* targetScriptComp = targetScene->findComponent<ScriptComponent>(targetEntity);
                    if (targetScriptComp) {
                        if (!prop.ptrTypeName.empty()) {
                            for (auto& targetScript : targetScriptComp->scripts) {
                                if (targetScript.type == ScriptType::LUA &&
                                    targetScript.className == prop.ptrTypeName &&
                                    targetScript.enabled && targetScript.instance) {
                                    int targetRef = static_cast<int>(reinterpret_cast<intptr_t>(targetScript.instance));
                                    lua_rawgeti(L, LUA_REGISTRYINDEX, targetRef);
                                    foundScript = true;
                                    break;
                                }
                            }
                            if (!foundScript)
                                foundScript = pushEntityHandleByType(L, targetScene, targetEntity, prop.ptrTypeName);
                        } else {
                            for (auto& targetScript : targetScriptComp->scripts) {
                                if (targetScript.type == ScriptType::LUA &&
                                    targetScript.enabled && targetScript.instance) {
                                    int targetRef = static_cast<int>(reinterpret_cast<intptr_t>(targetScript.instance));
                                    lua_rawgeti(L, LUA_REGISTRYINDEX, targetRef);
                                    foundScript = true;
                                    break;
                                }
                            }
                            if (!foundScript)
                                foundScript = pushEntityHandleByType(L, targetScene, targetEntity, prop.ptrTypeName);
                        }
                    } else {
                        foundScript = pushEntityHandleByType(L, targetScene, targetEntity, prop.ptrTypeName);
                    }
                }
            }

            if (!foundScript) lua_pushnil(L);
            lua_setfield(L, -2, prop.name.c_str());
        }

        lua_pop(L, 1);
    }

    // PASS 3: Call init() methods
    for (const StartedLuaScript& startedScript : started) {
        ScriptEntry* entry = findLuaScriptEntry(startedScript);
        if (!entry) continue;
        const std::string className = entry->className;

        lua_rawgeti(L, LUA_REGISTRYINDEX, startedScript.ref);
        lua_getfield(L, -1, "init");
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, -2);
            if (pcallWithTraceback(L, 1, 0) != LUA_OK) {
                Log::error("Lua init() failed for '%s': %s", className.c_str(), getLuaStackErrorString(L, -1).c_str());
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
}

// self:name(), found inside the pcall, as __index can raise
static int callSelfMethod(lua_State* L) {
    lua_getfield(L, 1, lua_tostring(L, 2));
    if (!lua_isfunction(L, -1)) {
        return luaL_error(L, "no function '%s'", lua_tostring(L, 2));
    }
    lua_pushvalue(L, 1);
    lua_call(L, 1, 0);
    return 0;
}

void LuaBinding::callScriptMethod(const ScriptEntry& entry, const std::string& name) {
    lua_State* L = getLuaState();
    if (!L || entry.type != ScriptType::LUA || !entry.instance) return;

    // the function can remove the entry
    const std::string className = entry.className;
    lua_pushcfunction(L, callSelfMethod);
    lua_rawgeti(L, LUA_REGISTRYINDEX, static_cast<int>(reinterpret_cast<intptr_t>(entry.instance)));
    lua_pushstring(L, name.c_str());
    if (pcallWithTraceback(L, 2, 0) != LUA_OK) {
        Log::error("Lua %s:%s() failed: %s", className.c_str(), name.c_str(), getLuaStackErrorString(L, -1).c_str());
        lua_pop(L, 1);
    }
}

void LuaBinding::cleanupLuaScripts(Scene* scene, Entity entity) {
    if (!scene || !scene->isEntityCreated(entity)) return;

    ScriptComponent* scriptComp = scene->findComponent<ScriptComponent>(entity);
    if (!scriptComp) return;

    for (auto& scriptEntry : scriptComp->scripts) {
        if (scriptEntry.type != ScriptType::LUA || !scriptEntry.instance) continue;

        int ref = static_cast<int>(reinterpret_cast<intptr_t>(scriptEntry.instance));
        removeScriptSubscriptions(scene, ref);
        releaseLuaRef(ref);
        scriptEntry.instance = nullptr;
        for (auto& prop : scriptEntry.properties) {
            prop.luaRef = 0;
        }
    }
}

void LuaBinding::cleanupLuaScripts(Scene* scene) {
    if (!scene) return;

    // a module still running can have the scene deleted
    deferredLuaScripts.erase(std::remove_if(deferredLuaScripts.begin(), deferredLuaScripts.end(),
        [scene](const StartedLuaScript& started) { return started.scene == scene; }), deferredLuaScripts.end());

    auto scriptsArray = scene->getComponentArray<ScriptComponent>();
    for (size_t i = 0; i < scriptsArray->size(); i++) {
        cleanupLuaScripts(scene, scriptsArray->getEntity(i));
    }
}

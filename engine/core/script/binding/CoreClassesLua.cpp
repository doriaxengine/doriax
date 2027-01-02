// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "LuaBinding.h"

#include <cstdio>
#include <exception>
#include <limits>
#include <vector>

#include "lua.hpp"

#include "LuaBridge.h"
#include "LuaBridgeAddon.h"

#include "Engine.h"
#include "Log.h"
#include "Scene.h"
#include "SceneManager.h"
#include "BundleManager.h"
#include "Input.h"
#include "System.h"
#include "AdMob.h"
#include "InAppPurchase.h"
#include "WebPortal.h"
#include "NativePlugin.h"
#include "networking/Network.h"
#ifdef DORIAX_PHYSICS_2D
#include "Body2D.h"
#include "Contact2D.h"
#include "Manifold2D.h"
#endif
#ifdef DORIAX_PHYSICS_3D
#include "Body3D.h"
#include "Contact3D.h"
#include "CollideShapeResult3D.h"
#endif

#include "subsystem/ActionSystem.h"
#include "subsystem/AudioSystem.h"
#include "subsystem/MeshSystem.h"
#include "subsystem/PhysicsSystem.h"
#include "subsystem/RenderSystem.h"
#include "subsystem/UISystem.h"

using namespace doriax;

namespace {
    const int maxRpcValues = 64;

    bool pushRpcValue(lua_State* L, Packet& packet){
        PacketValue type = packet.peekValue();

        if (type == PacketValue::NIL){
            packet.readNil();
            lua_pushnil(L);
        }else if (type == PacketValue::BOOL_TRUE || type == PacketValue::BOOL_FALSE){
            bool value = false;
            packet.readValue(value);
            lua_pushboolean(L, value);
        }else if (type == PacketValue::INT){
            long long value = 0;
            packet.readValue(value);
            lua_pushinteger(L, (lua_Integer)value);
        }else if (type == PacketValue::FLOAT || type == PacketValue::DOUBLE){
            double value = 0;
            packet.readValue(value);
            lua_pushnumber(L, value);
        }else if (type == PacketValue::STRING){
            std::string value;
            packet.readValue(value);
            lua_pushlstring(L, value.data(), value.size());
        }else if (type == PacketValue::VECTOR2){
            Vector2 value;
            return packet.readValue(value) && luabridge::push(L, value);
        }else if (type == PacketValue::VECTOR3){
            Vector3 value;
            return packet.readValue(value) && luabridge::push(L, value);
        }else if (type == PacketValue::VECTOR4){
            Vector4 value;
            return packet.readValue(value) && luabridge::push(L, value);
        }else if (type == PacketValue::QUATERNION){
            Quaternion value;
            return packet.readValue(value) && luabridge::push(L, value);
        }else{
            return false;
        }

        if (!packet.isValid()){
            lua_pop(L, 1);
            return false;
        }

        return true;
    }

    // a Lua function called with the sender and the RPC values
    class LuaRpc : public LuaFunctionBase {
    public:
        LuaRpc(lua_State* vm): LuaFunctionBase(vm){ }

        void operator()(int sender, Packet& packet){
            if (!can_call(maxRpcValues + 1))
                return;

            push_function(m_vm, m_func);
            lua_pushinteger(m_vm, sender);

            int values = 0;
            while (packet.getRemaining() > 0){
                if (values == maxRpcValues || !pushRpcValue(m_vm, packet)){
                    lua_pop(m_vm, values + 2);
                    Log::error("Network: wrong values in an RPC from peer %i", sender);
                    return;
                }
                values++;
            }

            call(values + 1);
        }
    };

    // method(self, sender, values...)
    int callLuaRpcMethod(lua_State* L){
        lua_pushvalue(L, lua_upvalueindex(1));
        lua_insert(L, 1);
        lua_pushvalue(L, lua_upvalueindex(2));
        lua_insert(L, 2);
        lua_call(L, lua_gettop(L) - 1, 0);

        return 0;
    }

    // registerRpc(name, function) or registerRpc(name, script, methodName)
    int registerLuaRpc(lua_State* L){
        const char* name = luaL_checkstring(L, 1);
        bool method = lua_istable(L, 2);

        if (method){
            const char* methodName = luaL_checkstring(L, 3);
            if (lua_getfield(L, 2, methodName) != LUA_TFUNCTION)
                return luaL_error(L, "Network.registerRpc: method '%s' not found on script", methodName);
            lua_pushvalue(L, 2);
            lua_pushcclosure(L, callLuaRpcMethod, 2);
        }else{
            luaL_checktype(L, 2, LUA_TFUNCTION);
            lua_pushvalue(L, 2);
        }

        // the tag of RegisterEvent, so the RPC goes away with the script
        std::string tag;
        if (method){
            tag = "Rpc_" + std::to_string(reinterpret_cast<std::uintptr_t>(lua_topointer(L, 2))) + "_" + name;
        }
        Network::registerRawRpc(name, LuaRpc(L), tag);

        return 0;
    }

    // false for a value that an RPC can't carry
    bool writeRpcValue(lua_State* L, int index, Packet& values){
        int type = lua_type(L, index);

        if (type == LUA_TNIL){
            values.writeNil();
        }else if (type == LUA_TBOOLEAN){
            values.writeValue(lua_toboolean(L, index) != 0);
        }else if (type == LUA_TNUMBER && lua_isinteger(L, index)){
            values.writeValue((long long)lua_tointeger(L, index));
        }else if (type == LUA_TNUMBER){
            values.writeValue((double)lua_tonumber(L, index));
        }else if (type == LUA_TSTRING){
            size_t size = 0;
            const char* text = lua_tolstring(L, index, &size);
            values.writeValue(std::string(text, size));
        }else if (luabridge::isInstance<Vector2>(L, index)){
            values.writeValue(*luabridge::get<Vector2>(L, index));
        }else if (luabridge::isInstance<Vector3>(L, index)){
            values.writeValue(*luabridge::get<Vector3>(L, index));
        }else if (luabridge::isInstance<Vector4>(L, index)){
            values.writeValue(*luabridge::get<Vector4>(L, index));
        }else if (luabridge::isInstance<Quaternion>(L, index)){
            values.writeValue(*luabridge::get<Quaternion>(L, index));
        }else{
            return false;
        }

        return true;
    }

    int sendLuaRpc(lua_State* L, NetworkDelivery delivery){
        int target = (int)luaL_checkinteger(L, 1);
        const char* name = luaL_checkstring(L, 2);

        int invalid = 0;
        bool sent = false;
        // a Lua error skips destructors, raised after the packet is gone
        {
            Packet values;
            for (int i = 3; i <= lua_gettop(L) && invalid == 0; i++){
                if (!writeRpcValue(L, i, values)){
                    invalid = i;
                }
            }
            if (invalid == 0){
                sent = Network::sendRpc(target, name, values, delivery);
            }
        }
        if (invalid != 0)
            return luaL_argerror(L, invalid, "an RPC sends nil, booleans, numbers, strings, vectors and quaternions");

        lua_pushboolean(L, sent);

        return 1;
    }

    // without arguments returns script[name], with one sets it and calls the method
    int accessLuaSync(lua_State* L){
        bool reading = (lua_gettop(L) == 0);

        lua_pushvalue(L, lua_upvalueindex(2));
        lua_gettable(L, lua_upvalueindex(1));
        if (reading || lua_compare(L, 1, 2, LUA_OPEQ)){
            return reading ? 1 : 0;
        }

        lua_pushvalue(L, lua_upvalueindex(2));
        lua_pushvalue(L, 1);
        lua_settable(L, lua_upvalueindex(1));

        // method(self, value, oldValue)
        if (lua_isstring(L, lua_upvalueindex(3))){
            lua_pushvalue(L, lua_upvalueindex(3));
            lua_gettable(L, lua_upvalueindex(1));
            lua_pushvalue(L, lua_upvalueindex(1));
            lua_pushvalue(L, 1);
            lua_pushvalue(L, 2);
            lua_call(L, 3, 0);
        }

        return 0;
    }

    // the field of a script that the clients take from the server
    class LuaSync : public LuaFunctionBase {
    private:
        bool warned = false;

    public:
        LuaSync(lua_State* vm): LuaFunctionBase(vm){ }

        void read(Packet& packet){
            if (!can_call(0))
                return;

            push_function(m_vm, m_func);
            call(0, 1);
            if (!writeRpcValue(m_vm, lua_gettop(m_vm), packet)){
                packet.writeNil();
                if (!warned){
                    Log::error("Network.sync: a %s can't be sent, the clients get nil", luaL_typename(m_vm, -1));
                    warned = true;
                }
            }
            lua_pop(m_vm, 1);
        }

        void write(Packet& packet){
            if (!can_call(1))
                return;

            push_function(m_vm, m_func);
            if (!pushRpcValue(m_vm, packet)){
                lua_pop(m_vm, 1);
                return;
            }
            call(1);
        }
    };

    // sync(script, name [, methodName])
    int registerLuaSync(lua_State* L){
        luaL_checktype(L, 1, LUA_TTABLE);
        const char* name = luaL_checkstring(L, 2);
        // without a method the third value is nil, not what is pushed below
        lua_settop(L, 3);
        if (!lua_isnil(L, 3)){
            const char* method = luaL_checkstring(L, 3);
            if (lua_getfield(L, 1, method) != LUA_TFUNCTION)
                return luaL_error(L, "Network.sync: method '%s' not found on script", method);
            lua_pop(L, 1);
        }

        lua_getfield(L, 1, "scene");
        lua_getfield(L, 1, "entity");
        if (!luabridge::isInstance<Scene>(L, -2) || !lua_isinteger(L, -1))
            return luaL_error(L, "Network.sync: the first argument is the script, self");
        Scene* scene = *luabridge::get<Scene*>(L, -2);
        Entity entity = (Entity)lua_tointeger(L, -1);

        lua_pushvalue(L, 1);
        lua_pushvalue(L, 2);
        lua_pushvalue(L, 3);
        lua_pushcclosure(L, accessLuaSync, 3);

        LuaSync sync(L);
        std::string tag = "Sync_" + std::to_string(reinterpret_cast<std::uintptr_t>(lua_topointer(L, 1))) + "_" + name;
        Network::syncRaw(scene, entity, name, [sync](Packet& packet) mutable { sync.read(packet); },
            [sync](Packet& packet) mutable { sync.write(packet); }, tag);

        return 0;
    }

    int sendReliableLuaRpc(lua_State* L){
        return sendLuaRpc(L, NetworkDelivery::RELIABLE);
    }

    int sendUnreliableLuaRpc(lua_State* L){
        return sendLuaRpc(L, NetworkDelivery::UNRELIABLE);
    }

    int getLuaPeers(lua_State* L){
        std::vector<int> peers = Network::getPeers();

        lua_createtable(L, (int)peers.size(), 0);
        for (size_t i = 0; i < peers.size(); i++){
            lua_pushinteger(L, peers[i]);
            lua_rawseti(L, -2, (lua_Integer)i + 1);
        }

        return 1;
    }

    int getLuaFoundHosts(lua_State* L){
        std::vector<NetworkHost> hosts = Network::getFoundHosts();

        lua_createtable(L, (int)hosts.size(), 0);
        for (size_t i = 0; i < hosts.size(); i++){
            lua_createtable(L, 0, 3);
            lua_pushlstring(L, hosts[i].address.data(), hosts[i].address.size());
            lua_setfield(L, -2, "address");
            lua_pushinteger(L, hosts[i].port);
            lua_setfield(L, -2, "port");
            lua_pushlstring(L, hosts[i].info.data(), hosts[i].info.size());
            lua_setfield(L, -2, "info");
            lua_rawseti(L, -2, (lua_Integer)i + 1);
        }

        return 1;
    }

    // NativePlugin.call(plugin, method, ...)
    int callLuaPlugin(lua_State* L){
        const char* plugin = luaL_checkstring(L, 1);
        const char* method = luaL_checkstring(L, 2);

        int invalid = 0;
        // a Lua error skips destructors, raised after the values are gone
        {
            std::vector<PluginValue> args;
            for (int i = 3; i <= lua_gettop(L) && invalid == 0; i++){
                auto value = luabridge::Stack<PluginValue>::get(L, i);
                if (value){
                    args.push_back(*value);
                }else{
                    invalid = i;
                }
            }
            if (invalid == 0){
                if (!luabridge::push(L, NativePlugin::callArgs(plugin, method, args)))
                    lua_pushnil(L);
            }
        }
        if (invalid != 0)
            return luaL_argerror(L, invalid, "a plugin takes nil, booleans, numbers and strings");

        return 1;
    }

    // scene:destroyEntities(list), the sequence part in order
    int destroyLuaEntities(lua_State* L){
        int invalid = 0;
        // a C++ exception must not unwind through Lua
        bool failed = false;
        char failure[256] = "C++ exception";
        // a Lua error skips destructors, raised after the values are gone
        try{
            auto self = luabridge::Stack<EntityRegistry*>::get(L, 1);
            if (!self || !*self){
                invalid = 1;
            }else if (!lua_istable(L, 2)){
                invalid = 2;
            }else{
                std::vector<Entity> entities;
                const lua_Integer count = (lua_Integer)lua_rawlen(L, 2);
                for (lua_Integer i = 1; i <= count && invalid == 0; i++){
                    lua_rawgeti(L, 2, i);
                    int isInteger = 0;
                    lua_Integer id = lua_tointegerx(L, -1, &isInteger);
                    if (lua_type(L, -1) != LUA_TNUMBER || !isInteger || id < 0 ||
                            id > (lua_Integer)std::numeric_limits<Entity>::max()){
                        invalid = 2;
                    }else{
                        entities.push_back((Entity)id);
                    }
                    lua_pop(L, 1);
                }
                if (invalid == 0){
                    (*self)->destroyEntities(std::move(entities));
                }
            }
        }catch (const std::exception& e){
            failed = true;
            if (e.what()[0] != '\0'){
                snprintf(failure, sizeof(failure), "%s", e.what());
            }
        }catch (...){
            failed = true;
        }
        if (invalid == 1)
            return luaL_argerror(L, 1, "a scene or entity registry");
        if (invalid == 2)
            return luaL_argerror(L, 2, "a list of entities");
        if (failed)
            return luaL_error(L, "destroyEntities: %s", failure);

        return 0;
    }
}

void LuaBinding::registerCoreClasses(lua_State *L){
    luabridge::getGlobalNamespace(L)
        .beginNamespace("Scaling")
        .addVariable("FITWIDTH", Scaling::FITWIDTH)
        .addVariable("FITHEIGHT", Scaling::FITHEIGHT)
        .addVariable("LETTERBOX", Scaling::LETTERBOX)
        .addVariable("CROP", Scaling::CROP)
        .addVariable("EXPAND", Scaling::EXPAND)
        .addVariable("STRETCH", Scaling::STRETCH)
        .addVariable("NATIVE", Scaling::NATIVE)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("Platform")
        .addVariable("MacOS", Platform::MacOS)
        .addVariable("iOS", Platform::iOS)
        .addVariable("Web", Platform::Web)
        .addVariable("Android", Platform::Android)
        .addVariable("Linux", Platform::Linux)
        .addVariable("Windows", Platform::Windows)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("GraphicBackend")
        .addVariable("GLCORE", GraphicBackend::GLCORE)
        .addVariable("GLES3", GraphicBackend::GLES3)
        .addVariable("D3D11", GraphicBackend::D3D11)
        .addVariable("METAL", GraphicBackend::METAL)
        .addVariable("WGPU", GraphicBackend::WGPU)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("TextureStrategy")
        .addVariable("FIT", TextureStrategy::RESIZE) // deprecated
        .addVariable("RESIZE", TextureStrategy::RESIZE)
        .addVariable("NONE", TextureStrategy::NONE)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("TextureType")
        .addVariable("TEXTURE_2D", TextureType::TEXTURE_2D)
        .addVariable("TEXTURE_3D", TextureType::TEXTURE_3D)
        .addVariable("TEXTURE_CUBE", TextureType::TEXTURE_CUBE)
        .addVariable("TEXTURE_ARRAY", TextureType::TEXTURE_ARRAY)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("ColorFormat")
        .addVariable("RED", ColorFormat::RED)
        .addVariable("RGBA", ColorFormat::RGBA)
        .addVariable("RGB9E5", ColorFormat::RGB9E5)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("PrimitiveType")
        .addVariable("TRIANGLES", PrimitiveType::TRIANGLES)
        .addVariable("TRIANGLE_STRIP", PrimitiveType::TRIANGLE_STRIP)
        .addVariable("POINTS", PrimitiveType::POINTS)
        .addVariable("LINES", PrimitiveType::LINES)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("CullingMode")
        .addVariable("BACK", CullingMode::BACK)
        .addVariable("FRONT", CullingMode::FRONT)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("WindingOrder")
        .addVariable("CCW", WindingOrder::CCW)
        .addVariable("CW", WindingOrder::CW)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("MaterialAlphaMode")
        .addVariable("AUTO", MaterialAlphaMode::AUTO)
        .addVariable("ALPHA_OPAQUE", MaterialAlphaMode::ALPHA_OPAQUE)
        .addVariable("MASK", MaterialAlphaMode::MASK)
        .addVariable("BLEND", MaterialAlphaMode::BLEND)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("TextureFilter")
        .addVariable("NEAREST", TextureFilter::NEAREST)
        .addVariable("LINEAR", TextureFilter::LINEAR)
        .addVariable("NEAREST_MIPMAP_NEAREST", TextureFilter::NEAREST_MIPMAP_NEAREST)
        .addVariable("NEAREST_MIPMAP_LINEAR", TextureFilter::NEAREST_MIPMAP_LINEAR)
        .addVariable("LINEAR_MIPMAP_NEAREST", TextureFilter::LINEAR_MIPMAP_NEAREST)
        .addVariable("LINEAR_MIPMAP_LINEAR", TextureFilter::LINEAR_MIPMAP_LINEAR)
        .addVariable("LINEAR_MIPMAP_ANISOTROPIC", TextureFilter::LINEAR_MIPMAP_ANISOTROPIC)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("TextureWrap")
        .addVariable("REPEAT", TextureWrap::REPEAT)
        .addVariable("MIRRORED_REPEAT", TextureWrap::MIRRORED_REPEAT)
        .addVariable("CLAMP_TO_EDGE", TextureWrap::CLAMP_TO_EDGE)
        .addVariable("CLAMP_TO_BORDER", TextureWrap::CLAMP_TO_BORDER)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("TextureAlphaBorder")
        .addVariable("AUTO", TextureAlphaBorder::AUTO)
        .addVariable("FIX", TextureAlphaBorder::FIX)
        .addVariable("KEEP", TextureAlphaBorder::KEEP)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("AdMobFormat")
        .addVariable("BANNER", AdMobFormat::BANNER)
        .addVariable("INTERSTITIAL", AdMobFormat::INTERSTITIAL)
        .addVariable("REWARDED", AdMobFormat::REWARDED)
        .addVariable("REWARDED_INTERSTITIAL", AdMobFormat::REWARDED_INTERSTITIAL)
        .addVariable("APP_OPEN", AdMobFormat::APP_OPEN)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("AdMobBannerSize")
        .addVariable("ADAPTIVE", AdMobBannerSize::ADAPTIVE)
        .addVariable("BANNER", AdMobBannerSize::BANNER)
        .addVariable("LARGE_BANNER", AdMobBannerSize::LARGE_BANNER)
        .addVariable("MEDIUM_RECTANGLE", AdMobBannerSize::MEDIUM_RECTANGLE)
        .addVariable("FULL_BANNER", AdMobBannerSize::FULL_BANNER)
        .addVariable("LEADERBOARD", AdMobBannerSize::LEADERBOARD)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("AdMobBannerPosition")
        .addVariable("TOP", AdMobBannerPosition::TOP)
        .addVariable("BOTTOM", AdMobBannerPosition::BOTTOM)
        .addVariable("TOP_LEFT", AdMobBannerPosition::TOP_LEFT)
        .addVariable("TOP_RIGHT", AdMobBannerPosition::TOP_RIGHT)
        .addVariable("BOTTOM_LEFT", AdMobBannerPosition::BOTTOM_LEFT)
        .addVariable("BOTTOM_RIGHT", AdMobBannerPosition::BOTTOM_RIGHT)
        .addVariable("CENTER", AdMobBannerPosition::CENTER)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("AdMobRating")
        .addVariable("UNSPECIFIED", AdMobRating::UNSPECIFIED)
        .addVariable("GENERAL", AdMobRating::GENERAL)
        .addVariable("PARENTAL_GUIDANCE", AdMobRating::PARENTAL_GUIDANCE)
        .addVariable("TEEN", AdMobRating::TEEN)
        .addVariable("MATURE_AUDIENCE", AdMobRating::MATURE_AUDIENCE)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("AdMobAgeRestriction")
        .addVariable("UNSPECIFIED", AdMobAgeRestriction::UNSPECIFIED)
        .addVariable("CHILD", AdMobAgeRestriction::CHILD)
        .addVariable("TEEN", AdMobAgeRestriction::TEEN)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("AdMobPersonalization")
        .addVariable("DEFAULT", AdMobPersonalization::DEFAULT)
        .addVariable("ENABLED", AdMobPersonalization::ENABLED)
        .addVariable("DISABLED", AdMobPersonalization::DISABLED)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("AdMobConsentStatus")
        .addVariable("UNKNOWN", AdMobConsentStatus::UNKNOWN)
        .addVariable("REQUIRED", AdMobConsentStatus::REQUIRED)
        .addVariable("NOT_REQUIRED", AdMobConsentStatus::NOT_REQUIRED)
        .addVariable("OBTAINED", AdMobConsentStatus::OBTAINED)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("AdMobDebugGeography")
        .addVariable("DISABLED", AdMobDebugGeography::DISABLED)
        .addVariable("EEA", AdMobDebugGeography::EEA)
        .addVariable("REGULATED_US_STATE", AdMobDebugGeography::REGULATED_US_STATE)
        .addVariable("OTHER", AdMobDebugGeography::OTHER)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("AdMobPrecision")
        .addVariable("UNKNOWN", AdMobPrecision::UNKNOWN)
        .addVariable("ESTIMATED", AdMobPrecision::ESTIMATED)
        .addVariable("PUBLISHER_PROVIDED", AdMobPrecision::PUBLISHER_PROVIDED)
        .addVariable("PRECISE", AdMobPrecision::PRECISE)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("ProductType")
        .addVariable("INAPP", ProductType::INAPP)
        .addVariable("SUBS", ProductType::SUBS)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("PurchaseState")
        .addVariable("UNSPECIFIED", PurchaseState::UNSPECIFIED)
        .addVariable("PURCHASED", PurchaseState::PURCHASED)
        .addVariable("PENDING", PurchaseState::PENDING)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("BillingResponse")
        .addVariable("SERVICE_TIMEOUT", BillingResponse::SERVICE_TIMEOUT)
        .addVariable("FEATURE_NOT_SUPPORTED", BillingResponse::FEATURE_NOT_SUPPORTED)
        .addVariable("SERVICE_DISCONNECTED", BillingResponse::SERVICE_DISCONNECTED)
        .addVariable("OK", BillingResponse::OK)
        .addVariable("USER_CANCELED", BillingResponse::USER_CANCELED)
        .addVariable("SERVICE_UNAVAILABLE", BillingResponse::SERVICE_UNAVAILABLE)
        .addVariable("BILLING_UNAVAILABLE", BillingResponse::BILLING_UNAVAILABLE)
        .addVariable("ITEM_UNAVAILABLE", BillingResponse::ITEM_UNAVAILABLE)
        .addVariable("DEVELOPER_ERROR", BillingResponse::DEVELOPER_ERROR)
        .addVariable("FATAL_ERROR", BillingResponse::FATAL_ERROR)
        .addVariable("ITEM_ALREADY_OWNED", BillingResponse::ITEM_ALREADY_OWNED)
        .addVariable("ITEM_NOT_OWNED", BillingResponse::ITEM_NOT_OWNED)
        .addVariable("NETWORK_ERROR", BillingResponse::NETWORK_ERROR)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("RecurrenceMode")
        .addVariable("INFINITE_RECURRING", RecurrenceMode::INFINITE_RECURRING)
        .addVariable("FINITE_RECURRING", RecurrenceMode::FINITE_RECURRING)
        .addVariable("NON_RECURRING", RecurrenceMode::NON_RECURRING)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("SubscriptionReplacementMode")
        .addVariable("WITH_TIME_PRORATION", SubscriptionReplacementMode::WITH_TIME_PRORATION)
        .addVariable("CHARGE_PRORATED_PRICE", SubscriptionReplacementMode::CHARGE_PRORATED_PRICE)
        .addVariable("WITHOUT_PRORATION", SubscriptionReplacementMode::WITHOUT_PRORATION)
        .addVariable("CHARGE_FULL_PRICE", SubscriptionReplacementMode::CHARGE_FULL_PRICE)
        .addVariable("DEFERRED", SubscriptionReplacementMode::DEFERRED)
        .addVariable("KEEP_EXISTING", SubscriptionReplacementMode::KEEP_EXISTING)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("NetworkState")
        .addVariable("OFFLINE", NetworkState::OFFLINE)
        .addVariable("CONNECTING", NetworkState::CONNECTING)
        .addVariable("CONNECTED", NetworkState::CONNECTED)
        .addVariable("HOSTING", NetworkState::HOSTING)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("WebPortalType")
        .addVariable("NONE", WebPortalType::NONE)
        .addVariable("CRAZYGAMES", WebPortalType::CRAZYGAMES)
        .addVariable("POKI", WebPortalType::POKI)
        .addVariable("GAMEDISTRIBUTION", WebPortalType::GAMEDISTRIBUTION)
        .addVariable("YANDEX", WebPortalType::YANDEX)
        .addVariable("YOUTUBE", WebPortalType::YOUTUBE)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("WebPortalAdType")
        .addVariable("MIDGAME", WebPortalAdType::MIDGAME)
        .addVariable("REWARDED", WebPortalAdType::REWARDED)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("WebPortalEnvironment")
        .addVariable("UNINITIALIZED", WebPortalEnvironment::UNINITIALIZED)
        .addVariable("DISABLED", WebPortalEnvironment::DISABLED)
        .addVariable("LOCAL", WebPortalEnvironment::LOCAL)
        .addVariable("PORTAL", WebPortalEnvironment::PORTAL)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("CursorType")
        .addVariable("ARROW", CursorType::ARROW)
        .addVariable("IBEAM", CursorType::IBEAM)
        .addVariable("CROSSHAIR", CursorType::CROSSHAIR)
        .addVariable("POINTING_HAND", CursorType::POINTING_HAND)
        .addVariable("RESIZE_EW", CursorType::RESIZE_EW)
        .addVariable("RESIZE_NS", CursorType::RESIZE_NS)
        .addVariable("RESIZE_NWSE", CursorType::RESIZE_NWSE)
        .addVariable("RESIZE_NESW", CursorType::RESIZE_NESW)
        .addVariable("RESIZE_ALL", CursorType::RESIZE_ALL)
        .addVariable("NOT_ALLOWED", CursorType::NOT_ALLOWED)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("MouseMode")
        .addVariable("NORMAL", MouseMode::NORMAL)
        .addVariable("HIDDEN", MouseMode::HIDDEN)
        .addVariable("CAPTURED", MouseMode::CAPTURED)
        .addVariable("CONFINED", MouseMode::CONFINED)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("NavigationDirection")
        .addVariable("NONE", NavigationDirection::NONE)
        .addVariable("UP", NavigationDirection::UP)
        .addVariable("DOWN", NavigationDirection::DOWN)
        .addVariable("LEFT", NavigationDirection::LEFT)
        .addVariable("RIGHT", NavigationDirection::RIGHT)
        .addVariable("NEXT", NavigationDirection::NEXT)
        .addVariable("PREVIOUS", NavigationDirection::PREVIOUS)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("ResourceLoadState")
        .addVariable("NotStarted", ResourceLoadState::NotStarted)
        .addVariable("Loading", ResourceLoadState::Loading)
        .addVariable("Finished", ResourceLoadState::Finished)
        .addVariable("Failed", ResourceLoadState::Failed)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("LightState")
        .addVariable("OFF", LightState::OFF)
        .addVariable("ON", LightState::ON)
        .addVariable("AUTO", LightState::AUTO)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("ShadowQuality")
        .addVariable("NONE", ShadowQuality::NONE)
        .addVariable("LOW", ShadowQuality::LOW)
        .addVariable("MEDIUM", ShadowQuality::MEDIUM)
        .addVariable("HIGH", ShadowQuality::HIGH)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("FilterPath")
        .addVariable("AUTO", FilterPath::AUTO)
        .addVariable("FRAGMENT", FilterPath::FRAGMENT)
        .addVariable("COMPUTE", FilterPath::COMPUTE)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("ToneMapping")
        .addVariable("NONE", ToneMapping::NONE)
        .addVariable("REINHARD", ToneMapping::REINHARD)
        .addVariable("ACES", ToneMapping::ACES)
        .addVariable("AGX", ToneMapping::AGX)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("UIEventState")
        .addVariable("NOT_SET", UIEventState::NOT_SET)
        .addVariable("ENABLED", UIEventState::ENABLED)
        .addVariable("DISABLED", UIEventState::DISABLED)
        .endNamespace();

    // only the types that can have a scene default shader
    luabridge::getGlobalNamespace(L)
        .beginNamespace("ShaderType")
        .addVariable("MESH", ShaderType::MESH)
        .addVariable("UI", ShaderType::UI)
        .addVariable("SKYBOX", ShaderType::SKYBOX)
        .addVariable("POINTS", ShaderType::POINTS)
        .addVariable("LINES", ShaderType::LINES)
        .addVariable("WATER", ShaderType::WATER)
        .endNamespace();

    luabridge::getGlobalNamespace(L)
        .beginNamespace("EntityPool")
        .addVariable("User", EntityPool::User)
        .addVariable("System", EntityPool::System)
        .endNamespace();

    // The "no entity" sentinel, mirroring the C++ NULL_ENTITY macro. Scene:findEntity
    // returns this when no match is found.
    luabridge::getGlobalNamespace(L)
        .addVariable("NULL_ENTITY", static_cast<Entity>(NULL_ENTITY));

    luabridge::getGlobalNamespace(L)
        .beginClass<Engine::FrameStats>("FrameStats")
        .addProperty("drawCalls", &Engine::FrameStats::drawCalls)
        .addProperty("instances", &Engine::FrameStats::instances)
        .addProperty("triangles", &Engine::FrameStats::triangles)
        .addProperty("loadingTime", &Engine::FrameStats::loadingTime)
        .addProperty("longestLoad", &Engine::FrameStats::longestLoad)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<Engine>("Engine")

        .addStaticProperty("scene", &Engine::getScene, &Engine::setScene)
        .addStaticFunction("setScene", &Engine::setScene)
        .addStaticFunction("getScene", &Engine::getScene)
        .addStaticFunction("addSceneLayer", &Engine::addSceneLayer)
        .addStaticFunction("executeSceneOnce", &Engine::executeSceneOnce)
        .addStaticFunction("removeScene", &Engine::removeScene)
        .addStaticFunction("removeAllSceneLayers", &Engine::removeAllSceneLayers)
        .addStaticFunction("removeAllScenes", &Engine::removeAllScenes)
        .addStaticFunction("isSceneRunning", &Engine::isSceneRunning)
        .addStaticFunction("hasScenesToExecuteOnce", &Engine::hasScenesToExecuteOnce)
        .addStaticFunction("getMainScene", &Engine::getMainScene)
        .addStaticFunction("getLastScene", &Engine::getLastScene)
        .addStaticFunction("pauseGameEvents", &Engine::pauseGameEvents)
        .addStaticProperty("canvasWidth", &Engine::getCanvasWidth)
        .addStaticProperty("canvasHeight", &Engine::getCanvasHeight)
        .addStaticFunction("setCanvasSize", &Engine::setCanvasSize)
        .addStaticProperty("preferredCanvasWidth", &Engine::getPreferredCanvasWidth)
        .addStaticProperty("preferredCanvasHeight", &Engine::getPreferredCanvasHeight)
        .addStaticProperty("viewRect", &Engine::getViewRect)
        .addStaticProperty("safeArea", &Engine::getSafeArea)
        .addStaticProperty("integerScaleRenderSize", &Engine::getIntegerScaleRenderSize)
        .addStaticProperty("scalingMode", &Engine::getScalingMode, &Engine::setScalingMode)
        .addStaticProperty("textureStrategy", &Engine::getTextureStrategy, &Engine::setTextureStrategy)
        .addStaticProperty("vulkanUploadBudgetMiB", &Engine::getVulkanUploadBudgetMiB, &Engine::setVulkanUploadBudgetMiB)
        .addStaticProperty("maxAnisotropy", &Engine::getMaxAnisotropy, &Engine::setMaxAnisotropy)
        .addStaticProperty("callMouseInTouchEvent", &Engine::isCallMouseInTouchEvent, &Engine::setCallMouseInTouchEvent)
        .addStaticProperty("callTouchInMouseEvent", &Engine::isCallTouchInMouseEvent, &Engine::setCallTouchInMouseEvent)
        .addStaticFunction("setCallTouchInMouseEvent", &Engine::setCallTouchInMouseEvent)
        .addStaticProperty("useDegrees", &Engine::isUseDegrees, &Engine::setUseDegrees)
        .addStaticProperty("allowEventsOutCanvas", &Engine::isAllowEventsOutCanvas, &Engine::setAllowEventsOutCanvas)
        .addStaticProperty("ignoreEventsHandledByUI", &Engine::isIgnoreEventsHandledByUI, &Engine::setIgnoreEventsHandledByUI)
        .addStaticFunction("isUIEventReceived", &Engine::isUIEventReceived)
        .addStaticProperty("updateTime", &Engine::getUpdateTime, &Engine::setUpdateTime)
        .addStaticFunction("setUpdateTimeMS", &Engine::setUpdateTimeMS)
        .addStaticProperty("interpolationAlpha", &Engine::getInterpolationAlpha)
        .addStaticProperty("mouseCursor", &Engine::getMouseCursor, &Engine::setMouseCursor)
        .addStaticProperty("mouseMode", &Engine::getMouseMode, &Engine::setMouseMode)
        .addStaticFunction("setMousePosition", &Engine::setMousePosition)
        .addStaticProperty("platform", &Engine::getPlatform)
        .addStaticProperty("graphicBackend", &Engine::getGraphicBackend)
        .addStaticProperty("openGL", &Engine::isOpenGL)
        .addStaticProperty("framerate", &Engine::getFramerate)
        .addStaticProperty("frameStats", &Engine::getFrameStats)
        .addStaticProperty("deltatime", &Engine::getDeltatime)
        .addStaticProperty("systemTime", &Engine::getSystemTime)
        .addStaticProperty("asyncLoading", &Engine::isAsyncLoading, &Engine::setAsyncLoading)
        .addStaticProperty("resourceLoadingBudget", &Engine::getResourceLoadingBudget, &Engine::setResourceLoadingBudget)
        .addStaticFunction("startAsyncThread", &Engine::startAsyncThread)
        .addStaticFunction("commitThreadQueue", &Engine::commitThreadQueue)
        .addStaticFunction("endAsyncThread", &Engine::endAsyncThread)
        .addStaticFunction("isAsyncThread", &Engine::isAsyncThread)
        .addStaticFunction("isViewLoaded", &Engine::isViewLoaded)
        .addStaticFunction("setMaxResourceLoadingThreads", &Engine::setMaxResourceLoadingThreads)
        .addStaticFunction("getQueuedResourceCount", &Engine::getQueuedResourceCount)
        .addStaticProperty("framebuffer", &Engine::getFramebuffer, &Engine::setFramebuffer)
        .addStaticFunction("clearAllSubscriptions", &Engine::clearAllSubscriptions)
        .addStaticFunction("clearComponentSubscriptions", &Engine::clearComponentSubscriptions)

        .addStaticProperty("onViewLoaded", [] () { return &Engine::onViewLoaded; }, [] (lua_State* L) { Engine::onViewLoaded = L; })
        .addStaticProperty("onCanvasChanged", [] () { return &Engine::onViewChanged; }, [] (lua_State* L) { Engine::onViewChanged = L; })
        .addStaticProperty("onViewDestroyed", [] () { return &Engine::onViewDestroyed; }, [] (lua_State* L) { Engine::onViewDestroyed = L; })
        .addStaticProperty("onDraw", [] () { return &Engine::onDraw; }, [] (lua_State* L) { Engine::onDraw = L; })
        .addStaticProperty("onUpdate", [] () { return &Engine::onUpdate; }, [] (lua_State* L) { Engine::onUpdate = L; })
        .addStaticProperty("onFixedUpdate", [] () { return &Engine::onFixedUpdate; }, [] (lua_State* L) { Engine::onFixedUpdate = L; })
        .addStaticProperty("onPostUpdate", [] () { return &Engine::onPostUpdate; }, [] (lua_State* L) { Engine::onPostUpdate = L; })
        .addStaticProperty("onPause", [] () { return &Engine::onPause; }, [] (lua_State* L) { Engine::onPause = L; })
        .addStaticProperty("onResume", [] () { return &Engine::onResume; }, [] (lua_State* L) { Engine::onResume = L; })
        .addStaticProperty("onShutdown", [] () { return &Engine::onShutdown; }, [] (lua_State* L) { Engine::onShutdown = L; })
        .addStaticProperty("onSceneLoaded", [] () { return &Engine::onSceneLoaded; }, [] (lua_State* L) { Engine::onSceneLoaded = L; })
        .addStaticProperty("onTouchStart", [] () { return &Engine::onTouchStart; }, [] (lua_State* L) { Engine::onTouchStart = L; })
        .addStaticProperty("onTouchEnd", [] () { return &Engine::onTouchEnd; }, [] (lua_State* L) { Engine::onTouchEnd = L; })
        .addStaticProperty("onTouchMove", [] () { return &Engine::onTouchMove; }, [] (lua_State* L) { Engine::onTouchMove = L; })
        .addStaticProperty("onTouchCancel", [] () { return &Engine::onTouchCancel; }, [] (lua_State* L) { Engine::onTouchCancel = L; })
        .addStaticProperty("onMouseDown", [] () { return &Engine::onMouseDown; }, [] (lua_State* L) { Engine::onMouseDown = L; })
        .addStaticProperty("onMouseUp", [] () { return &Engine::onMouseUp; }, [] (lua_State* L) { Engine::onMouseUp = L; })
        .addStaticProperty("onMouseScroll", [] () { return &Engine::onMouseScroll; }, [] (lua_State* L) { Engine::onMouseScroll = L; })
        .addStaticProperty("onMouseMove", [] () { return &Engine::onMouseMove; }, [] (lua_State* L) { Engine::onMouseMove = L; })
        .addStaticProperty("onMouseEnter", [] () { return &Engine::onMouseEnter; }, [] (lua_State* L) { Engine::onMouseEnter = L; })
        .addStaticProperty("onMouseLeave", [] () { return &Engine::onMouseLeave; }, [] (lua_State* L) { Engine::onMouseLeave = L; })
        .addStaticProperty("onKeyDown", [] () { return &Engine::onKeyDown; }, [] (lua_State* L) { Engine::onKeyDown = L; })
        .addStaticProperty("onKeyUp", [] () { return &Engine::onKeyUp; }, [] (lua_State* L) { Engine::onKeyUp = L; })
        .addStaticProperty("onCharInput", [] () { return &Engine::onCharInput; }, [] (lua_State* L) { Engine::onCharInput = L; })
        .addStaticProperty("onGamepadConnect", [] () { return &Engine::onGamepadConnect; }, [] (lua_State* L) { Engine::onGamepadConnect = L; })
        .addStaticProperty("onGamepadDisconnect", [] () { return &Engine::onGamepadDisconnect; }, [] (lua_State* L) { Engine::onGamepadDisconnect = L; })
        .addStaticProperty("onGamepadButtonDown", [] () { return &Engine::onGamepadButtonDown; }, [] (lua_State* L) { Engine::onGamepadButtonDown = L; })
        .addStaticProperty("onGamepadButtonUp", [] () { return &Engine::onGamepadButtonUp; }, [] (lua_State* L) { Engine::onGamepadButtonUp = L; })
        .addStaticProperty("onGamepadAxisMove", [] () { return &Engine::onGamepadAxisMove; }, [] (lua_State* L) { Engine::onGamepadAxisMove = L; })
        .addStaticProperty("onActionDown", [] () { return &Engine::onActionDown; }, [] (lua_State* L) { Engine::onActionDown = L; })
        .addStaticProperty("onActionUp", [] () { return &Engine::onActionUp; }, [] (lua_State* L) { Engine::onActionUp = L; })

        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<PostProcessPass>("PostProcessPass")
        .addConstructor<void (*) (void)>()
        .addProperty("shader", &PostProcessPass::shader, &PostProcessPass::shader)
        .addProperty("enabled", &PostProcessPass::enabled, &PostProcessPass::enabled)
        .addFunction("setUniform",
            luabridge::overload<const std::string&, const Vector4&>(&PostProcessPass::setUniform),
            luabridge::overload<const std::string&, const Vector3&>(&PostProcessPass::setUniform),
            luabridge::overload<const std::string&, const Vector2&>(&PostProcessPass::setUniform),
            luabridge::overload<const std::string&, float>(&PostProcessPass::setUniform))
        .addFunction("getUniform", &PostProcessPass::getUniform)
        .addFunction("removeUniform", &PostProcessPass::removeUniform)
        .addFunction("setTexture", &PostProcessPass::setTexture)
        .addFunction("getTexture", &PostProcessPass::getTexture)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<SceneManager>("SceneManager")
        .addStaticFunction("registerScene",
            luabridge::overload<uint32_t, const std::string&, std::function<void()>>(&SceneManager::registerScene),
            luabridge::overload<uint32_t, const std::string&, std::function<void()>, std::function<void()>>(&SceneManager::registerScene))
        .addStaticFunction("loadScene", 
            luabridge::overload<uint32_t>(&SceneManager::loadScene),
            luabridge::overload<const std::string&>(&SceneManager::loadScene))
        .addStaticFunction("addChildScene",
            luabridge::overload<uint32_t>(&SceneManager::addChildScene),
            luabridge::overload<const std::string&>(&SceneManager::addChildScene))
        .addStaticFunction("removeChildScene",
            luabridge::overload<uint32_t>(&SceneManager::removeChildScene),
            luabridge::overload<const std::string&>(&SceneManager::removeChildScene))
        .addStaticFunction("getSceneId", &SceneManager::getSceneId)
        .addStaticFunction("getSceneName", &SceneManager::getSceneName)
        .addStaticFunction("getSceneNames", &SceneManager::getSceneNames)
        .addStaticProperty("sceneCount", &SceneManager::getSceneCount)
        .addStaticProperty("currentSceneId", &SceneManager::getCurrentSceneId)
        .addStaticProperty("currentSceneName", &SceneManager::getCurrentSceneName)
        .addStaticProperty("loadPending", &SceneManager::isLoadPending)
        .addStaticFunction("setLoadingScene",
            luabridge::overload<uint32_t>(&SceneManager::setLoadingScene),
            luabridge::overload<const std::string&>(&SceneManager::setLoadingScene))
        .addStaticProperty("loadingSceneId", &SceneManager::getLoadingSceneId)
        .addStaticProperty("loadingDelay", &SceneManager::getLoadingDelay, &SceneManager::setLoadingDelay)
        .addStaticProperty("loadingTimeout", &SceneManager::getLoadingTimeout, &SceneManager::setLoadingTimeout)
        .addStaticProperty("loading", &SceneManager::isLoading)
        .addStaticProperty("loadingProgress", &SceneManager::getLoadingProgress)
        .addStaticFunction("holdLoading", &SceneManager::holdLoading)
        .addStaticFunction("releaseLoading", &SceneManager::releaseLoading)
        .addStaticFunction("isCoveredByLoading", &SceneManager::isCoveredByLoading)
        .addStaticFunction("preloadScene",
            luabridge::overload<uint32_t>(&SceneManager::preloadScene),
            luabridge::overload<const std::string&>(&SceneManager::preloadScene))
        .addStaticFunction("getPreloadProgress",
            luabridge::overload<uint32_t>(&SceneManager::getPreloadProgress),
            luabridge::overload<const std::string&>(&SceneManager::getPreloadProgress))
        .addStaticFunction("cancelPreload",
            luabridge::overload<uint32_t>(&SceneManager::cancelPreload),
            luabridge::overload<const std::string&>(&SceneManager::cancelPreload))
        .addStaticFunction("clearAll", &SceneManager::clearAll)
        .addStaticFunction("setScenePtr", &SceneManager::setScenePtr)
        .addStaticFunction("getScenePtr", &SceneManager::getScenePtr)
        .addStaticFunction("removeScenePtr", &SceneManager::removeScenePtr)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<BundleManager>("BundleManager")
        // Lua reads a number as a string too, so the id and entity overloads have to be
        // offered before the ones taking a name
        .addStaticFunction("createBundle",
            luabridge::overload<uint32_t, Scene*>(&BundleManager::createBundle),
            luabridge::overload<uint32_t, Scene*, Entity>(&BundleManager::createBundle),
            luabridge::overload<uint32_t, Scene*, const std::string&>(&BundleManager::createBundle),
            luabridge::overload<uint32_t, const EntityHandle&>(&BundleManager::createBundle),
            luabridge::overload<const std::string&, Scene*>(&BundleManager::createBundle),
            luabridge::overload<const std::string&, Scene*, Entity>(&BundleManager::createBundle),
            luabridge::overload<const std::string&, Scene*, const std::string&>(&BundleManager::createBundle),
            luabridge::overload<const std::string&, const EntityHandle&>(&BundleManager::createBundle))
        .addStaticFunction("destroyBundle", &BundleManager::destroyBundle)
        .addStaticFunction("loadBundle", &BundleManager::loadBundle)
        .addStaticFunction("unloadBundle", &BundleManager::unloadBundle)
        .addStaticFunction("isBundleLoaded", &BundleManager::isBundleLoaded)
        .addStaticFunction("preloadBundle",
            luabridge::overload<uint32_t>(&BundleManager::preloadBundle),
            luabridge::overload<const std::string&>(&BundleManager::preloadBundle))
        .addStaticFunction("getPreloadProgress",
            luabridge::overload<uint32_t>(&BundleManager::getPreloadProgress),
            luabridge::overload<const std::string&>(&BundleManager::getPreloadProgress))
        .addStaticFunction("cancelPreload",
            luabridge::overload<uint32_t>(&BundleManager::cancelPreload),
            luabridge::overload<const std::string&>(&BundleManager::cancelPreload))
        .addStaticFunction("getBundleId", &BundleManager::getBundleId)
        .addStaticFunction("getBundleName", &BundleManager::getBundleName)
        .addStaticFunction("getBundleNames", &BundleManager::getBundleNames)
        .addStaticProperty("bundleCount", &BundleManager::getBundleCount)
        .addStaticFunction("clearAll", &BundleManager::clearAll)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void()>>("FunctionSubscribe_V")
        .addFunction("__call", &FunctionSubscribe<void()>::call)
        .addFunction("call", &FunctionSubscribe<void()>::call)
        .addFunction("add", (bool (FunctionSubscribe<void()>::*)(const std::string&, lua_State*))&FunctionSubscribe<void()>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(float)>>("FunctionSubscribe_V_F")
        .addFunction("__call", &FunctionSubscribe<void(float)>::call)
        .addFunction("call", &FunctionSubscribe<void(float)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(float)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(float)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(float,float)>>("FunctionSubscribe_V_FF")
        .addFunction("__call", &FunctionSubscribe<void(float,float)>::call)
        .addFunction("call", &FunctionSubscribe<void(float,float)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(float,float)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(float,float)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(float,float,int)>>("FunctionSubscribe_V_FFI")
        .addFunction("__call", &FunctionSubscribe<void(float,float,int)>::call)
        .addFunction("call", &FunctionSubscribe<void(float,float,int)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(float,float,int)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(float,float,int)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(int)>>("FunctionSubscribe_V_I")
        .addFunction("__call", &FunctionSubscribe<void(int)>::call)
        .addFunction("call", &FunctionSubscribe<void(int)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(int)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(int)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(int,int)>>("FunctionSubscribe_V_II")
        .addFunction("__call", &FunctionSubscribe<void(int,int)>::call)
        .addFunction("call", &FunctionSubscribe<void(int,int)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(int,int)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(int,int)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(int,int,float)>>("FunctionSubscribe_V_IIF")
        .addFunction("__call", &FunctionSubscribe<void(int,int,float)>::call)
        .addFunction("call", &FunctionSubscribe<void(int,int,float)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(int,int,float)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(int,int,float)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(int,float,float)>>("FunctionSubscribe_V_IFF")
        .addFunction("__call", &FunctionSubscribe<void(int,float,float)>::call)
        .addFunction("call", &FunctionSubscribe<void(int,float,float)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(int,float,float)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(int,float,float)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(int,float,float,int)>>("FunctionSubscribe_V_IFFI")
        .addFunction("__call", &FunctionSubscribe<void(int,float,float,int)>::call)
        .addFunction("call", &FunctionSubscribe<void(int,float,float,int)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(int,float,float,int)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(int,float,float,int)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(int,bool,int)>>("FunctionSubscribe_V_IBI")
        .addFunction("__call", &FunctionSubscribe<void(int,bool,int)>::call)
        .addFunction("call", &FunctionSubscribe<void(int,bool,int)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(int,bool,int)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(int,bool,int)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(wchar_t)>>("FunctionSubscribe_V_W")
        .addFunction("__call", &FunctionSubscribe<void(wchar_t)>::call)
        .addFunction("call", &FunctionSubscribe<void(wchar_t)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(wchar_t)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(wchar_t)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<float(float)>>("FunctionSubscribe_F_F")
        .addFunction("__call", &FunctionSubscribe<float(float)>::call)
        .addFunction("call", &FunctionSubscribe<float(float)>::call)
        .addFunction("add", (bool (FunctionSubscribe<float(float)>::*)(const std::string&, lua_State*))&FunctionSubscribe<float(float)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(int,std::string)>>("FunctionSubscribe_V_IS")
        .addFunction("__call", &FunctionSubscribe<void(int,std::string)>::call)
        .addFunction("call", &FunctionSubscribe<void(int,std::string)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(int,std::string)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(int,std::string)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(AdMobFormat)>>("FunctionSubscribe_V_AMF")
        .addFunction("__call", &FunctionSubscribe<void(AdMobFormat)>::call)
        .addFunction("call", &FunctionSubscribe<void(AdMobFormat)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(AdMobFormat)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(AdMobFormat)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(AdMobFormat,int,std::string)>>("FunctionSubscribe_V_AMFIS")
        .addFunction("__call", &FunctionSubscribe<void(AdMobFormat,int,std::string)>::call)
        .addFunction("call", &FunctionSubscribe<void(AdMobFormat,int,std::string)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(AdMobFormat,int,std::string)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(AdMobFormat,int,std::string)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(AdMobFormat,std::string,int)>>("FunctionSubscribe_V_AMFSI")
        .addFunction("__call", &FunctionSubscribe<void(AdMobFormat,std::string,int)>::call)
        .addFunction("call", &FunctionSubscribe<void(AdMobFormat,std::string,int)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(AdMobFormat,std::string,int)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(AdMobFormat,std::string,int)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(AdMobFormat,long long,std::string,AdMobPrecision)>>("FunctionSubscribe_V_AMFLLSAMP")
        .addFunction("__call", &FunctionSubscribe<void(AdMobFormat,long long,std::string,AdMobPrecision)>::call)
        .addFunction("call", &FunctionSubscribe<void(AdMobFormat,long long,std::string,AdMobPrecision)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(AdMobFormat,long long,std::string,AdMobPrecision)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(AdMobFormat,long long,std::string,AdMobPrecision)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(BillingResponse,std::string)>>("FunctionSubscribe_V_BRS")
        .addFunction("__call", &FunctionSubscribe<void(BillingResponse,std::string)>::call)
        .addFunction("call", &FunctionSubscribe<void(BillingResponse,std::string)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(BillingResponse,std::string)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(BillingResponse,std::string)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(PurchaseDetails)>>("FunctionSubscribe_V_PD")
        .addFunction("__call", &FunctionSubscribe<void(PurchaseDetails)>::call)
        .addFunction("call", &FunctionSubscribe<void(PurchaseDetails)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(PurchaseDetails)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(PurchaseDetails)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(std::string,BillingResponse,std::string)>>("FunctionSubscribe_V_SBRS")
        .addFunction("__call", &FunctionSubscribe<void(std::string,BillingResponse,std::string)>::call)
        .addFunction("call", &FunctionSubscribe<void(std::string,BillingResponse,std::string)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(std::string,BillingResponse,std::string)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(std::string,BillingResponse,std::string)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(ProductType,BillingResponse,std::string)>>("FunctionSubscribe_V_PTBRS")
        .addFunction("__call", &FunctionSubscribe<void(ProductType,BillingResponse,std::string)>::call)
        .addFunction("call", &FunctionSubscribe<void(ProductType,BillingResponse,std::string)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(ProductType,BillingResponse,std::string)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(ProductType,BillingResponse,std::string)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(WebPortalEnvironment)>>("FunctionSubscribe_V_WPE")
        .addFunction("__call", &FunctionSubscribe<void(WebPortalEnvironment)>::call)
        .addFunction("call", &FunctionSubscribe<void(WebPortalEnvironment)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(WebPortalEnvironment)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(WebPortalEnvironment)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(WebPortalAdType)>>("FunctionSubscribe_V_WPAT")
        .addFunction("__call", &FunctionSubscribe<void(WebPortalAdType)>::call)
        .addFunction("call", &FunctionSubscribe<void(WebPortalAdType)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(WebPortalAdType)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(WebPortalAdType)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(WebPortalAdType,std::string,std::string)>>("FunctionSubscribe_V_WPATSS")
        .addFunction("__call", &FunctionSubscribe<void(WebPortalAdType,std::string,std::string)>::call)
        .addFunction("call", &FunctionSubscribe<void(WebPortalAdType,std::string,std::string)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(WebPortalAdType,std::string,std::string)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(WebPortalAdType,std::string,std::string)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(std::string,std::string,std::vector<PluginValue>)>>("FunctionSubscribe_V_SSVPV")
        .addFunction("__call", &FunctionSubscribe<void(std::string,std::string,std::vector<PluginValue>)>::call)
        .addFunction("call", &FunctionSubscribe<void(std::string,std::string,std::vector<PluginValue>)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(std::string,std::string,std::vector<PluginValue>)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(std::string,std::string,std::vector<PluginValue>)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(std::string)>>("FunctionSubscribe_V_S")
        .addFunction("__call", &FunctionSubscribe<void(std::string)>::call)
        .addFunction("call", &FunctionSubscribe<void(std::string)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(std::string)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(std::string)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(std::string,int)>>("FunctionSubscribe_V_SI")
        .addFunction("__call", &FunctionSubscribe<void(std::string,int)>::call)
        .addFunction("call", &FunctionSubscribe<void(std::string,int)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(std::string,int)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(std::string,int)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(std::string,int,std::string)>>("FunctionSubscribe_V_SIS")
        .addFunction("__call", &FunctionSubscribe<void(std::string,int,std::string)>::call)
        .addFunction("call", &FunctionSubscribe<void(std::string,int,std::string)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(std::string,int,std::string)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(std::string,int,std::string)>::add)
        .endClass();

#ifdef DORIAX_PHYSICS_2D
    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long)>>("FunctionSubscribe_V_B2ULB2UL")
        .addFunction("__call", &FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long)>::call)
        .addFunction("call", &FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long, Vector2, Vector2, float)>>("FunctionSubscribe_V_B2ULB2ULV2V2F")
        .addFunction("__call", &FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long, Vector2, Vector2, float)>::call)
        .addFunction("call", &FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long, Vector2, Vector2, float)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long, Vector2, Vector2, float)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(Body2D, unsigned long, Body2D, unsigned long, Vector2, Vector2, float)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long)>>("FunctionSubscribe_B_B2ULB2UL")
        .addFunction("__call", &FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long)>::call)
        .addFunction("call", &FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long)>::call)
        .addFunction("add", (bool (FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long)>::*)(const std::string&, lua_State*))&FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long, Manifold2D)>>("FunctionSubscribe_B_B2ULB2ULM2")
        .addFunction("__call", &FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long, Manifold2D)>::call)
        .addFunction("call", &FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long, Manifold2D)>::call)
        .addFunction("add", (bool (FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long, Manifold2D)>::*)(const std::string&, lua_State*))&FunctionSubscribe<bool(Body2D, unsigned long, Body2D, unsigned long, Manifold2D)>::add)
        .endClass();
#endif

#ifdef DORIAX_PHYSICS_3D
    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(Body3D)>>("FunctionSubscribe_V_B3")
        .addFunction("__call", &FunctionSubscribe<void(Body3D)>::call)
        .addFunction("call", &FunctionSubscribe<void(Body3D)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(Body3D)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(Body3D)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(Collider3D, Collider3D, Contact3D)>>("FunctionSubscribe_V_CL3CL3C3")
        .addFunction("__call", &FunctionSubscribe<void(Collider3D, Collider3D, Contact3D)>::call)
        .addFunction("call", &FunctionSubscribe<void(Collider3D, Collider3D, Contact3D)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(Collider3D, Collider3D, Contact3D)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(Collider3D, Collider3D, Contact3D)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<void(Collider3D, Collider3D, unsigned long, unsigned long)>>("FunctionSubscribe_V_CL3CL3ULUL")
        .addFunction("__call", &FunctionSubscribe<void(Collider3D, Collider3D, unsigned long, unsigned long)>::call)
        .addFunction("call", &FunctionSubscribe<void(Collider3D, Collider3D, unsigned long, unsigned long)>::call)
        .addFunction("add", (bool (FunctionSubscribe<void(Collider3D, Collider3D, unsigned long, unsigned long)>::*)(const std::string&, lua_State*))&FunctionSubscribe<void(Collider3D, Collider3D, unsigned long, unsigned long)>::add)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FunctionSubscribe<bool(Collider3D, Collider3D, Vector3, CollideShapeResult3D)>>("FunctionSubscribe_B_CL3CL3V3CR3")
        .addFunction("__call", &FunctionSubscribe<bool(Collider3D, Collider3D, Vector3, CollideShapeResult3D)>::call)
        .addFunction("call", &FunctionSubscribe<bool(Collider3D, Collider3D, Vector3, CollideShapeResult3D)>::call)
        .addFunction("add", (bool (FunctionSubscribe<bool(Collider3D, Collider3D, Vector3, CollideShapeResult3D)>::*)(const std::string&, lua_State*))&FunctionSubscribe<bool(Collider3D, Collider3D, Vector3, CollideShapeResult3D)>::add)
        .endClass();
#endif

    luabridge::getGlobalNamespace(L)
        .beginClass<Texture>("Texture")
        .addConstructor <void (*) (void), void (*) (const std::string&), void (*) (const std::string&, TextureData), void (*) (Framebuffer*)> ()
        .addFunction("setPath", &Texture::setPath)
        .addFunction("setData", &Texture::setData)
        .addFunction("setId", &Texture::setId)
        .addFunction("setCubePath", &Texture::setCubePath)
        .addFunction("setCubePaths", &Texture::setCubePaths)
        .addFunction("setFramebuffer", &Texture::setFramebuffer)
        .addFunction("load", &Texture::load)
        .addFunction("destroy", &Texture::destroy)
        .addFunction("getRender", &Texture::getRender)
        .addFunction("getPath", &Texture::getPath)
        .addFunction("getData", &Texture::getData)
        .addFunction("getId", &Texture::getId)
        .addFunction("getNumFaces", &Texture::getNumFaces)
        .addFunction("getType", &Texture::getType)
        .addFunction("isCubeMap", &Texture::isCubeMap)
        .addFunction("getWidth", &Texture::getWidth)
        .addFunction("getHeight", &Texture::getHeight)
        .addFunction("isTransparent", &Texture::isTransparent)
        .addProperty("releaseDataAfterLoad", &Texture::isReleaseDataAfterLoad, &Texture::setReleaseDataAfterLoad)
        .addFunction("releaseData", &Texture::releaseData)
        .addFunction("empty", &Texture::empty)
        .addFunction("isFramebuffer", &Texture::isFramebuffer)
        .addFunction("isFramebufferOutdated", &Texture::isFramebufferOutdated)
        .addProperty("minFilter", &Texture::getMinFilter, &Texture::setMinFilter)
        .addProperty("magFilter", &Texture::getMagFilter, &Texture::setMagFilter)
        .addProperty("wrapU", &Texture::getWrapU, &Texture::setWrapU)
        .addProperty("wrapV", &Texture::getWrapV, &Texture::setWrapV)
        .addProperty("svgScale", &Texture::getSvgScale, &Texture::setSvgScale)
        .addProperty("alphaBorder", &Texture::getAlphaBorder, &Texture::setAlphaBorder)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<TextureData>("TextureData")
        .addConstructor<
            void(), 
            void(int, int, unsigned int, ColorFormat, int, void*), 
            //void(unsigned char*, unsigned int), // TODO: missing constructor
            void(const char*)>()
        .addFunction("loadTextureFromFile", &TextureData::loadTextureFromFile)
        //.addFunction("loadTextureFromMemory", &TextureData::loadTextureFromMemory)
        .addFunction("releaseImageData", &TextureData::releaseImageData)
        .addFunction("hasAlpha", &TextureData::hasAlpha)
        .addFunction("resizePowerOfTwo", &TextureData::resizePowerOfTwo)
        .addFunction("fitPowerOfTwo", &TextureData::fitPowerOfTwo)
        .addFunction("resize", &TextureData::resize)
        .addFunction("crop", &TextureData::crop)
        .addFunction("fitSize", &TextureData::fitSize)
        .addFunction("flipVertical", &TextureData::flipVertical)
        .addFunction("convertHDRToRGBA", &TextureData::convertHDRToRGBA)
        .addFunction("getColorComponent", &TextureData::getColorComponent)
        .addProperty("dataOwned", &TextureData::getDataOwned, &TextureData::setDataOwned)
        .addProperty("svgScale", &TextureData::getSVGScale, &TextureData::setSVGScale)
        .addFunction("getWidth", &TextureData::getWidth)
        .addFunction("getHeight", &TextureData::getHeight)
        .addFunction("getOriginalWidth", &TextureData::getOriginalWidth)
        .addFunction("getOriginalHeight", &TextureData::getOriginalHeight)
        .addFunction("getSize", &TextureData::getSize)
        .addFunction("getColorFormat", &TextureData::getColorFormat)
        .addFunction("getChannels", &TextureData::getChannels)
        .addFunction("getData", &TextureData::getData)
        .addFunction("isTransparent", &TextureData::isTransparent)
        .addFunction("getMinNearestPowerOfTwo", &TextureData::getMinNearestPowerOfTwo)
        .endClass();

    luabridge::getGlobalNamespace(L)
        // A load result, read-only on purpose
        .beginClass<TextureLoadResult>("TextureLoadResult")
        .addConstructor<void()>()
        .addProperty("id", &TextureLoadResult::id)
        .addProperty("state", &TextureLoadResult::state)
        .addProperty("errorMessage", &TextureLoadResult::errorMessage)
        .addProperty("data", &TextureLoadResult::data)
        .addFunction("__tostring", [] (const TextureLoadResult& result) {
            return "TextureLoadResult(id: " + result.id + ", state: " + std::to_string(static_cast<int>(result.state)) + ")";
        })
        .endClass();

    luabridge::getGlobalNamespace(L)
        // Mesh::getMaterial hands back a copy, so these stay read-only: a write would look
        // like it worked and change nothing. Use Mesh::setMaterial.
        .beginClass<Material>("Material")
        .addProperty("baseColorFactor", &Material::baseColorFactor)
        .addProperty("metallicFactor", &Material::metallicFactor)
        .addProperty("roughnessFactor", &Material::roughnessFactor)
        .addProperty("alphaMode", &Material::alphaMode)
        .addProperty("alphaCutoff", &Material::alphaCutoff)
        .addProperty("foliageTransmission", &Material::foliageTransmission)
        .addProperty("emissiveFactor", &Material::emissiveFactor)
        .addProperty("baseColorTexture", &Material::baseColorTexture)
        .addProperty("emissiveTexture", &Material::emissiveTexture)
        .addProperty("metallicRoughnessTexture", &Material::metallicRoughnessTexture)
        .addProperty("occlusionTexture", &Material::occlusionTexture)
        .addProperty("normalTexture", &Material::normalTexture)
        .addProperty("shader", &Material::shader)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<Framebuffer>("Framebuffer")
        .addConstructor <void (*) (void)> ()
        .addFunction("create", &Framebuffer::create)
        .addFunction("destroy", &Framebuffer::destroy)
        .addFunction("isCreated", &Framebuffer::isCreated)
        .addFunction("getRender", &Framebuffer::getRender)
        .addFunction("getVersion", &Framebuffer::getVersion)
        .addFunction("create", &Framebuffer::create)
        .addFunction("width", &Framebuffer::getWidth, &Framebuffer::setWidth)
        .addFunction("height", &Framebuffer::getHeight, &Framebuffer::setHeight)
        .addProperty("minFilter", &Framebuffer::getMinFilter, &Framebuffer::setMinFilter)
        .addProperty("magFilter", &Framebuffer::getMagFilter, &Framebuffer::setMagFilter)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<TextureRender>("TextureRender")
        .addConstructor <void (*) (void)> ()
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<FramebufferRender>("FramebufferRender")
        .addConstructor <void (*) (void)> ()
        .addFunction("createFramebuffer", &FramebufferRender::createFramebuffer)
        .addFunction("destroyFramebuffer", &FramebufferRender::destroyFramebuffer)
        .addFunction("isCreated", &FramebufferRender::isCreated)
        .addFunction("getColorTexture", &FramebufferRender::getColorTexture)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<EntityRegistry>("EntityRegistry")
        .addConstructor <void (*) (void), void (*) (EntityPool)> ()
        .addFunction("createEntity", &EntityRegistry::createEntity)
        .addFunction("createUserEntity", &EntityRegistry::createUserEntity)
        .addFunction("createSystemEntity", &EntityRegistry::createSystemEntity)
        .addFunction("recreateEntity", &EntityRegistry::recreateEntity)
        .addFunction("isEntityCreated", &EntityRegistry::isEntityCreated)
        .addFunction("destroyEntity", &EntityRegistry::destroyEntity)
        .addFunction("destroyEntities", &destroyLuaEntities)
        .addFunction("setEntityName", &EntityRegistry::setEntityName)
        .addFunction("getEntityName", &EntityRegistry::getEntityName)
        .addFunction("findEntity",
            luabridge::constOverload<const std::string&>(&EntityRegistry::findEntity),
            luabridge::constOverload<const std::string&, Entity>(&EntityRegistry::findEntity))
        .addFunction("findScript", [] (EntityRegistry* self, Entity entity, const std::string& name, lua_State* L) -> luabridge::LuaRef {
            if (ScriptComponent* scripts = self->findComponent<ScriptComponent>(entity)){
                for (const ScriptEntry& entry : scripts->scripts){
                    if (entry.type == ScriptType::LUA && entry.instance && entry.className == name){
                        lua_rawgeti(L, LUA_REGISTRYINDEX, static_cast<int>(reinterpret_cast<intptr_t>(entry.instance)));
                        return luabridge::LuaRef::fromStack(L);
                    }
                }
            }

            return luabridge::LuaRef(L);
        })
        .addFunction("getSignature", &EntityRegistry::getSignature)
        .addFunction("addEntityChild", &EntityRegistry::addEntityChild)
        .addFunction("moveChildToIndex", &EntityRegistry::moveChildToIndex)
        .addFunction("moveChildToTop", &EntityRegistry::moveChildToTop)
        .addFunction("moveChildUp", &EntityRegistry::moveChildUp)
        .addFunction("moveChildDown", &EntityRegistry::moveChildDown)
        .addFunction("moveChildToBottom", &EntityRegistry::moveChildToBottom)
        .addFunction("findOldestParent", &EntityRegistry::findOldestParent)
        .addFunction("isParentOf", &EntityRegistry::isParentOf)
        .addFunction("findBranchLastIndex", &EntityRegistry::findBranchLastIndex)
        .addFunction("setDefaultEntityPool", &EntityRegistry::setDefaultEntityPool)
        .addFunction("getDefaultEntityPool", &EntityRegistry::getDefaultEntityPool)
        .addFunction("getLastEntity", &EntityRegistry::getLastEntity)
        .addFunction("getEntityList", &EntityRegistry::getEntityList)
        .addFunction("clear", &EntityRegistry::clear)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .deriveClass<Scene, EntityRegistry>("Scene")
        .addConstructor <void (*) (void), void (*) (EntityPool)> ()
        .addFunction("load", &Scene::load)
        .addFunction("destroy", &Scene::destroy)
        .addFunction("draw", &Scene::draw)
        .addFunction("update", &Scene::update)
        .addFunction("updateCameraSize", &Scene::updateCameraSize)
        .addProperty("camera", (Entity(Scene::*)()const)&Scene::getCamera, (void(Scene::*)(Entity))&Scene::setCamera)
        .addFunction("setCamera", 
            luabridge::overload<Camera*>(&Scene::setCamera),
            luabridge::overload<Entity>(&Scene::setCamera))
        .addProperty("backgroundColor", &Scene::getBackgroundColor, (void (Scene::*)(Vector4))&Scene::setBackgroundColor)
        .addFunction("setBackgroundColor", 
            luabridge::overload<float, float, float>(&Scene::setBackgroundColor),
            luabridge::overload<float, float, float, float>(&Scene::setBackgroundColor))
        .addProperty("shadowQuality", &Scene::getShadowQuality, &Scene::setShadowQuality)
        .addProperty("lightState", &Scene::getLightState, &Scene::setLightState)
        .addProperty("globalIlluminationColor", &Scene::getGlobalIlluminationColor, (void (Scene::*)(Vector3))&Scene::setGlobalIllumination)
        .addProperty("globalIlluminationIntensity", &Scene::getGlobalIlluminationIntensity, (void (Scene::*)(float))&Scene::setGlobalIllumination)
        .addFunction("getGlobalIlluminationColorLinear", &Scene::getGlobalIlluminationColorLinear)
        .addFunction("setGlobalIllumination",
            luabridge::overload<float, Vector3>(&Scene::setGlobalIllumination),
            luabridge::overload<float>(&Scene::setGlobalIllumination),
            luabridge::overload<Vector3>(&Scene::setGlobalIllumination))
        .addProperty("skyLightingColor", &Scene::getSkyLightingColor, (void (Scene::*)(Vector3))&Scene::setSkyLighting)
        .addProperty("skyLightingIntensity", &Scene::getSkyLightingIntensity, (void (Scene::*)(float))&Scene::setSkyLighting)
        .addFunction("getSkyLightingColorLinear", &Scene::getSkyLightingColorLinear)
        .addFunction("setSkyLighting",
            luabridge::overload<float, Vector3>(&Scene::setSkyLighting),
            luabridge::overload<float>(&Scene::setSkyLighting),
            luabridge::overload<Vector3>(&Scene::setSkyLighting))
        .addProperty("ambientLight2DColor", &Scene::getAmbientLight2DColor, (void (Scene::*)(Vector3))&Scene::setAmbientLight2D)
        .addProperty("ambientLight2DIntensity", &Scene::getAmbientLight2DIntensity, (void (Scene::*)(float))&Scene::setAmbientLight2D)
        .addFunction("getAmbientLight2DColorLinear", &Scene::getAmbientLight2DColorLinear)
        .addFunction("setAmbientLight2D",
            luabridge::overload<float, Vector3>(&Scene::setAmbientLight2D),
            luabridge::overload<float>(&Scene::setAmbientLight2D),
            luabridge::overload<Vector3>(&Scene::setAmbientLight2D))
        .addProperty("shadow2DQuality", &Scene::getShadow2DQuality, &Scene::setShadow2DQuality)
        .addProperty("gravity2D", &Scene::getGravity2D, (void (Scene::*)(Vector2))&Scene::setGravity2D)
        .addFunction("setGravity2D",
            luabridge::overload<Vector2>(&Scene::setGravity2D),
            luabridge::overload<float, float>(&Scene::setGravity2D))
        .addProperty("gravity3D", &Scene::getGravity3D, (void (Scene::*)(Vector3))&Scene::setGravity3D)
        .addFunction("setGravity3D",
            luabridge::overload<Vector3>(&Scene::setGravity3D),
            luabridge::overload<float, float, float>(&Scene::setGravity3D))
        .addProperty("timeScale", &Scene::getTimeScale, &Scene::setTimeScale)
        .addProperty("wind2DEnabled", &Scene::isWind2DEnabled, &Scene::setWind2DEnabled)
        .addProperty("wind2DVelocity", &Scene::getWind2DVelocity, (void (Scene::*)(Vector2))&Scene::setWind2DVelocity)
        .addFunction("setWind2DVelocity",
            luabridge::overload<Vector2>(&Scene::setWind2DVelocity),
            luabridge::overload<float, float>(&Scene::setWind2DVelocity))
        .addFunction("setShaderParameter",
            luabridge::overload<const std::string&, const std::string&, const Vector4&>(&Scene::setShaderParameter),
            luabridge::overload<const std::string&, const std::string&, const Vector3&>(&Scene::setShaderParameter),
            luabridge::overload<const std::string&, const std::string&, const Vector2&>(&Scene::setShaderParameter),
            luabridge::overload<const std::string&, const std::string&, float>(&Scene::setShaderParameter))
        .addFunction("getShaderParameter", &Scene::getShaderParameter)
        .addFunction("clearShaderParameter", &Scene::clearShaderParameter)
        .addFunction("setViewShaderParameter",
            luabridge::overload<Entity, const std::string&, const std::string&, const Vector4&>(&Scene::setViewShaderParameter),
            luabridge::overload<Entity, const std::string&, const std::string&, const Vector3&>(&Scene::setViewShaderParameter),
            luabridge::overload<Entity, const std::string&, const std::string&, const Vector2&>(&Scene::setViewShaderParameter),
            luabridge::overload<Entity, const std::string&, const std::string&, float>(&Scene::setViewShaderParameter))
        .addFunction("getViewShaderParameter", &Scene::getViewShaderParameter)
        .addFunction("clearViewShaderParameter", &Scene::clearViewShaderParameter)
        .addFunction("setMainViewShaderParameter",
            luabridge::overload<const std::string&, const std::string&, const Vector4&>(&Scene::setMainViewShaderParameter),
            luabridge::overload<const std::string&, const std::string&, const Vector3&>(&Scene::setMainViewShaderParameter),
            luabridge::overload<const std::string&, const std::string&, const Vector2&>(&Scene::setMainViewShaderParameter),
            luabridge::overload<const std::string&, const std::string&, float>(&Scene::setMainViewShaderParameter))
        .addFunction("getMainViewShaderParameter", &Scene::getMainViewShaderParameter)
        .addFunction("clearMainViewShaderParameter", &Scene::clearMainViewShaderParameter)
        .addProperty("gtaoEnabled", &Scene::isGTAOEnabled, &Scene::setGTAOEnabled)
        .addProperty("gtaoRadius", &Scene::getGTAORadius, &Scene::setGTAORadius)
        .addProperty("gtaoIntensity", &Scene::getGTAOIntensity, &Scene::setGTAOIntensity)
        .addProperty("gtaoThinOccluders", &Scene::getGTAOThinOccluders, &Scene::setGTAOThinOccluders)
        .addProperty("gtaoHalfResolution", &Scene::isGTAOHalfResolution, &Scene::setGTAOHalfResolution)
        .addProperty("gtaoDebug", &Scene::isGTAODebug, &Scene::setGTAODebug)
        // the SSAO names, removed in a later version
        .addProperty("ssaoEnabled", &Scene::isGTAOEnabled, &Scene::setGTAOEnabled) // deprecated
        .addProperty("ssaoRadius", &Scene::getGTAORadius, &Scene::setGTAORadius) // deprecated
        .addProperty("ssaoIntensity", &Scene::getGTAOIntensity, &Scene::setGTAOIntensity) // deprecated
        .addProperty("ssaoHalfResolution", &Scene::isGTAOHalfResolution, &Scene::setGTAOHalfResolution) // deprecated
        .addProperty("ssaoDebug", &Scene::isGTAODebug, &Scene::setGTAODebug) // deprecated
        .addProperty("ssaoBias", [] (Scene*) -> float { return 0.0f; }, [] (Scene*, float) {}) // deprecated
        .addProperty("clusteredLighting", &Scene::isClusteredLighting, &Scene::setClusteredLighting)
        .addFunction("isClusteredLightingActive", &Scene::isClusteredLightingActive)
        .addProperty("computeSkinning", &Scene::isComputeSkinning, &Scene::setComputeSkinning)
        .addProperty("meshLodEnabled", &Scene::isMeshLodEnabled, &Scene::setMeshLodEnabled)
        .addProperty("meshLodThreshold", &Scene::getMeshLodThreshold, &Scene::setMeshLodThreshold)
        .addProperty("depthPrepassEnabled", &Scene::isDepthPrepassEnabled, &Scene::setDepthPrepassEnabled)
        .addProperty("ssrEnabled", &Scene::isSSREnabled, &Scene::setSSREnabled)
        .addProperty("ssrMaxDistance", &Scene::getSSRMaxDistance, &Scene::setSSRMaxDistance)
        .addProperty("ssrThickness", &Scene::getSSRThickness, &Scene::setSSRThickness)
        .addProperty("ssrMaxSteps", &Scene::getSSRMaxSteps, &Scene::setSSRMaxSteps)
        .addProperty("ssrIntensity", &Scene::getSSRIntensity, &Scene::setSSRIntensity)
        .addProperty("ssrBlur", &Scene::getSSRBlur, &Scene::setSSRBlur)
        .addProperty("ssrDebugMode", &Scene::getSSRDebugMode, &Scene::setSSRDebugMode)
        .addProperty("bloomEnabled", &Scene::isBloomEnabled, &Scene::setBloomEnabled)
        .addProperty("bloomThreshold", &Scene::getBloomThreshold, &Scene::setBloomThreshold)
        .addProperty("bloomKnee", &Scene::getBloomKnee, &Scene::setBloomKnee)
        .addProperty("bloomIntensity", &Scene::getBloomIntensity, &Scene::setBloomIntensity)
        .addProperty("bloomRadius", &Scene::getBloomRadius, &Scene::setBloomRadius)
        .addProperty("hdrEnabled", &Scene::isHDREnabled, &Scene::setHDREnabled)
        .addProperty("exposure", &Scene::getExposure, &Scene::setExposure)
        .addProperty("gtaoFilterPath", &Scene::getGTAOFilterPath, &Scene::setGTAOFilterPath)
        .addProperty("bloomFilterPath", &Scene::getBloomFilterPath, &Scene::setBloomFilterPath)
        .addProperty("toneMapping", &Scene::getToneMapping, &Scene::setToneMapping)
        .addProperty("fixedResolutionEnabled", &Scene::isFixedResolutionEnabled, &Scene::setFixedResolutionEnabled)
        .addProperty("fixedResolutionWidth", &Scene::getFixedResolutionWidth, &Scene::setFixedResolutionWidth)
        .addProperty("fixedResolutionHeight", &Scene::getFixedResolutionHeight, &Scene::setFixedResolutionHeight)
        .addProperty("fixedResolutionFilter", &Scene::getFixedResolutionFilter, &Scene::setFixedResolutionFilter)
        .addProperty("fixedResolutionIntegerScale", &Scene::isFixedResolutionIntegerScale, &Scene::setFixedResolutionIntegerScale)
        .addProperty("fixedResolutionSmoothScroll", &Scene::isFixedResolutionSmoothScroll, &Scene::setFixedResolutionSmoothScroll)
        .addProperty("fixedResolutionScale", &Scene::getFixedResolutionScale, &Scene::setFixedResolutionScale)
        .addFunction("setFixedResolutionSize", &Scene::setFixedResolutionSize)
        .addProperty("defaultMeshShader", &Scene::getDefaultMeshShader, &Scene::setDefaultMeshShader)
        .addProperty("defaultUIShader", &Scene::getDefaultUIShader, &Scene::setDefaultUIShader)
        .addProperty("defaultSkyShader", &Scene::getDefaultSkyShader, &Scene::setDefaultSkyShader)
        .addProperty("defaultPointsShader", &Scene::getDefaultPointsShader, &Scene::setDefaultPointsShader)
        .addProperty("defaultLinesShader", &Scene::getDefaultLinesShader, &Scene::setDefaultLinesShader)
        .addProperty("defaultWaterShader", &Scene::getDefaultWaterShader, &Scene::setDefaultWaterShader)
        .addFunction("setDefaultShaderUniform",
            luabridge::overload<ShaderType, const std::string&, const Vector4&>(&Scene::setDefaultShaderUniform),
            luabridge::overload<ShaderType, const std::string&, const Vector3&>(&Scene::setDefaultShaderUniform),
            luabridge::overload<ShaderType, const std::string&, const Vector2&>(&Scene::setDefaultShaderUniform),
            luabridge::overload<ShaderType, const std::string&, float>(&Scene::setDefaultShaderUniform))
        .addFunction("getDefaultShaderUniform", &Scene::getDefaultShaderUniform)
        .addFunction("removeDefaultShaderUniform", &Scene::removeDefaultShaderUniform)
        .addProperty("postProcessPasses", &Scene::getPostProcessPasses, &Scene::setPostProcessPasses)
        .addFunction("setPostProcessUniform",
            luabridge::overload<unsigned int, const std::string&, const Vector4&>(&Scene::setPostProcessUniform),
            luabridge::overload<unsigned int, const std::string&, const Vector3&>(&Scene::setPostProcessUniform),
            luabridge::overload<unsigned int, const std::string&, const Vector2&>(&Scene::setPostProcessUniform),
            luabridge::overload<unsigned int, const std::string&, float>(&Scene::setPostProcessUniform))
        .addFunction("getPostProcessUniform", &Scene::getPostProcessUniform)
        .addFunction("removePostProcessUniform", &Scene::removePostProcessUniform)
        .addFunction("setPostProcessTexture", &Scene::setPostProcessTexture)
        .addFunction("getPostProcessTexture", &Scene::getPostProcessTexture)
        .addFunction("setPostProcessPassEnabled", &Scene::setPostProcessPassEnabled)
        .addFunction("isPostProcessPassEnabled", &Scene::isPostProcessPassEnabled)
        .addFunction("canReceiveUIEvents", &Scene::canReceiveUIEvents)
        .addProperty("enableUIEvents", &Scene::getEnableUIEvents, (void (Scene::*)(UIEventState))&Scene::setEnableUIEvents)
        .addFunction("getActionSystem", [] (Scene* self, lua_State* L) { return self->getSystem<ActionSystem>().get(); })
        .addFunction("getAudioSystem", [] (Scene* self, lua_State* L) { return self->getSystem<AudioSystem>().get(); })
        .addFunction("getMeshSystem", [] (Scene* self, lua_State* L) { return self->getSystem<MeshSystem>().get(); })
        .addFunction("getPhysicsSystem", [] (Scene* self, lua_State* L) { return self->getSystem<PhysicsSystem>().get(); })
        .addFunction("getRenderSystem", [] (Scene* self, lua_State* L) { return self->getSystem<RenderSystem>().get(); })
        .addFunction("getUISystem", [] (Scene* self, lua_State* L) { return self->getSystem<UISystem>().get(); })
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<Log>("Log")
        .addStaticFunction("print", [] (const char* text) { Log::print("%s", text ? text : "(nil)"); })
        .addStaticFunction("verbose", [] (const char* text) { Log::verbose("%s", text ? text : "(nil)"); })
        .addStaticFunction("debug", [] (const char* text) { Log::debug("%s", text ? text : "(nil)"); })
        .addStaticFunction("warn", [] (const char* text) { Log::warn("%s", text ? text : "(nil)"); })
        .addStaticFunction("error", [] (const char* text) { Log::error("%s", text ? text : "(nil)"); })
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<Input>("Input")
        .addStaticProperty("MODIFIER_SHIFT", [] () -> int { return D_MODIFIER_SHIFT; })
        .addStaticProperty("MODIFIER_CONTROL", [] () -> int { return D_MODIFIER_CONTROL; })
        .addStaticProperty("MODIFIER_ALT", [] () -> int { return D_MODIFIER_ALT; })
        .addStaticProperty("MODIFIER_SUPER", [] () -> int { return D_MODIFIER_SUPER; })
        .addStaticProperty("MODIFIER_CAPS_LOCK", [] () -> int { return D_MODIFIER_CAPS_LOCK; })
        .addStaticProperty("MODIFIER_NUM_LOCK", [] () -> int { return D_MODIFIER_NUM_LOCK; })
        .addStaticProperty("KEY_UNKNOWN", [] () -> int { return D_KEY_UNKNOWN; })
        .addStaticProperty("KEY_SPACE", [] () -> int { return D_KEY_SPACE; })
        .addStaticProperty("KEY_APOSTROPHE", [] () -> int { return D_KEY_APOSTROPHE; })
        .addStaticProperty("KEY_COMMA", [] () -> int { return D_KEY_COMMA; })
        .addStaticProperty("KEY_MINUS", [] () -> int { return D_KEY_MINUS; })
        .addStaticProperty("KEY_PERIOD", [] () -> int { return D_KEY_PERIOD; })
        .addStaticProperty("KEY_SLASH", [] () -> int { return D_KEY_SLASH; })
        .addStaticProperty("KEY_0", [] () -> int { return D_KEY_0; })
        .addStaticProperty("KEY_1", [] () -> int { return D_KEY_1; })
        .addStaticProperty("KEY_2", [] () -> int { return D_KEY_2; })
        .addStaticProperty("KEY_3", [] () -> int { return D_KEY_3; })
        .addStaticProperty("KEY_4", [] () -> int { return D_KEY_4; })
        .addStaticProperty("KEY_5", [] () -> int { return D_KEY_5; })
        .addStaticProperty("KEY_6", [] () -> int { return D_KEY_6; })
        .addStaticProperty("KEY_7", [] () -> int { return D_KEY_7; })
        .addStaticProperty("KEY_8", [] () -> int { return D_KEY_8; })
        .addStaticProperty("KEY_9", [] () -> int { return D_KEY_9; })
        .addStaticProperty("KEY_SEMICOLON", [] () -> int { return D_KEY_SEMICOLON; })
        .addStaticProperty("KEY_EQUAL", [] () -> int { return D_KEY_EQUAL; })
        .addStaticProperty("KEY_A", [] () -> int { return D_KEY_A; })
        .addStaticProperty("KEY_B", [] () -> int { return D_KEY_B; })
        .addStaticProperty("KEY_C", [] () -> int { return D_KEY_C; })
        .addStaticProperty("KEY_D", [] () -> int { return D_KEY_D; })
        .addStaticProperty("KEY_E", [] () -> int { return D_KEY_E; })
        .addStaticProperty("KEY_F", [] () -> int { return D_KEY_F; })
        .addStaticProperty("KEY_G", [] () -> int { return D_KEY_G; })
        .addStaticProperty("KEY_H", [] () -> int { return D_KEY_H; })
        .addStaticProperty("KEY_I", [] () -> int { return D_KEY_I; })
        .addStaticProperty("KEY_J", [] () -> int { return D_KEY_J; })
        .addStaticProperty("KEY_K", [] () -> int { return D_KEY_K; })
        .addStaticProperty("KEY_L", [] () -> int { return D_KEY_L; })
        .addStaticProperty("KEY_M", [] () -> int { return D_KEY_M; })
        .addStaticProperty("KEY_N", [] () -> int { return D_KEY_N; })
        .addStaticProperty("KEY_O", [] () -> int { return D_KEY_O; })
        .addStaticProperty("KEY_P", [] () -> int { return D_KEY_P; })
        .addStaticProperty("KEY_Q", [] () -> int { return D_KEY_Q; })
        .addStaticProperty("KEY_R", [] () -> int { return D_KEY_R; })
        .addStaticProperty("KEY_S", [] () -> int { return D_KEY_S; })
        .addStaticProperty("KEY_T", [] () -> int { return D_KEY_T; })
        .addStaticProperty("KEY_U", [] () -> int { return D_KEY_U; })
        .addStaticProperty("KEY_V", [] () -> int { return D_KEY_V; })
        .addStaticProperty("KEY_W", [] () -> int { return D_KEY_W; })
        .addStaticProperty("KEY_X", [] () -> int { return D_KEY_X; })
        .addStaticProperty("KEY_Y", [] () -> int { return D_KEY_Y; })
        .addStaticProperty("KEY_Z", [] () -> int { return D_KEY_Z; })
        .addStaticProperty("KEY_LEFT_BRACKET", [] () -> int { return D_KEY_LEFT_BRACKET; })
        .addStaticProperty("KEY_BACKSLASH", [] () -> int { return D_KEY_BACKSLASH; })
        .addStaticProperty("KEY_RIGHT_BRACKET", [] () -> int { return D_KEY_RIGHT_BRACKET; })
        .addStaticProperty("KEY_GRAVE_ACCENT", [] () -> int { return D_KEY_GRAVE_ACCENT; })
        .addStaticProperty("KEY_WORLD_1", [] () -> int { return D_KEY_WORLD_1; })
        .addStaticProperty("KEY_WORLD_2", [] () -> int { return D_KEY_WORLD_2; })
        .addStaticProperty("KEY_ESCAPE", [] () -> int { return D_KEY_ESCAPE; })
        .addStaticProperty("KEY_ENTER", [] () -> int { return D_KEY_ENTER; })
        .addStaticProperty("KEY_TAB", [] () -> int { return D_KEY_TAB; })
        .addStaticProperty("KEY_BACKSPACE", [] () -> int { return D_KEY_BACKSPACE; })
        .addStaticProperty("KEY_INSERT", [] () -> int { return D_KEY_INSERT; })
        .addStaticProperty("KEY_DELETE", [] () -> int { return D_KEY_DELETE; })
        .addStaticProperty("KEY_RIGHT", [] () -> int { return D_KEY_RIGHT; })
        .addStaticProperty("KEY_LEFT", [] () -> int { return D_KEY_LEFT; })
        .addStaticProperty("KEY_DOWN", [] () -> int { return D_KEY_DOWN; })
        .addStaticProperty("KEY_UP", [] () -> int { return D_KEY_UP; })
        .addStaticProperty("KEY_PAGE_UP", [] () -> int { return D_KEY_PAGE_UP; })
        .addStaticProperty("KEY_PAGE_DOWN", [] () -> int { return D_KEY_PAGE_DOWN; })
        .addStaticProperty("KEY_HOME", [] () -> int { return D_KEY_HOME; })
        .addStaticProperty("KEY_END", [] () -> int { return D_KEY_END; })
        .addStaticProperty("KEY_CAPS_LOCK", [] () -> int { return D_KEY_CAPS_LOCK; })
        .addStaticProperty("KEY_SCROLL_LOCK", [] () -> int { return D_KEY_SCROLL_LOCK; })
        .addStaticProperty("KEY_NUM_LOCK", [] () -> int { return D_KEY_NUM_LOCK; })
        .addStaticProperty("KEY_PRINT_SCREEN", [] () -> int { return D_KEY_PRINT_SCREEN; })
        .addStaticProperty("KEY_PAUSE", [] () -> int { return D_KEY_PAUSE; })
        .addStaticProperty("KEY_F1", [] () -> int { return D_KEY_F1; })
        .addStaticProperty("KEY_F2", [] () -> int { return D_KEY_F2; })
        .addStaticProperty("KEY_F3", [] () -> int { return D_KEY_F3; })
        .addStaticProperty("KEY_F4", [] () -> int { return D_KEY_F4; })
        .addStaticProperty("KEY_F5", [] () -> int { return D_KEY_F5; })
        .addStaticProperty("KEY_F6", [] () -> int { return D_KEY_F6; })
        .addStaticProperty("KEY_F7", [] () -> int { return D_KEY_F7; })
        .addStaticProperty("KEY_F8", [] () -> int { return D_KEY_F8; })
        .addStaticProperty("KEY_F9", [] () -> int { return D_KEY_F9; })
        .addStaticProperty("KEY_F10", [] () -> int { return D_KEY_F10; })
        .addStaticProperty("KEY_F11", [] () -> int { return D_KEY_F11; })
        .addStaticProperty("KEY_F12", [] () -> int { return D_KEY_F12; })
        .addStaticProperty("KEY_F13", [] () -> int { return D_KEY_F13; })
        .addStaticProperty("KEY_F14", [] () -> int { return D_KEY_F14; })
        .addStaticProperty("KEY_F15", [] () -> int { return D_KEY_F15; })
        .addStaticProperty("KEY_F16", [] () -> int { return D_KEY_F16; })
        .addStaticProperty("KEY_F17", [] () -> int { return D_KEY_F17; })
        .addStaticProperty("KEY_F18", [] () -> int { return D_KEY_F18; })
        .addStaticProperty("KEY_F19", [] () -> int { return D_KEY_F19; })
        .addStaticProperty("KEY_F20", [] () -> int { return D_KEY_F20; })
        .addStaticProperty("KEY_F21", [] () -> int { return D_KEY_F21; })
        .addStaticProperty("KEY_F22", [] () -> int { return D_KEY_F22; })
        .addStaticProperty("KEY_F23", [] () -> int { return D_KEY_F23; })
        .addStaticProperty("KEY_F24", [] () -> int { return D_KEY_F24; })
        .addStaticProperty("KEY_F25", [] () -> int { return D_KEY_F25; })
        .addStaticProperty("KEY_KP_0", [] () -> int { return D_KEY_KP_0; })
        .addStaticProperty("KEY_KP_1", [] () -> int { return D_KEY_KP_1; })
        .addStaticProperty("KEY_KP_2", [] () -> int { return D_KEY_KP_2; })
        .addStaticProperty("KEY_KP_3", [] () -> int { return D_KEY_KP_3; })
        .addStaticProperty("KEY_KP_4", [] () -> int { return D_KEY_KP_4; })
        .addStaticProperty("KEY_KP_5", [] () -> int { return D_KEY_KP_5; })
        .addStaticProperty("KEY_KP_6", [] () -> int { return D_KEY_KP_6; })
        .addStaticProperty("KEY_KP_7", [] () -> int { return D_KEY_KP_7; })
        .addStaticProperty("KEY_KP_8", [] () -> int { return D_KEY_KP_8; })
        .addStaticProperty("KEY_KP_9", [] () -> int { return D_KEY_KP_9; })
        .addStaticProperty("KEY_KP_DECIMAL", [] () -> int { return D_KEY_KP_DECIMAL; })
        .addStaticProperty("KEY_KP_DIVIDE", [] () -> int { return D_KEY_KP_DIVIDE; })
        .addStaticProperty("KEY_KP_MULTIPLY", [] () -> int { return D_KEY_KP_MULTIPLY; })
        .addStaticProperty("KEY_KP_SUBTRACT", [] () -> int { return D_KEY_KP_SUBTRACT; })
        .addStaticProperty("KEY_KP_ADD", [] () -> int { return D_KEY_KP_ADD; })
        .addStaticProperty("KEY_KP_ENTER", [] () -> int { return D_KEY_KP_ENTER; })
        .addStaticProperty("KEY_KP_EQUAL", [] () -> int { return D_KEY_KP_EQUAL; })
        .addStaticProperty("KEY_LEFT_SHIFT", [] () -> int { return D_KEY_LEFT_SHIFT; })
        .addStaticProperty("KEY_LEFT_CONTROL", [] () -> int { return D_KEY_LEFT_CONTROL; })
        .addStaticProperty("KEY_LEFT_ALT", [] () -> int { return D_KEY_LEFT_ALT; })
        .addStaticProperty("KEY_LEFT_SUPER", [] () -> int { return D_KEY_LEFT_SUPER; })
        .addStaticProperty("KEY_RIGHT_SHIFT", [] () -> int { return D_KEY_RIGHT_SHIFT; })
        .addStaticProperty("KEY_RIGHT_CONTROL", [] () -> int { return D_KEY_RIGHT_CONTROL; })
        .addStaticProperty("KEY_RIGHT_ALT", [] () -> int { return D_KEY_RIGHT_ALT; })
        .addStaticProperty("KEY_RIGHT_SUPER", [] () -> int { return D_KEY_RIGHT_SUPER; })
        .addStaticProperty("KEY_MENU", [] () -> int { return D_KEY_MENU; })
        .addStaticProperty("KEY_LAST", [] () -> int { return D_KEY_LAST; })

        .addStaticProperty("MOUSE_BUTTON_1", [] () -> int { return D_MOUSE_BUTTON_1; })
        .addStaticProperty("MOUSE_BUTTON_2", [] () -> int { return D_MOUSE_BUTTON_2; })
        .addStaticProperty("MOUSE_BUTTON_3", [] () -> int { return D_MOUSE_BUTTON_3; })
        .addStaticProperty("MOUSE_BUTTON_4", [] () -> int { return D_MOUSE_BUTTON_4; })
        .addStaticProperty("MOUSE_BUTTON_5", [] () -> int { return D_MOUSE_BUTTON_5; })
        .addStaticProperty("MOUSE_BUTTON_6", [] () -> int { return D_MOUSE_BUTTON_6; })
        .addStaticProperty("MOUSE_BUTTON_7", [] () -> int { return D_MOUSE_BUTTON_7; })
        .addStaticProperty("MOUSE_BUTTON_8", [] () -> int { return D_MOUSE_BUTTON_8; })
        .addStaticProperty("MOUSE_BUTTON_LAST", [] () -> int { return D_MOUSE_BUTTON_LAST; })
        .addStaticProperty("MOUSE_BUTTON_LEFT", [] () -> int { return D_MOUSE_BUTTON_LEFT; })
        .addStaticProperty("MOUSE_BUTTON_RIGHT", [] () -> int { return D_MOUSE_BUTTON_RIGHT; })
        .addStaticProperty("MOUSE_BUTTON_MIDDLE", [] () -> int { return D_MOUSE_BUTTON_MIDDLE; })

        .addStaticProperty("GAMEPAD_BUTTON_A", [] () -> int { return D_GAMEPAD_BUTTON_A; })
        .addStaticProperty("GAMEPAD_BUTTON_B", [] () -> int { return D_GAMEPAD_BUTTON_B; })
        .addStaticProperty("GAMEPAD_BUTTON_X", [] () -> int { return D_GAMEPAD_BUTTON_X; })
        .addStaticProperty("GAMEPAD_BUTTON_Y", [] () -> int { return D_GAMEPAD_BUTTON_Y; })
        .addStaticProperty("GAMEPAD_BUTTON_LEFT_BUMPER", [] () -> int { return D_GAMEPAD_BUTTON_LEFT_BUMPER; })
        .addStaticProperty("GAMEPAD_BUTTON_RIGHT_BUMPER", [] () -> int { return D_GAMEPAD_BUTTON_RIGHT_BUMPER; })
        .addStaticProperty("GAMEPAD_BUTTON_BACK", [] () -> int { return D_GAMEPAD_BUTTON_BACK; })
        .addStaticProperty("GAMEPAD_BUTTON_START", [] () -> int { return D_GAMEPAD_BUTTON_START; })
        .addStaticProperty("GAMEPAD_BUTTON_GUIDE", [] () -> int { return D_GAMEPAD_BUTTON_GUIDE; })
        .addStaticProperty("GAMEPAD_BUTTON_LEFT_THUMB", [] () -> int { return D_GAMEPAD_BUTTON_LEFT_THUMB; })
        .addStaticProperty("GAMEPAD_BUTTON_RIGHT_THUMB", [] () -> int { return D_GAMEPAD_BUTTON_RIGHT_THUMB; })
        .addStaticProperty("GAMEPAD_BUTTON_DPAD_UP", [] () -> int { return D_GAMEPAD_BUTTON_DPAD_UP; })
        .addStaticProperty("GAMEPAD_BUTTON_DPAD_RIGHT", [] () -> int { return D_GAMEPAD_BUTTON_DPAD_RIGHT; })
        .addStaticProperty("GAMEPAD_BUTTON_DPAD_DOWN", [] () -> int { return D_GAMEPAD_BUTTON_DPAD_DOWN; })
        .addStaticProperty("GAMEPAD_BUTTON_DPAD_LEFT", [] () -> int { return D_GAMEPAD_BUTTON_DPAD_LEFT; })
        .addStaticProperty("GAMEPAD_BUTTON_LAST", [] () -> int { return D_GAMEPAD_BUTTON_LAST; })
        .addStaticProperty("GAMEPAD_BUTTON_CROSS", [] () -> int { return D_GAMEPAD_BUTTON_CROSS; })
        .addStaticProperty("GAMEPAD_BUTTON_CIRCLE", [] () -> int { return D_GAMEPAD_BUTTON_CIRCLE; })
        .addStaticProperty("GAMEPAD_BUTTON_SQUARE", [] () -> int { return D_GAMEPAD_BUTTON_SQUARE; })
        .addStaticProperty("GAMEPAD_BUTTON_TRIANGLE", [] () -> int { return D_GAMEPAD_BUTTON_TRIANGLE; })

        .addStaticProperty("GAMEPAD_AXIS_LEFT_X", [] () -> int { return D_GAMEPAD_AXIS_LEFT_X; })
        .addStaticProperty("GAMEPAD_AXIS_LEFT_Y", [] () -> int { return D_GAMEPAD_AXIS_LEFT_Y; })
        .addStaticProperty("GAMEPAD_AXIS_RIGHT_X", [] () -> int { return D_GAMEPAD_AXIS_RIGHT_X; })
        .addStaticProperty("GAMEPAD_AXIS_RIGHT_Y", [] () -> int { return D_GAMEPAD_AXIS_RIGHT_Y; })
        .addStaticProperty("GAMEPAD_AXIS_LEFT_TRIGGER", [] () -> int { return D_GAMEPAD_AXIS_LEFT_TRIGGER; })
        .addStaticProperty("GAMEPAD_AXIS_RIGHT_TRIGGER", [] () -> int { return D_GAMEPAD_AXIS_RIGHT_TRIGGER; })
        .addStaticProperty("GAMEPAD_AXIS_LAST", [] () -> int { return D_GAMEPAD_AXIS_LAST; })

        .addStaticFunction("isKeyPressed", &Input::isKeyPressed)
        .addStaticFunction("isMousePressed", &Input::isMousePressed)
        .addStaticFunction("isTouch", &Input::isTouch)
        .addStaticFunction("isMouseEntered", &Input::isMouseEntered)
        .addStaticFunction("getMousePosition", &Input::getMousePosition)
        .addStaticFunction("getMouseScroll", &Input::getMouseScroll)
        .addStaticFunction("getTouchPosition", &Input::getTouchPosition)
        .addStaticFunction("getTouches", &Input::getTouches)
        .addStaticFunction("numTouches", &Input::numTouches)
        .addStaticFunction("isGamepadConnected", &Input::isGamepadConnected)
        .addStaticFunction("getGamepadName", &Input::getGamepadName)
        .addStaticFunction("isGamepadButtonPressed", &Input::isGamepadButtonPressed)
        .addStaticFunction("getGamepadAxis", &Input::getGamepadAxis)
        .addStaticFunction("numGamepads", &Input::numGamepads)
        .addStaticFunction("getGamepadId", &Input::getGamepadId)
        .addStaticFunction("getModifiers", &Input::getModifiers)
        .addStaticFunction("setActionBindings", &Input::setActionBindings)
        .addStaticFunction("getActionBindings", &Input::getActionBindings)
        .addStaticFunction("getActions", &Input::getActions)
        .addStaticFunction("clearActions", &Input::clearActions)
        .addStaticFunction("isActionPressed", &Input::isActionPressed)
        .addStaticFunction("getActionValue", &Input::getActionValue)
        .addStaticFunction("setActionValue", &Input::setActionValue)
        .addStaticFunction("getKeyName", &Input::getKeyName)
        .addStaticFunction("getMouseButtonName", &Input::getMouseButtonName)
        .addStaticFunction("getGamepadButtonName", &Input::getGamepadButtonName)
        .addStaticFunction("getGamepadAxisName", &Input::getGamepadAxisName)
        .addStaticFunction("findTouchIndex", &Input::findTouchIndex)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<System>("System")
        .addStaticFunction("getScreenWidth", [] () { return System::instance().getScreenWidth(); })
        .addStaticFunction("getScreenHeight", [] () { return System::instance().getScreenHeight(); })
        .addStaticFunction("showVirtualKeyboard", [] (std::string text) { System::instance().showVirtualKeyboard(text); })
        .addStaticFunction("hideVirtualKeyboard", [] () { System::instance().hideVirtualKeyboard(); })
        .addStaticFunction("isTouchDevice", [] () { return System::instance().isTouchDevice(); })
        .addStaticFunction("getSystemLanguage", [] () { return System::instance().getSystemLanguage(); })
        .addStaticFunction("setClipboardText", [] (std::string text) { System::instance().setClipboardText(text); })
        .addStaticFunction("getClipboardText", [] () { return System::instance().getClipboardText(); })
        .addStaticFunction("isFullscreen", [] () { return System::instance().isFullscreen(); })
        .addStaticFunction("requestFullscreen", [] () { System::instance().requestFullscreen(); })
        .addStaticFunction("exitFullscreen", [] () { System::instance().exitFullscreen(); })
        .addStaticFunction("isWindowMaximized", [] () { return System::instance().isWindowMaximized(); })
        .addStaticFunction("maximizeWindow", [] () { System::instance().maximizeWindow(); })
        .addStaticFunction("restoreWindow", [] () { System::instance().restoreWindow(); })
        .addStaticFunction("setWindowSize", [] (int width, int height) { System::instance().setWindowSize(width, height); })
        .addStaticFunction("isWindowResizable", [] () { return System::instance().isWindowResizable(); })
        .addStaticFunction("setWindowResizable", [] (bool resizable) { System::instance().setWindowResizable(resizable); })
        .addStaticFunction("setWindowTitle", [] (const std::string& title) { System::instance().setWindowTitle(title); })
        .addStaticFunction("quit", [] () { System::instance().quit(); })
        .addStaticFunction("getDirSeparator", [] () { return System::instance().getDirSeparator(); })
        .addStaticFunction("getAssetPath", [] () { return System::instance().getAssetPath(); })
        .addStaticFunction("getUserDataPath", [] () { return System::instance().getUserDataPath(); })
        .addStaticFunction("getLuaPath", [] () { return System::instance().getLuaPath(); })
        .addStaticFunction("getShaderPath", [] () { return System::instance().getShaderPath(); })

        //UserSettings not need here
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<AdMob>("AdMob")
        .addStaticProperty("errorNotAvailable", [] () -> int { return AdMob::errorNotAvailable; })
        .addStaticProperty("errorNotLoaded", [] () -> int { return AdMob::errorNotLoaded; })
        .addStaticFunction("initialize", &AdMob::initialize)
        .addStaticFunction("isInitialized", &AdMob::isInitialized)
        .addStaticFunction("setMaxAdContentRating", &AdMob::setMaxAdContentRating)
        .addStaticFunction("getMaxAdContentRating", &AdMob::getMaxAdContentRating)
        .addStaticFunction("setAgeRestriction", &AdMob::setAgeRestriction)
        .addStaticFunction("getAgeRestriction", &AdMob::getAgeRestriction)
        .addStaticFunction("setPersonalization", &AdMob::setPersonalization)
        .addStaticFunction("getPersonalization", &AdMob::getPersonalization)
        .addStaticFunction("setTestDeviceIds", &AdMob::setTestDeviceIds)
        .addStaticFunction("getTestDeviceIds", &AdMob::getTestDeviceIds)
        .addStaticFunction("requestConsent", &AdMob::requestConsent)
        .addStaticFunction("setConsentDebugGeography", &AdMob::setConsentDebugGeography)
        .addStaticFunction("getConsentDebugGeography", &AdMob::getConsentDebugGeography)
        .addStaticFunction("getConsentStatus", &AdMob::getConsentStatus)
        .addStaticFunction("canRequestAds", &AdMob::canRequestAds)
        .addStaticFunction("isPrivacyOptionsRequired", &AdMob::isPrivacyOptionsRequired)
        .addStaticFunction("showPrivacyOptionsForm", &AdMob::showPrivacyOptionsForm)
        .addStaticFunction("resetConsent", &AdMob::resetConsent)
        .addStaticFunction("loadBannerAd",
            [] (const std::string& adUnitId) { AdMob::loadBannerAd(adUnitId); },
            [] (const std::string& adUnitId, AdMobBannerSize size) { AdMob::loadBannerAd(adUnitId, size); },
            [] (const std::string& adUnitId, AdMobBannerSize size, AdMobBannerPosition position) { AdMob::loadBannerAd(adUnitId, size, position); })
        .addStaticFunction("isBannerAdLoaded", &AdMob::isBannerAdLoaded)
        .addStaticFunction("showBannerAd", &AdMob::showBannerAd)
        .addStaticFunction("hideBannerAd", &AdMob::hideBannerAd)
        .addStaticFunction("isBannerAdVisible", &AdMob::isBannerAdVisible)
        .addStaticFunction("setBannerAdPosition", &AdMob::setBannerAdPosition)
        .addStaticFunction("getBannerAdPosition", &AdMob::getBannerAdPosition)
        .addStaticFunction("removeBannerAd", &AdMob::removeBannerAd)
        .addStaticFunction("getBannerAdWidth", &AdMob::getBannerAdWidth)
        .addStaticFunction("getBannerAdHeight", &AdMob::getBannerAdHeight)
        .addStaticFunction("loadInterstitialAd", &AdMob::loadInterstitialAd)
        .addStaticFunction("isInterstitialAdLoaded", &AdMob::isInterstitialAdLoaded)
        .addStaticFunction("showInterstitialAd", &AdMob::showInterstitialAd)
        .addStaticFunction("loadRewardedAd", &AdMob::loadRewardedAd)
        .addStaticFunction("isRewardedAdLoaded", &AdMob::isRewardedAdLoaded)
        .addStaticFunction("showRewardedAd", &AdMob::showRewardedAd)
        .addStaticFunction("loadRewardedInterstitialAd", &AdMob::loadRewardedInterstitialAd)
        .addStaticFunction("isRewardedInterstitialAdLoaded", &AdMob::isRewardedInterstitialAdLoaded)
        .addStaticFunction("showRewardedInterstitialAd", &AdMob::showRewardedInterstitialAd)
        .addStaticFunction("loadAppOpenAd", &AdMob::loadAppOpenAd)
        .addStaticFunction("isAppOpenAdLoaded", &AdMob::isAppOpenAdLoaded)
        .addStaticFunction("showAppOpenAd", &AdMob::showAppOpenAd)
        .addStaticFunction("setServerSideVerificationOptions",
            [] (const std::string& userId) { AdMob::setServerSideVerificationOptions(userId, ""); },
            [] (const std::string& userId, const std::string& customData) { AdMob::setServerSideVerificationOptions(userId, customData); })
        .addStaticFunction("setAppVolume", &AdMob::setAppVolume)
        .addStaticFunction("setAppMuted", &AdMob::setAppMuted)
        .addStaticFunction("openAdInspector", &AdMob::openAdInspector)

        .addStaticProperty("onInitialized", [] () { return &AdMob::onInitialized; }, [] (lua_State* L) { AdMob::onInitialized = L; })
        .addStaticProperty("onConsentUpdated", [] () { return &AdMob::onConsentUpdated; }, [] (lua_State* L) { AdMob::onConsentUpdated = L; })
        .addStaticProperty("onAdLoaded", [] () { return &AdMob::onAdLoaded; }, [] (lua_State* L) { AdMob::onAdLoaded = L; })
        .addStaticProperty("onAdFailedToLoad", [] () { return &AdMob::onAdFailedToLoad; }, [] (lua_State* L) { AdMob::onAdFailedToLoad = L; })
        .addStaticProperty("onAdShown", [] () { return &AdMob::onAdShown; }, [] (lua_State* L) { AdMob::onAdShown = L; })
        .addStaticProperty("onAdFailedToShow", [] () { return &AdMob::onAdFailedToShow; }, [] (lua_State* L) { AdMob::onAdFailedToShow = L; })
        .addStaticProperty("onAdDismissed", [] () { return &AdMob::onAdDismissed; }, [] (lua_State* L) { AdMob::onAdDismissed = L; })
        .addStaticProperty("onAdClicked", [] () { return &AdMob::onAdClicked; }, [] (lua_State* L) { AdMob::onAdClicked = L; })
        .addStaticProperty("onAdImpression", [] () { return &AdMob::onAdImpression; }, [] (lua_State* L) { AdMob::onAdImpression = L; })
        .addStaticProperty("onUserEarnedReward", [] () { return &AdMob::onUserEarnedReward; }, [] (lua_State* L) { AdMob::onUserEarnedReward = L; })
        .addStaticProperty("onAdPaid", [] () { return &AdMob::onAdPaid; }, [] (lua_State* L) { AdMob::onAdPaid = L; })
        .addStaticProperty("onAdInspectorClosed", [] () { return &AdMob::onAdInspectorClosed; }, [] (lua_State* L) { AdMob::onAdInspectorClosed = L; })
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<PricingPhase>("PricingPhase")
        .addProperty("price", &PricingPhase::price)
        .addProperty("priceMicros", &PricingPhase::priceMicros)
        .addProperty("currencyCode", &PricingPhase::currencyCode)
        .addProperty("billingPeriod", &PricingPhase::billingPeriod)
        .addProperty("billingCycleCount", &PricingPhase::billingCycleCount)
        .addProperty("recurrenceMode", &PricingPhase::recurrenceMode)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<ProductOffer>("ProductOffer")
        .addProperty("offerToken", &ProductOffer::offerToken)
        .addProperty("offerId", &ProductOffer::offerId)
        .addProperty("basePlanId", &ProductOffer::basePlanId)
        .addProperty("tags", &ProductOffer::tags)
        .addProperty("pricingPhases", &ProductOffer::pricingPhases)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<ProductDetails>("ProductDetails")
        .addProperty("productId", &ProductDetails::productId)
        .addProperty("type", &ProductDetails::type)
        .addProperty("title", &ProductDetails::title)
        .addProperty("name", &ProductDetails::name)
        .addProperty("description", &ProductDetails::description)
        .addProperty("price", &ProductDetails::price)
        .addProperty("priceMicros", &ProductDetails::priceMicros)
        .addProperty("currencyCode", &ProductDetails::currencyCode)
        .addProperty("offers", &ProductDetails::offers)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<PurchaseDetails>("PurchaseDetails")
        .addProperty("orderId", &PurchaseDetails::orderId)
        .addProperty("productId", &PurchaseDetails::productId)
        .addProperty("productIds", &PurchaseDetails::productIds)
        .addProperty("productType", &PurchaseDetails::productType)
        .addProperty("purchaseToken", &PurchaseDetails::purchaseToken)
        .addProperty("purchaseTime", &PurchaseDetails::purchaseTime)
        .addProperty("state", &PurchaseDetails::state)
        .addProperty("quantity", &PurchaseDetails::quantity)
        .addProperty("acknowledged", &PurchaseDetails::acknowledged)
        .addProperty("autoRenewing", &PurchaseDetails::autoRenewing)
        .addProperty("suspended", &PurchaseDetails::suspended)
        .addProperty("restored", &PurchaseDetails::restored)
        .addProperty("packageName", &PurchaseDetails::packageName)
        .addProperty("obfuscatedAccountId", &PurchaseDetails::obfuscatedAccountId)
        .addProperty("obfuscatedProfileId", &PurchaseDetails::obfuscatedProfileId)
        .addProperty("originalJson", &PurchaseDetails::originalJson)
        .addProperty("signature", &PurchaseDetails::signature)
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<InAppPurchase>("InAppPurchase")
        .addStaticFunction("initialize", &InAppPurchase::initialize)
        .addStaticFunction("isReady", &InAppPurchase::isReady)
        .addStaticFunction("queryProducts", &InAppPurchase::queryProducts)
        .addStaticFunction("hasProduct", &InAppPurchase::hasProduct)
        .addStaticFunction("getProduct", &InAppPurchase::getProduct)
        .addStaticFunction("getProducts", &InAppPurchase::getProducts)
        .addStaticFunction("purchase",
            [] (const std::string& productId) { InAppPurchase::purchase(productId); },
            [] (const std::string& productId, const std::string& offerToken) { InAppPurchase::purchase(productId, offerToken); })
        .addStaticFunction("changeSubscription",
            [] (const std::string& productId, const std::string& offerToken, const std::string& oldPurchaseToken) { InAppPurchase::changeSubscription(productId, offerToken, oldPurchaseToken); },
            [] (const std::string& productId, const std::string& offerToken, const std::string& oldPurchaseToken, SubscriptionReplacementMode mode) { InAppPurchase::changeSubscription(productId, offerToken, oldPurchaseToken, mode); })
        .addStaticFunction("acknowledgePurchase", &InAppPurchase::acknowledgePurchase)
        .addStaticFunction("consumePurchase", &InAppPurchase::consumePurchase)
        .addStaticFunction("queryPurchases", &InAppPurchase::queryPurchases)
        .addStaticFunction("restorePurchases", &InAppPurchase::restorePurchases)
        .addStaticFunction("getPurchases", &InAppPurchase::getPurchases)
        .addStaticFunction("isPurchased", &InAppPurchase::isPurchased)
        .addStaticFunction("setObfuscatedAccountId", &InAppPurchase::setObfuscatedAccountId)
        .addStaticFunction("setObfuscatedProfileId", &InAppPurchase::setObfuscatedProfileId)
        .addStaticFunction("openSubscriptionManagement",
            [] () { InAppPurchase::openSubscriptionManagement(); },
            [] (const std::string& productId) { InAppPurchase::openSubscriptionManagement(productId); })
        .addStaticFunction("showInAppMessages", &InAppPurchase::showInAppMessages)

        .addStaticProperty("onInitialized", [] () { return &InAppPurchase::onInitialized; }, [] (lua_State* L) { InAppPurchase::onInitialized = L; })
        .addStaticProperty("onDisconnected", [] () { return &InAppPurchase::onDisconnected; }, [] (lua_State* L) { InAppPurchase::onDisconnected = L; })
        .addStaticProperty("onProductsQueried", [] () { return &InAppPurchase::onProductsQueried; }, [] (lua_State* L) { InAppPurchase::onProductsQueried = L; })
        .addStaticProperty("onPurchaseUpdated", [] () { return &InAppPurchase::onPurchaseUpdated; }, [] (lua_State* L) { InAppPurchase::onPurchaseUpdated = L; })
        .addStaticProperty("onPurchaseFailed", [] () { return &InAppPurchase::onPurchaseFailed; }, [] (lua_State* L) { InAppPurchase::onPurchaseFailed = L; })
        .addStaticProperty("onPurchasesQueried", [] () { return &InAppPurchase::onPurchasesQueried; }, [] (lua_State* L) { InAppPurchase::onPurchasesQueried = L; })
        .addStaticProperty("onPurchaseAcknowledged", [] () { return &InAppPurchase::onPurchaseAcknowledged; }, [] (lua_State* L) { InAppPurchase::onPurchaseAcknowledged = L; })
        .addStaticProperty("onPurchaseConsumed", [] () { return &InAppPurchase::onPurchaseConsumed; }, [] (lua_State* L) { InAppPurchase::onPurchaseConsumed = L; })
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<WebPortal>("WebPortal")
        .addStaticFunction("getPortal", &WebPortal::getPortal)
        .addStaticFunction("initialize", &WebPortal::initialize)
        .addStaticFunction("getEnvironment", &WebPortal::getEnvironment)
        .addStaticFunction("isAvailable", &WebPortal::isAvailable)
        .addStaticFunction("requestAd", &WebPortal::requestAd)
        .addStaticFunction("gameplayStart", &WebPortal::gameplayStart)
        .addStaticFunction("gameplayStop", &WebPortal::gameplayStop)
        .addStaticFunction("loadingStart", &WebPortal::loadingStart)
        .addStaticFunction("loadingStop", &WebPortal::loadingStop)
        .addStaticFunction("happytime", &WebPortal::happytime)
        .addStaticFunction("loadData", &WebPortal::loadData)
        .addStaticFunction("saveData", &WebPortal::saveData)

        .addStaticProperty("onInitialized", [] () { return &WebPortal::onInitialized; }, [] (lua_State* L) { WebPortal::onInitialized = L; })
        .addStaticProperty("onAdStarted", [] () { return &WebPortal::onAdStarted; }, [] (lua_State* L) { WebPortal::onAdStarted = L; })
        .addStaticProperty("onAdFinished", [] () { return &WebPortal::onAdFinished; }, [] (lua_State* L) { WebPortal::onAdFinished = L; })
        .addStaticProperty("onAdError", [] () { return &WebPortal::onAdError; }, [] (lua_State* L) { WebPortal::onAdError = L; })
        .addStaticProperty("onDataLoaded", [] () { return &WebPortal::onDataLoaded; }, [] (lua_State* L) { WebPortal::onDataLoaded = L; })
        .addStaticProperty("onDataLoadFailed", [] () { return &WebPortal::onDataLoadFailed; }, [] (lua_State* L) { WebPortal::onDataLoadFailed = L; })
        .addStaticProperty("onDataSaveFailed", [] () { return &WebPortal::onDataSaveFailed; }, [] (lua_State* L) { WebPortal::onDataSaveFailed = L; })
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<NativePlugin>("NativePlugin")
        .addStaticFunction("getPlugins", &NativePlugin::getPlugins)
        .addStaticFunction("has", &NativePlugin::has)
        .addStaticFunction("call", &callLuaPlugin)

        .addStaticProperty("onEvent", [] () { return &NativePlugin::onEvent; }, [] (lua_State* L) { NativePlugin::onEvent = L; })
        .endClass();

    luabridge::getGlobalNamespace(L)
        .beginClass<Network>("Network")
        .addStaticProperty("ALL", [] () -> int { return Network::ALL; })
        .addStaticProperty("SERVER", [] () -> int { return Network::SERVER; })
        .addStaticFunction("host",
            [] (int port) { return Network::host((uint16_t)port); },
            [] (int port, int maxPeers) { return Network::host((uint16_t)port, maxPeers); })
        .addStaticFunction("hostOffline", &Network::hostOffline)
        .addStaticFunction("connect",
            [] (const std::string& address) { return Network::connect(address); },
            [] (const std::string& address, int port) { return Network::connect(address, (uint16_t)port); })
        .addStaticFunction("close", &Network::close)
        .addStaticFunction("disconnect", &Network::disconnect)
        .addStaticFunction("announce",
            [] (const std::string& info) { return Network::announce(info); },
            [] (const std::string& info, int port) { return Network::announce(info, (uint16_t)port); })
        .addStaticFunction("stopAnnounce", &Network::stopAnnounce)
        .addStaticFunction("startSearch",
            [] () { return Network::startSearch(); },
            [] (int port) { return Network::startSearch((uint16_t)port); })
        .addStaticFunction("stopSearch", &Network::stopSearch)
        .addStaticFunction("getFoundHosts", &getLuaFoundHosts)
        .addStaticFunction("getLocalAddress", &Network::getLocalAddress)
        .addStaticProperty("state", &Network::getState)
        .addStaticFunction("isServer", &Network::isServer)
        .addStaticFunction("isConnected", &Network::isConnected)
        .addStaticProperty("id", &Network::getId)
        .addStaticFunction("getPeers", &getLuaPeers)
        .addStaticFunction("getPing",
            [] () { return Network::getPing(); },
            [] (int peer) { return Network::getPing(peer); })
        .addStaticFunction("setVersion", &Network::setVersion)
        .addStaticFunction("setSimulation", &Network::setSimulation)
        .addStaticFunction("registerRpc", &registerLuaRpc)
        .addStaticFunction("unregisterRpc", &Network::unregisterRpc)
        .addStaticFunction("rpc", &sendReliableLuaRpc)
        .addStaticFunction("rpcUnreliable", &sendUnreliableLuaRpc)
        .addStaticFunction("spawn",
            [] (const std::string& bundle, Scene* scene) { return Network::spawn(bundle, scene); },
            [] (const std::string& bundle, Scene* scene, int owner) { return Network::spawn(bundle, scene, owner); })
        .addStaticFunction("getOwner", &Network::getOwner)
        .addStaticFunction("isOwner", &Network::isOwner)
        .addStaticFunction("sync", &registerLuaSync)

        .addStaticProperty("onPeerConnected", [] () { return &Network::onPeerConnected; }, [] (lua_State* L) { Network::onPeerConnected = L; })
        .addStaticProperty("onPeerDisconnected", [] () { return &Network::onPeerDisconnected; }, [] (lua_State* L) { Network::onPeerDisconnected = L; })
        .addStaticProperty("onConnected", [] () { return &Network::onConnected; }, [] (lua_State* L) { Network::onConnected = L; })
        .addStaticProperty("onConnectionFailed", [] () { return &Network::onConnectionFailed; }, [] (lua_State* L) { Network::onConnectionFailed = L; })
        .addStaticProperty("onDisconnected", [] () { return &Network::onDisconnected; }, [] (lua_State* L) { Network::onDisconnected = L; })
        .addStaticProperty("onHostFound", [] () { return &Network::onHostFound; }, [] (lua_State* L) { Network::onHostFound = L; })
        .addStaticProperty("onHostLost", [] () { return &Network::onHostLost; }, [] (lua_State* L) { Network::onHostLost = L; })
        .endClass();
}

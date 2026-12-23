// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef LuaBridgeAddon_h
#define LuaBridgeAddon_h

#include "Scene.h"
#include "Input.h"
#include "service/AdMob.h"
#include "service/InAppPurchase.h"
#include "service/WebPortal.h"
#include "service/NativePlugin.h"
#include "networking/NetworkSession.h"
#include "FileData.h"
#include "thread/ResourceProgress.h"
#include "texture/Material.h"
#include "texture/Framebuffer.h"
#include "util/NothrowMap.h"

using namespace doriax;

namespace luabridge
{

    // need to specialized luabridge::Stack and use enum in arguments
    template <class T>
    struct EnumWrapper
    {
        static auto push(lua_State* L, T value) -> std::enable_if_t<std::is_enum_v<T>, luabridge::Result>
        {
            lua_pushinteger(L, static_cast<std::size_t>(value));
            return {};
        }

        static auto get(lua_State* L, int index) -> std::enable_if_t<std::is_enum_v<T>, luabridge::TypeResult<T>>
        {
            return static_cast<T>(lua_tointeger(L, index));
        }

        static auto isInstance(lua_State* L, int index) -> std::enable_if_t<std::is_enum_v<T>, bool>
        {
            if (lua_type(L, index) == LUA_TNUMBER)
                return luabridge::is_integral_representable_by<std::size_t>(L, index);

            return false;
        }
    };

    // EnumWrapper casts through size_t, which breaks negative values on 32-bit
    template <class T>
    struct SignedEnumWrapper : EnumWrapper<T>
    {
        static auto push(lua_State* L, T value) -> std::enable_if_t<std::is_enum_v<T>, luabridge::Result>
        {
            lua_pushinteger(L, static_cast<lua_Integer>(value));
            return {};
        }

        static auto isInstance(lua_State* L, int index) -> std::enable_if_t<std::is_enum_v<T>, bool>
        {
            if (lua_type(L, index) == LUA_TNUMBER)
                return luabridge::is_integral_representable_by<int>(L, index);

            return false;
        }
    };

    template<> struct Stack<Scaling> : EnumWrapper<Scaling>{};
    template<> struct Stack<Platform> : EnumWrapper<Platform>{};
    template<> struct Stack<GraphicBackend> : EnumWrapper<GraphicBackend>{};
    template<> struct Stack<TextureStrategy> : EnumWrapper<TextureStrategy>{};
    template<> struct Stack<TextureType> : EnumWrapper<TextureType>{};
    template<> struct Stack<ColorFormat> : EnumWrapper<ColorFormat>{};
    template<> struct Stack<PrimitiveType> : EnumWrapper<PrimitiveType>{};
    template<> struct Stack<CullingMode> : EnumWrapper<CullingMode>{};
    template<> struct Stack<WindingOrder> : EnumWrapper<WindingOrder>{};
    template<> struct Stack<MaterialAlphaMode> : EnumWrapper<MaterialAlphaMode>{};
    template<> struct Stack<TextureFilter> : EnumWrapper<TextureFilter>{};
    template<> struct Stack<TextureWrap> : EnumWrapper<TextureWrap>{};
    template<> struct Stack<AdMobFormat> : EnumWrapper<AdMobFormat>{};
    template<> struct Stack<AdMobBannerSize> : EnumWrapper<AdMobBannerSize>{};
    template<> struct Stack<AdMobBannerPosition> : EnumWrapper<AdMobBannerPosition>{};
    template<> struct Stack<AdMobRating> : EnumWrapper<AdMobRating>{};
    template<> struct Stack<AdMobAgeRestriction> : EnumWrapper<AdMobAgeRestriction>{};
    template<> struct Stack<AdMobPersonalization> : EnumWrapper<AdMobPersonalization>{};
    template<> struct Stack<AdMobConsentStatus> : EnumWrapper<AdMobConsentStatus>{};
    template<> struct Stack<AdMobDebugGeography> : EnumWrapper<AdMobDebugGeography>{};
    template<> struct Stack<AdMobPrecision> : EnumWrapper<AdMobPrecision>{};
    template<> struct Stack<ProductType> : EnumWrapper<ProductType>{};
    template<> struct Stack<WebPortalType> : EnumWrapper<WebPortalType>{};
    template<> struct Stack<WebPortalAdType> : EnumWrapper<WebPortalAdType>{};
    template<> struct Stack<WebPortalEnvironment> : EnumWrapper<WebPortalEnvironment>{};
    template<> struct Stack<NetworkState> : EnumWrapper<NetworkState>{};
    template<> struct Stack<PurchaseState> : EnumWrapper<PurchaseState>{};
    template<> struct Stack<BillingResponse> : SignedEnumWrapper<BillingResponse>{};
    template<> struct Stack<RecurrenceMode> : EnumWrapper<RecurrenceMode>{};
    template<> struct Stack<SubscriptionReplacementMode> : EnumWrapper<SubscriptionReplacementMode>{};
    template<> struct Stack<CursorType> : EnumWrapper<CursorType>{};
    template<> struct Stack<MouseMode> : EnumWrapper<MouseMode>{};
    template<> struct Stack<NavigationDirection> : EnumWrapper<NavigationDirection>{};
    template<> struct Stack<ResourceLoadState> : EnumWrapper<ResourceLoadState>{};
    template<> struct Stack<LightState> : EnumWrapper<LightState>{};
    template<> struct Stack<UIEventState> : EnumWrapper<UIEventState>{};
    template<> struct Stack<ShaderType> : EnumWrapper<ShaderType>{};

    template<> struct Stack<EntityPool> : EnumWrapper<EntityPool>{};

    template<> struct Stack<ResourceType> : EnumWrapper<ResourceType>{};

    template<> struct Stack<RotationOrder> : EnumWrapper<RotationOrder>{};

    template<class K, class V, class C> struct Stack<NothrowMap<K, V, C>> : Stack<std::map<K, V, C>>{};

    template<> struct Stack<FogType> : EnumWrapper<FogType>{};

    template<> struct Stack<FogQuality> : EnumWrapper<FogQuality>{};
    template<> struct Stack<WaterWaveType> : EnumWrapper<WaterWaveType>{};
    template<> struct Stack<WaterExclusionShape> : EnumWrapper<WaterExclusionShape>{};
    template<> struct Stack<ReflectionProbeMode> : EnumWrapper<ReflectionProbeMode>{};
    template<> struct Stack<ReflectionProbeUpdateMode> : EnumWrapper<ReflectionProbeUpdateMode>{};
    template<> struct Stack<CameraType> : EnumWrapper<CameraType>{};
    template<> struct Stack<FrustumPlane> : EnumWrapper<FrustumPlane>{};
    template<> struct Stack<LightType> : EnumWrapper<LightType>{};
    template<> struct Stack<Occluder2DShape> : EnumWrapper<Occluder2DShape>{};
    template<> struct Stack<ShadowQuality> : EnumWrapper<ShadowQuality>{};
    template<> struct Stack<FilterPath> : EnumWrapper<FilterPath>{};
    template<> struct Stack<ToneMapping> : EnumWrapper<ToneMapping>{};
    template<> struct Stack<SoundState> : EnumWrapper<SoundState>{};
    template<> struct Stack<SoundAttenuation> : EnumWrapper<SoundAttenuation>{};

    template<> struct Stack<EaseType> : EnumWrapper<EaseType>{};
    template<> struct Stack<ActionState> : EnumWrapper<ActionState>{};

    template<> struct Stack<FileErrors> : EnumWrapper<FileErrors>{};

    template<> struct Stack<AnchorPreset> : EnumWrapper<AnchorPreset>{};
    template<> struct Stack<ContainerType> : EnumWrapper<ContainerType>{};
    template<> struct Stack<PivotPreset> : EnumWrapper<PivotPreset>{};
    template<> struct Stack<TextAlign> : EnumWrapper<TextAlign>{};

    template<> struct Stack<ScrollbarType> : EnumWrapper<ScrollbarType>{};
    template<> struct Stack<ProgressbarType> : EnumWrapper<ProgressbarType>{};
    template<> struct Stack<ProgressbarFillMode> : EnumWrapper<ProgressbarFillMode>{};
    template<> struct Stack<ImageFillDirection> : EnumWrapper<ImageFillDirection>{};

    template<> struct Stack<Shape2DType> : EnumWrapper<Shape2DType>{};
    template<> struct Stack<Shape3DType> : EnumWrapper<Shape3DType>{};
    template<> struct Stack<BodyType> : EnumWrapper<BodyType>{};
    template<> struct Stack<Joint2DType> : EnumWrapper<Joint2DType>{};
    template<> struct Stack<Joint3DType> : EnumWrapper<Joint3DType>{};
    template<> struct Stack<Body3DMotionQuality> : EnumWrapper<Body3DMotionQuality>{};
    template<> struct Stack<Shape3DBuildQuality> : EnumWrapper<Shape3DBuildQuality>{};
    template<> struct Stack<Joint3DMotorState> : EnumWrapper<Joint3DMotorState>{};
    template<> struct Stack<Character3DGroundState> : EnumWrapper<Character3DGroundState>{};
    template<> struct Stack<Character2DGroundState> : EnumWrapper<Character2DGroundState>{};
    template<> struct Stack<Ragdoll3DMode> : EnumWrapper<Ragdoll3DMode>{};
    template<> struct Stack<Ragdoll2DMode> : EnumWrapper<Ragdoll2DMode>{};
    template<> struct Stack<Ragdoll2DShape> : EnumWrapper<Ragdoll2DShape>{};
    template<> struct Stack<Ragdoll3DShape> : EnumWrapper<Ragdoll3DShape>{};
    template<> struct Stack<IK3DType> : EnumWrapper<IK3DType>{};

    // A plugin value is nil, a boolean, a number or a string in Lua
    template <>
    struct Stack <PluginValue>
    {
        static Result push(lua_State* L, const PluginValue& value)
        {
            switch (value.getType()){
                case PluginValueType::BOOLEAN:
                    lua_pushboolean(L, value.asBool());
                    break;
                case PluginValueType::INTEGER:
                    lua_pushinteger(L, static_cast<lua_Integer>(value.asInteger()));
                    break;
                case PluginValueType::NUMBER:
                    lua_pushnumber(L, static_cast<lua_Number>(value.asNumber()));
                    break;
                case PluginValueType::STRING: {
                    const std::string text = value.asString();
                    lua_pushlstring(L, text.data(), text.size());
                    break;
                }
                default:
                    lua_pushnil(L);
                    break;
            }

            return {};
        }

        static TypeResult<PluginValue> get(lua_State* L, int index)
        {
            switch (lua_type(L, index)){
                case LUA_TNONE:
                case LUA_TNIL:
                    return PluginValue();
                case LUA_TBOOLEAN:
                    return PluginValue(lua_toboolean(L, index) != 0);
                case LUA_TNUMBER:
                    if (lua_isinteger(L, index))
                        return PluginValue(static_cast<long long>(lua_tointeger(L, index)));
                    return PluginValue(static_cast<double>(lua_tonumber(L, index)));
                case LUA_TSTRING: {
                    size_t length = 0;
                    const char* text = lua_tolstring(L, index, &length);
                    return PluginValue(std::string(text, length));
                }
                default:
                    return makeErrorCode(ErrorCode::InvalidTypeCast);
            }
        }

        static bool isInstance(lua_State* L, int index)
        {
            const int type = lua_type(L, index);
            return type == LUA_TNONE || type == LUA_TNIL || type == LUA_TBOOLEAN || type == LUA_TNUMBER || type == LUA_TSTRING;
        }
    };

    template <>
    struct Stack <Touch>
    {
        static Result push(lua_State* L, Touch touch)
        {
            lua_newtable(L);

            lua_pushinteger(L, touch.pointer);
            lua_setfield(L, -2, "pointer");

            if (!luabridge::push(L, touch.position))
                return makeErrorCode(ErrorCode::LuaStackOverflow);
            lua_setfield(L, -2, "position");

            return {};
        }

        static TypeResult<Touch> get(lua_State* L, int index)
        {
            lua_getfield(L, index, "pointer");
            if (lua_type(L, -1) != LUA_TNUMBER)
                return makeErrorCode(ErrorCode::InvalidTypeCast);
            if (! is_integral_representable_by<int>(L, -1))
                return makeErrorCode(ErrorCode::IntegerDoesntFitIntoLuaInteger);
            int pointer = lua_tointeger(L, -1);

            lua_getfield(L, index, "position");
            auto result = luabridge::get<Vector2>(L, -1);
            if (! result)
                return result.error();
            Vector2 position = *result;

            Touch touch = {pointer, position};
            return touch;
        }

        static bool isInstance (lua_State* L, int index)
        {
            if (lua_type (L, index) != LUA_TTABLE)
                return false;
            if (lua_getfield(L, index, "pointer") != LUA_TNUMBER)
                return false;
            if (!is_integral_representable_by<int>(L, -1))
                return false;
            if (lua_getfield(L, index, "position") != LUA_TUSERDATA)
                return false;
            if (!Stack<Vector2>::isInstance(L, -1))
                return false;

            return true;
        }
    };

    // Entity type is not necessary here because it already exists Stack<unsigned int>

    template <>
    struct Stack <Signature>
    {
        static Result push(lua_State* L, Signature sig)
        {
            lua_pushstring(L, sig.to_string().c_str());
            return {};
        }

        static TypeResult<Signature> get(lua_State* L, int index)
        {
            if (lua_type(L, index) != LUA_TSTRING)
                return makeErrorCode(ErrorCode::InvalidTypeCast);
            return Signature(lua_tostring(L, index));
        }

        static bool isInstance (lua_State* L, int index)
        {
            return lua_type(L, index) == LUA_TSTRING;
        }
    };

    // overloads check isInstance first, which refuses nil, but nil clears a framebuffer texture
    template <>
    struct Stack <Framebuffer*> : detail::StackOpSelector<Framebuffer*, true>
    {
        static bool isInstance (lua_State* L, int index)
        {
            return lua_isnil(L, index) || detail::StackOpSelector<Framebuffer*, true>::isInstance(L, index);
        }
    };
}

#endif /* LuaBridgeAddon_h */

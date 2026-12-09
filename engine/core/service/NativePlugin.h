// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef NATIVEPLUGIN_H
#define NATIVEPLUGIN_H

#include "Export.h"
#include "util/FunctionSubscribe.h"
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace doriax {

    enum class PluginValueType{
        NIL,
        BOOLEAN,
        INTEGER,
        NUMBER,
        STRING
    };

    // What a plugin call takes and returns: nothing, a boolean, an integer, a number or a string
    class DORIAX_API PluginValue {
    private:
        PluginValueType type = PluginValueType::NIL;
        bool boolean = false;
        long long integer = 0;
        double number = 0;
        std::string string;

    public:
        PluginValue() = default;
        PluginValue(bool value);
        PluginValue(double value);
        PluginValue(float value);
        PluginValue(const char* value);
        PluginValue(const std::string& value);

        template<typename T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>, int> = 0>
        PluginValue(T value): type(PluginValueType::INTEGER), integer(static_cast<long long>(value)) {}

        PluginValueType getType() const;
        bool isNil() const;

        // The default comes back when the value has another type; numbers convert to each other
        bool asBool(bool defaultValue = false) const;
        long long asInteger(long long defaultValue = 0) const;
        double asNumber(double defaultValue = 0) const;
        std::string asString(const std::string& defaultValue = "") const;

        bool operator==(const PluginValue& other) const;
        bool operator!=(const PluginValue& other) const;
    };

    namespace plugin_detail {

        template<typename>
        inline constexpr bool unsupported = false;

        // How well a value fits a parameter: -1 not at all, higher is closer
        template<typename T>
        int fit(const PluginValue& value){
            using V = std::decay_t<T>;
            const PluginValueType type = value.getType();
            if constexpr (std::is_same_v<V, PluginValue>){
                return 1;
            }else if constexpr (std::is_same_v<V, bool>){
                return (type == PluginValueType::BOOLEAN) ? 2 : -1;
            }else if constexpr (std::is_integral_v<V>){
                // a float loses its fraction, so it fits least
                return (type == PluginValueType::INTEGER) ? 2 : (type == PluginValueType::NUMBER) ? 0 : -1;
            }else if constexpr (std::is_floating_point_v<V>){
                return (type == PluginValueType::NUMBER) ? 2 : (type == PluginValueType::INTEGER) ? 1 : -1;
            }else if constexpr (std::is_same_v<V, std::string>){
                return (type == PluginValueType::STRING) ? 2 : -1;
            }else{
                static_assert(unsupported<V>, "Plugin methods take bool, numbers, std::string and PluginValue");
                return -1;
            }
        }

        template<typename T>
        std::decay_t<T> argument(const PluginValue& value){
            using V = std::decay_t<T>;
            if constexpr (std::is_same_v<V, PluginValue>){
                return value;
            }else if constexpr (std::is_same_v<V, bool>){
                return value.asBool();
            }else if constexpr (std::is_integral_v<V>){
                return static_cast<V>(value.asInteger());
            }else if constexpr (std::is_floating_point_v<V>){
                return static_cast<V>(value.asNumber());
            }else{
                return value.asString();
            }
        }

        template<typename F>
        PluginValue result(F&& function){
            using R = std::invoke_result_t<F>;
            if constexpr (std::is_void_v<R>){
                function();
                return PluginValue();
            }else{
                return PluginValue(function());
            }
        }

    }

    // Base of a C++ plugin, which NativePlugin calls on the engine thread
    class DORIAX_API Plugin {

        friend class NativePlugin;

    private:
        struct Method {
            int arity = 0; // -1 takes any number of values
            std::function<int(const std::vector<PluginValue>&)> fit;
            std::function<PluginValue(const std::vector<PluginValue>&)> invoke;
        };

        std::string name;
        std::map<std::string, std::vector<Method>> methods;

        template<typename Ret, typename... Args, size_t... I>
        void addTyped(const std::string& method, std::function<Ret(Args...)> function, std::index_sequence<I...>){
            Method entry;
            entry.arity = static_cast<int>(sizeof...(Args));
            entry.fit = [](const std::vector<PluginValue>& values){
                (void)values;
                const int fits[] = {0, plugin_detail::fit<Args>(values[I])...};
                // one more than any number of values gets
                int total = 1;
                for (int fit : fits){
                    if (fit < 0) return -1;
                    total += fit;
                }
                return total;
            };
            entry.invoke = [function](const std::vector<PluginValue>& values){
                (void)values;
                return plugin_detail::result([&](){ return function(plugin_detail::argument<Args>(values[I])...); });
            };
            methods[method].push_back(std::move(entry));
        }

        template<typename Ret, typename... Args>
        void addFunction(const std::string& method, std::function<Ret(Args...)> function){
            if constexpr (sizeof...(Args) == 1 && (std::is_same_v<std::decay_t<Args>, std::vector<PluginValue>> && ...)){
                Method entry;
                entry.arity = -1;
                entry.fit = [](const std::vector<PluginValue>&){ return 0; };
                entry.invoke = [function](const std::vector<PluginValue>& values){
                    return plugin_detail::result([&](){ return function(values); });
                };
                methods[method].push_back(std::move(entry));
            }else{
                addTyped(method, std::move(function), std::index_sequence_for<Args...>{});
            }
        }

        void emitValues(const std::string& event, std::vector<PluginValue> values);

    protected:
        // Callable by this name. Takes bool, numbers, std::string or PluginValue;
        // one std::vector<PluginValue> parameter takes any values
        template<typename T, typename Ret, typename... Args>
        void addMethod(const std::string& method, Ret (T::*function)(Args...)){
            T* object = static_cast<T*>(this);
            addFunction(method, std::function<Ret(Args...)>([object, function](Args... args) -> Ret {
                return (object->*function)(std::forward<Args>(args)...);
            }));
        }

        template<typename T, typename Ret, typename... Args>
        void addMethod(const std::string& method, Ret (T::*function)(Args...) const){
            const T* object = static_cast<const T*>(this);
            addFunction(method, std::function<Ret(Args...)>([object, function](Args... args) -> Ret {
                return (object->*function)(std::forward<Args>(args)...);
            }));
        }

        // A lambda or a function
        template<typename F, std::enable_if_t<!std::is_member_function_pointer_v<std::decay_t<F>>, int> = 0>
        void addMethod(const std::string& method, F function){
            addFunction(method, std::function(std::move(function)));
        }

        // To NativePlugin::onEvent at the start of a frame, from any thread
        template<typename... Values>
        void emit(const std::string& event, Values&&... values){
            emitValues(event, std::vector<PluginValue>{PluginValue(std::forward<Values>(values))...});
        }

    public:
        Plugin() = default;
        virtual ~Plugin() = default;

        Plugin(const Plugin&) = delete;
        Plugin& operator=(const Plugin&) = delete;

        // The name NativePlugin calls it by
        const std::string& getName() const;

        virtual void onCreate() {}
        virtual void onDestroy() {}
        virtual void onPause() {}
        virtual void onResume() {}

        // False when no method of that name takes these values
        bool call(const std::string& method, const std::vector<PluginValue>& args, PluginValue& result);
    };

    // What a platform with plugins implements, see System::getNativePluginBackend.
    // Called from the engine thread, events come back through NativePlugin::systemEvent.
    class DORIAX_API NativePluginBackend {
    public:
        virtual ~NativePluginBackend() = default;

        virtual std::vector<std::string> getPlugins() = 0;
        virtual bool hasPlugin(const std::string& plugin) = 0;
        // nil when the plugin has no such method, or it failed
        virtual PluginValue call(const std::string& plugin, const std::string& method, const std::vector<PluginValue>& args) = 0;

        // Engine pauses, for plugins the platform doesn't tell
        virtual void onPause() {}
        virtual void onResume() {}
    };

    // Plugins of the build, the platform's and C++ ones
    class DORIAX_API NativePlugin {

        friend class Engine;

    private:
        static std::mutex eventMutex;
        static std::vector<std::function<void()>> pendingEvents;

        static std::map<std::string, std::unique_ptr<Plugin>> plugins;
        // missing plugins already warned about
        static std::set<std::string> warnedPlugins;

        static bool hasPlatformPlugin(const std::string& name);

        // Called by Engine
        static void dispatchEvents();
        static void clearSubscriptions();
        static void removeSubscriptionsByTag(const std::string& substring);

    public:
        // C++ plugins end and events drop: at shutdown, at Play stop
        static void reset();
        // The app paused or resumed, from Engine and from Play
        static void pausePlugins();
        static void resumePlugins();

        // Names of the plugins in this build, sorted
        static std::vector<std::string> getPlugins();
        static bool has(const std::string& plugin);

        // Nil when missing or for no result; a platform plugin answers first
        static PluginValue callArgs(const std::string& plugin, const std::string& method, const std::vector<PluginValue>& args);

        template<typename... Args>
        static PluginValue call(const std::string& plugin, const std::string& method, Args&&... args){
            return callArgs(plugin, method, std::vector<PluginValue>{PluginValue(std::forward<Args>(args))...});
        }

        // A C++ plugin, replacing one of the same name; left out where
        // a platform part of that name answers
        static void addPlugin(const std::string& name, std::unique_ptr<Plugin> plugin);

        // The same, creating T only where it will run
        template<typename T>
        static void addPlugin(const std::string& name){
            if (!hasPlatformPlugin(name)) addPlugin(name, std::make_unique<T>());
        }
        static bool removePlugin(const std::string& name);
        static void clearPlugins();
        // The C++ plugin of that name, null for a platform one
        static Plugin* getPlugin(const std::string& name);

        // plugin, event and the values the plugin sent with it
        static FunctionSubscribe<void(std::string, std::string, std::vector<PluginValue>)> onEvent;

        // Platform callback, safe from any thread
        static void systemEvent(const std::string& plugin, const std::string& event, const std::vector<PluginValue>& args);
    };

}

#endif //NATIVEPLUGIN_H

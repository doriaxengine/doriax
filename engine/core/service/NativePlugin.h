// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef NATIVEPLUGIN_H
#define NATIVEPLUGIN_H

#include "Export.h"
#include "util/FunctionSubscribe.h"
#include <functional>
#include <mutex>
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

    // What a platform with plugins implements, see System::getNativePluginBackend.
    // Called from the engine thread, events come back through NativePlugin::systemEvent.
    class DORIAX_API NativePluginBackend {
    public:
        virtual ~NativePluginBackend() = default;

        virtual std::vector<std::string> getPlugins() = 0;
        virtual bool hasPlugin(const std::string& plugin) = 0;
        // nil when the plugin has no such method, or it failed
        virtual PluginValue call(const std::string& plugin, const std::string& method, const std::vector<PluginValue>& args) = 0;
    };

    // The platform plugins of the export, like the Android plugins of a project.
    // Methods run on the engine thread, events arrive at the start of a frame.
    class DORIAX_API NativePlugin {

        friend class Engine;

    private:
        static std::mutex eventMutex;
        static std::vector<std::function<void()>> pendingEvents;

        // Called by Engine
        static void dispatchEvents();
        static void clearSubscriptions();
        static void removeSubscriptionsByTag(const std::string& substring);
        static void reset();

    public:
        // Names of the plugins in this build, none in the editor
        static std::vector<std::string> getPlugins();
        static bool has(const std::string& plugin);

        // Nil when the plugin or the method is missing, and for methods that return nothing
        static PluginValue callArgs(const std::string& plugin, const std::string& method, const std::vector<PluginValue>& args);

        template<typename... Args>
        static PluginValue call(const std::string& plugin, const std::string& method, Args&&... args){
            return callArgs(plugin, method, std::vector<PluginValue>{PluginValue(std::forward<Args>(args))...});
        }

        // plugin, event and the values the plugin sent with it
        static FunctionSubscribe<void(std::string, std::string, std::vector<PluginValue>)> onEvent;

        // Platform callback, safe from any thread
        static void systemEvent(const std::string& plugin, const std::string& event, const std::vector<PluginValue>& args);
    };

}

#endif //NATIVEPLUGIN_H

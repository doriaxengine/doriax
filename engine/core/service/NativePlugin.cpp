// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "NativePlugin.h"

#include "Log.h"
#include "System.h"

#include <set>

using namespace doriax;

namespace {
    NativePluginBackend* getBackend(){
        return System::instance().getNativePluginBackend();
    }

    // Once per plugin: scripts may call every frame
    void warnMissing(const std::string& plugin){
        static std::set<std::string> warned;
        if (warned.insert(plugin).second){
            Log::warn("Plugin \"%s\" is not in this build. Check NativePlugin::has before calling it.", plugin.c_str());
        }
    }
}

PluginValue::PluginValue(bool value): type(PluginValueType::BOOLEAN), boolean(value) {}

PluginValue::PluginValue(double value): type(PluginValueType::NUMBER), number(value) {}

PluginValue::PluginValue(float value): type(PluginValueType::NUMBER), number(value) {}

PluginValue::PluginValue(const char* value){
    if (value){
        type = PluginValueType::STRING;
        string = value;
    }
}

PluginValue::PluginValue(const std::string& value): type(PluginValueType::STRING), string(value) {}

PluginValueType PluginValue::getType() const{
    return type;
}

bool PluginValue::isNil() const{
    return type == PluginValueType::NIL;
}

bool PluginValue::asBool(bool defaultValue) const{
    return (type == PluginValueType::BOOLEAN) ? boolean : defaultValue;
}

long long PluginValue::asInteger(long long defaultValue) const{
    if (type == PluginValueType::INTEGER)
        return integer;
    if (type == PluginValueType::NUMBER)
        return static_cast<long long>(number);
    return defaultValue;
}

double PluginValue::asNumber(double defaultValue) const{
    if (type == PluginValueType::NUMBER)
        return number;
    if (type == PluginValueType::INTEGER)
        return static_cast<double>(integer);
    return defaultValue;
}

std::string PluginValue::asString(const std::string& defaultValue) const{
    return (type == PluginValueType::STRING) ? string : defaultValue;
}

bool PluginValue::operator==(const PluginValue& other) const{
    if (type != other.type)
        return false;

    switch (type){
        case PluginValueType::BOOLEAN: return boolean == other.boolean;
        case PluginValueType::INTEGER: return integer == other.integer;
        case PluginValueType::NUMBER: return number == other.number;
        case PluginValueType::STRING: return string == other.string;
        default: return true;
    }
}

bool PluginValue::operator!=(const PluginValue& other) const{
    return !(*this == other);
}

std::mutex NativePlugin::eventMutex;
std::vector<std::function<void()>> NativePlugin::pendingEvents;

FunctionSubscribe<void(std::string, std::string, std::vector<PluginValue>)> NativePlugin::onEvent;

void NativePlugin::dispatchEvents(){
    std::vector<std::function<void()>> events;
    {
        std::lock_guard<std::mutex> lock(eventMutex);
        events.swap(pendingEvents);
    }
    // events sent by these callbacks wait for the next frame
    for (auto& event : events){
        event();
    }
}

void NativePlugin::clearSubscriptions(){
    onEvent.clear();
}

void NativePlugin::removeSubscriptionsByTag(const std::string& substring){
    onEvent.removeByTagSubstring(substring);
}

void NativePlugin::reset(){
    std::lock_guard<std::mutex> lock(eventMutex);
    pendingEvents.clear();
}

std::vector<std::string> NativePlugin::getPlugins(){
    NativePluginBackend* backend = getBackend();
    return backend ? backend->getPlugins() : std::vector<std::string>();
}

bool NativePlugin::has(const std::string& plugin){
    NativePluginBackend* backend = getBackend();
    return backend && backend->hasPlugin(plugin);
}

PluginValue NativePlugin::callArgs(const std::string& plugin, const std::string& method, const std::vector<PluginValue>& args){
    NativePluginBackend* backend = getBackend();
    if (!backend || !backend->hasPlugin(plugin)){
        warnMissing(plugin);
        return PluginValue();
    }

    return backend->call(plugin, method, args);
}

void NativePlugin::systemEvent(const std::string& plugin, const std::string& event, const std::vector<PluginValue>& args){
    std::lock_guard<std::mutex> lock(eventMutex);
    pendingEvents.push_back([plugin, event, args](){ onEvent.call(plugin, event, args); });
}

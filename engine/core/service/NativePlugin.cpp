// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "NativePlugin.h"

#include "Log.h"
#include "System.h"

#include <algorithm>
#include <exception>
#include <set>

using namespace doriax;

namespace {
    NativePluginBackend* getBackend(){
        return System::instance().getNativePluginBackend();
    }

    std::string describe(const std::vector<PluginValue>& values){
        if (values.empty())
            return "no arguments";

        std::string text = "(";
        for (size_t i = 0; i < values.size(); i++){
            if (i > 0) text += ", ";
            switch (values[i].getType()){
                case PluginValueType::BOOLEAN: text += "boolean"; break;
                case PluginValueType::INTEGER: text += "integer"; break;
                case PluginValueType::NUMBER: text += "number"; break;
                case PluginValueType::STRING: text += "string"; break;
                default: text += "nil"; break;
            }
        }
        return text + ")";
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

const std::string& Plugin::getName() const{
    return name;
}

void Plugin::emitValues(const std::string& event, std::vector<PluginValue> values){
    NativePlugin::systemEvent(name, event, values);
}

bool Plugin::call(const std::string& method, const std::vector<PluginValue>& args, PluginValue& result){
    auto it = methods.find(method);
    if (it == methods.end())
        return false;

    // the closest fit, the first added on a tie
    const Method* best = nullptr;
    int bestFit = -1;
    for (const Method& candidate : it->second){
        if (candidate.arity >= 0 && candidate.arity != static_cast<int>(args.size()))
            continue;
        const int fit = candidate.fit(args);
        if (fit > bestFit){
            best = &candidate;
            bestFit = fit;
        }
    }
    if (!best)
        return false;

    result = best->invoke(args);
    return true;
}

std::mutex NativePlugin::eventMutex;
std::vector<std::function<void()>> NativePlugin::pendingEvents;

std::map<std::string, std::unique_ptr<Plugin>> NativePlugin::plugins;
std::set<std::string> NativePlugin::warnedPlugins;
FunctionSubscribe<void()> NativePlugin::updates;

FunctionSubscribe<void(std::string, std::string, std::vector<PluginValue>)> NativePlugin::onEvent;

void NativePlugin::updatePlugins(){
    updates.call();
}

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
    // their onDestroy can still send events
    clearPlugins();
    warnedPlugins.clear();

    std::lock_guard<std::mutex> lock(eventMutex);
    pendingEvents.clear();
}

void NativePlugin::pausePlugins(){
    // by name, as a plugin may add or remove others
    std::vector<std::string> names;
    for (const auto& entry : plugins){
        names.push_back(entry.first);
    }
    for (const std::string& name : names){
        if (Plugin* plugin = getPlugin(name)) callGuarded(name + ".onPause", [&](){ plugin->onPause(); });
    }
    if (NativePluginBackend* backend = getBackend()){
        backend->onPause();
    }
}

void NativePlugin::resumePlugins(){
    std::vector<std::string> names;
    for (const auto& entry : plugins){
        names.push_back(entry.first);
    }
    for (const std::string& name : names){
        if (Plugin* plugin = getPlugin(name)) callGuarded(name + ".onResume", [&](){ plugin->onResume(); });
    }
    if (NativePluginBackend* backend = getBackend()){
        backend->onResume();
    }
}

std::vector<std::string> NativePlugin::getPlugins(){
    std::vector<std::string> names;
    if (NativePluginBackend* backend = getBackend()){
        names = backend->getPlugins();
    }
    for (const auto& entry : plugins){
        names.push_back(entry.first);
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

bool NativePlugin::has(const std::string& plugin){
    NativePluginBackend* backend = getBackend();
    return (backend && backend->hasPlugin(plugin)) || plugins.count(plugin) > 0;
}

PluginValue NativePlugin::callArgs(const std::string& plugin, const std::string& method, const std::vector<PluginValue>& args){
    NativePluginBackend* backend = getBackend();
    if (backend && backend->hasPlugin(plugin)){
        return backend->call(plugin, method, args);
    }

    auto it = plugins.find(plugin);
    if (it == plugins.end()){
        // once per plugin: scripts may call every frame
        if (warnedPlugins.insert(plugin).second){
            Log::warn("Plugin \"%s\" is not in this build. Check NativePlugin::has before calling it.", plugin.c_str());
        }
        return PluginValue();
    }

    PluginValue result;
    try{
        if (!it->second->call(method, args, result)){
            Log::error("Plugin %s has no method %s taking %s", plugin.c_str(), method.c_str(), describe(args).c_str());
        }
    }catch (const std::exception& e){
        Log::error("Plugin %s.%s failed: %s", plugin.c_str(), method.c_str(), e.what());
        result = PluginValue();
    }catch (...){
        Log::error("Plugin %s.%s failed", plugin.c_str(), method.c_str());
        result = PluginValue();
    }
    return result;
}

bool NativePlugin::hasPlatformPlugin(const std::string& name){
    NativePluginBackend* backend = getBackend();
    return backend && backend->hasPlugin(name);
}

void NativePlugin::addPlugin(const std::string& name, std::unique_ptr<Plugin> plugin){
    if (!plugin)
        return;

    // a platform part answers by this name, and starts alone
    if (hasPlatformPlugin(name))
        return;

    removePlugin(name);
    plugin->name = name;
    Plugin* added = plugin.get();
    plugins[name] = std::move(plugin);
    updates.add<Plugin, &Plugin::onUpdate>(name + ".onUpdate", added);
    // one that fails is not left half made, unless it was replaced there
    if (!callGuarded(name + ".onCreate", [&](){ added->onCreate(); }) && getPlugin(name) == added){
        removePlugin(name);
    }
}

bool NativePlugin::removePlugin(const std::string& name){
    auto it = plugins.find(name);
    if (it == plugins.end())
        return false;

    // the name may be the key, which goes with the entry
    updates.remove(name + ".onUpdate");
    // out of the list first, so its onDestroy finds it gone
    std::unique_ptr<Plugin> plugin = std::move(it->second);
    plugins.erase(it);
    callGuarded(plugin->name + ".onDestroy", [&](){ plugin->onDestroy(); });
    return true;
}

void NativePlugin::clearPlugins(){
    while (!plugins.empty()){
        removePlugin(plugins.rbegin()->first);
    }
}

Plugin* NativePlugin::getPlugin(const std::string& name){
    auto it = plugins.find(name);
    return (it != plugins.end()) ? it->second.get() : nullptr;
}

void NativePlugin::systemEvent(const std::string& plugin, const std::string& event, const std::vector<PluginValue>& args){
    std::lock_guard<std::mutex> lock(eventMutex);
    pendingEvents.push_back([plugin, event, args](){ onEvent.call(plugin, event, args); });
}

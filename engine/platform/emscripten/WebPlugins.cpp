// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

// DoriaxWeb's backend over the objects of web-plugins.js

#include "DoriaxWeb.h"

#include "service/NativePlugin.h"
#include "Log.h"
#include "json.hpp"

#include <cstdlib>
#include <emscripten.h>
#include <emscripten/em_js.h>

using namespace doriax;
using json = nlohmann::json;

EM_JS_DEPS(doriax_web_plugins, "$UTF8ToString,$stringToUTF8,$lengthBytesUTF8,$ccall,malloc,free");

// Results are JSON text, allocated for the caller to free
EM_JS(char*, doriax_web_plugins_names, (), {
    var names = (typeof DoriaxPlugin !== 'undefined') ? Object.keys(DoriaxPlugin.plugins).sort() : [];
    var text = JSON.stringify(names);
    var size = lengthBytesUTF8(text) + 1;
    var buffer = _malloc(size);
    stringToUTF8(text, buffer, size);
    return buffer;
});

EM_JS(int, doriax_web_plugins_has, (const char* plugin), {
    return (typeof DoriaxPlugin !== 'undefined'
        && Object.prototype.hasOwnProperty.call(DoriaxPlugin.plugins, UTF8ToString(plugin))) ? 1 : 0;
});

EM_JS(void, doriax_web_plugins_pause, (int paused), {
    if (typeof DoriaxPlugin !== 'undefined') DoriaxPlugin.setPaused(paused !== 0);
});

// The base class's own methods stay out of reach
EM_JS(char*, doriax_web_plugins_call, (const char* plugin, const char* method, const char* args), {
    var name = UTF8ToString(plugin);
    var methodName = UTF8ToString(method);
    var output;
    try {
        var instance = (typeof DoriaxPlugin !== 'undefined') ? DoriaxPlugin.plugins[name] : undefined;
        var fn = instance ? instance[methodName] : undefined;
        if (typeof fn !== 'function' || methodName in DoriaxPlugin.prototype) {
            output = { missing: true };
        } else {
            var value = fn.apply(instance, JSON.parse(UTF8ToString(args)));
            if (value && typeof value.then === 'function') {
                console.warn('Plugin ' + name + '.' + methodName + ' returned a promise, which the game can\'t wait for: emit the result instead');
                value = null;
            }
            output = { value: DoriaxPlugin.plain(value) };
        }
    } catch (e) {
        console.error('Plugin ' + name + '.' + methodName + ' failed:', e);
        output = { failed: true };
    }
    var text = JSON.stringify(output);
    var size = lengthBytesUTF8(text) + 1;
    var buffer = _malloc(size);
    stringToUTF8(text, buffer, size);
    return buffer;
});

namespace {

    json toJson(const PluginValue& value){
        switch (value.getType()){
            case PluginValueType::BOOLEAN: return value.asBool();
            case PluginValueType::INTEGER: return value.asInteger();
            case PluginValueType::NUMBER: return value.asNumber();
            case PluginValueType::STRING: return value.asString();
            default: return nullptr;
        }
    }

    // JavaScript numbers that are whole come back as integers
    PluginValue fromJson(const json& value){
        if (value.is_boolean()) return PluginValue(value.get<bool>());
        if (value.is_number_integer()) return PluginValue(value.get<long long>());
        if (value.is_number()) return PluginValue(value.get<double>());
        if (value.is_string()) return PluginValue(value.get<std::string>());
        if (value.is_null()) return PluginValue();
        return PluginValue(value.dump());
    }

    // Takes the text the scripts allocated
    json takeJson(char* text){
        json value = json::parse(text ? text : "null", nullptr, false);
        free(text);
        return value;
    }

    class WebPlugins: public NativePluginBackend{
    public:
        virtual std::vector<std::string> getPlugins() override {
            std::vector<std::string> names;
            const json list = takeJson(doriax_web_plugins_names());
            if (list.is_array()){
                for (const json& name : list){
                    if (name.is_string()) names.push_back(name.get<std::string>());
                }
            }
            return names;
        }

        virtual bool hasPlugin(const std::string& plugin) override {
            return doriax_web_plugins_has(plugin.c_str()) != 0;
        }

        virtual PluginValue call(const std::string& plugin, const std::string& method, const std::vector<PluginValue>& args) override {
            json values = json::array();
            for (const PluginValue& arg : args){
                values.push_back(toJson(arg));
            }
            const std::string argsText = values.dump(-1, ' ', false, json::error_handler_t::replace);

            const json output = takeJson(doriax_web_plugins_call(plugin.c_str(), method.c_str(), argsText.c_str()));
            if (!output.is_object()){
                return PluginValue();
            }
            if (output.contains("missing")){
                Log::error("Plugin %s has no method %s", plugin.c_str(), method.c_str());
                return PluginValue();
            }
            auto value = output.find("value");
            return (value != output.end()) ? fromJson(*value) : PluginValue();
        }

        // every pause of the game: hidden page, ads, the portal
        virtual void onPause() override {
            doriax_web_plugins_pause(1);
        }

        virtual void onResume() override {
            doriax_web_plugins_pause(0);
        }
    };

}

extern "C" {
    // plugin, event and the JSON array of values, allocated by the scripts
    EMSCRIPTEN_KEEPALIVE
    void doriax_plugin_event(char* plugin, char* event, char* values) {
        std::vector<PluginValue> list;
        const json array = json::parse(values ? values : "[]", nullptr, false);
        if (array.is_array()){
            for (const json& value : array){
                list.push_back(fromJson(value));
            }
        }
        NativePlugin::systemEvent(plugin ? plugin : "", event ? event : "", list);
        free(plugin);
        free(event);
        free(values);
    }
}

NativePluginBackend* DoriaxWeb::getNativePluginBackend(){
    static WebPlugins plugins;
    return &plugins;
}

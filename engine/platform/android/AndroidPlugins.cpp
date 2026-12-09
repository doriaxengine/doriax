// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

// DoriaxAndroid's plugin backend over PluginManager, and the native of Plugin.emit

#include "AndroidPlugins.h"

#include "DoriaxAndroid.h"
#include "NativeEngine.h"
#include "JniUtils.h"
#include "service/NativePlugin.h"
#include "Log.h"

#include <algorithm>
#include <android/log.h>
#include <mutex>
#include <thread>

using namespace doriax;

namespace {

    using namespace jni;

    // The boxes plugin values cross as. Global references, kept for the process.
    struct JavaTypes{
        jclass objectClass = nullptr;
        jclass booleanClass = nullptr;
        jclass numberClass = nullptr;
        jclass floatClass = nullptr;
        jclass doubleClass = nullptr;
        jclass longClass = nullptr;
        jclass stringClass = nullptr;

        jmethodID booleanValueOf = nullptr;
        jmethodID longValueOf = nullptr;
        jmethodID doubleValueOf = nullptr;
        jmethodID booleanValue = nullptr;
        jmethodID longValue = nullptr;
        jmethodID doubleValue = nullptr;

        bool ok = false;
    };

    jclass findGlobalClass(JNIEnv* env, const char* name){
        jclass local = env->FindClass(name);
        if (clearException(env) || !local)
            return nullptr;

        jclass global = static_cast<jclass>(env->NewGlobalRef(local));
        env->DeleteLocalRef(local);
        return global;
    }

    // Plugins emit from any thread
    const JavaTypes& javaTypes(JNIEnv* env){
        static JavaTypes types;
        static std::once_flag once;

        std::call_once(once, [env](){
            types.objectClass = findGlobalClass(env, "java/lang/Object");
            types.booleanClass = findGlobalClass(env, "java/lang/Boolean");
            types.numberClass = findGlobalClass(env, "java/lang/Number");
            types.floatClass = findGlobalClass(env, "java/lang/Float");
            types.doubleClass = findGlobalClass(env, "java/lang/Double");
            types.longClass = findGlobalClass(env, "java/lang/Long");
            types.stringClass = findGlobalClass(env, "java/lang/String");
            if (!types.objectClass || !types.booleanClass || !types.numberClass || !types.floatClass
                    || !types.doubleClass || !types.longClass || !types.stringClass)
                return;

            types.booleanValueOf = env->GetStaticMethodID(types.booleanClass, "valueOf", "(Z)Ljava/lang/Boolean;");
            types.longValueOf = env->GetStaticMethodID(types.longClass, "valueOf", "(J)Ljava/lang/Long;");
            types.doubleValueOf = env->GetStaticMethodID(types.doubleClass, "valueOf", "(D)Ljava/lang/Double;");
            types.booleanValue = env->GetMethodID(types.booleanClass, "booleanValue", "()Z");
            types.longValue = env->GetMethodID(types.numberClass, "longValue", "()J");
            types.doubleValue = env->GetMethodID(types.numberClass, "doubleValue", "()D");
            types.ok = !clearException(env);
        });

        return types;
    }

    // A local reference, null for nil
    jobject toJavaObject(JNIEnv* env, const JavaTypes& types, const PluginValue& value){
        switch (value.getType()){
            case PluginValueType::BOOLEAN:
                return env->CallStaticObjectMethod(types.booleanClass, types.booleanValueOf, static_cast<jboolean>(value.asBool()));
            case PluginValueType::INTEGER:
                return env->CallStaticObjectMethod(types.longClass, types.longValueOf, static_cast<jlong>(value.asInteger()));
            case PluginValueType::NUMBER:
                return env->CallStaticObjectMethod(types.doubleClass, types.doubleValueOf, static_cast<jdouble>(value.asNumber()));
            case PluginValueType::STRING:
                return toJavaString(env, value.asString());
            default:
                return nullptr;
        }
    }

    // Java sends only booleans, numbers and strings
    PluginValue toPluginValue(JNIEnv* env, const JavaTypes& types, jobject object){
        if (!object)
            return PluginValue();

        if (env->IsInstanceOf(object, types.booleanClass))
            return PluginValue(env->CallBooleanMethod(object, types.booleanValue) == JNI_TRUE);

        if (env->IsInstanceOf(object, types.stringClass))
            return PluginValue(toString(env, static_cast<jstring>(object)));

        if (env->IsInstanceOf(object, types.numberClass)){
            if (env->IsInstanceOf(object, types.floatClass) || env->IsInstanceOf(object, types.doubleClass))
                return PluginValue(static_cast<double>(env->CallDoubleMethod(object, types.doubleValue)));
            return PluginValue(static_cast<long long>(env->CallLongMethod(object, types.longValue)));
        }

        return PluginValue();
    }

    // The plugins of the export through PluginManager (java)
    class AndroidPlugins: public NativePluginBackend{
    public:
        jobject manager = nullptr; // global reference
        jmethodID callMethod = nullptr;
        std::vector<std::string> names;
        // where scripts run; Java threads have a JNI env too
        std::thread::id engineThread;

        virtual std::vector<std::string> getPlugins() override;
        virtual bool hasPlugin(const std::string& plugin) override;
        virtual PluginValue call(const std::string& plugin, const std::string& method, const std::vector<PluginValue>& args) override;
    };

    AndroidPlugins plugins;
}

void setupPluginsJNI(JNIEnv* env, jobject activity, jclass activityClass){
    plugins.engineThread = std::this_thread::get_id();
    jmethodID getter = env->GetMethodID(activityClass, "getPluginManager", "()Lorg/doriaxengine/doriax/PluginManager;");
    if (clearException(env) || !getter)
        return;

    jobject manager = env->CallObjectMethod(activity, getter);
    if (clearException(env) || !manager)
        return;

    jclass cls = env->GetObjectClass(manager);
    jmethodID getNames = env->GetMethodID(cls, "getNames", "()[Ljava/lang/String;");
    jmethodID call = clearException(env) ? nullptr
        : env->GetMethodID(cls, "call", "(Ljava/lang/String;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/Object;");
    jobjectArray javaNames = (clearException(env) || !getNames || !call) ? nullptr
        : static_cast<jobjectArray>(env->CallObjectMethod(manager, getNames));

    if (!clearException(env) && javaNames && javaTypes(env).ok){
        plugins.names.clear();
        const jsize count = env->GetArrayLength(javaNames);
        for (jsize i = 0; i < count; i++){
            jstring name = static_cast<jstring>(env->GetObjectArrayElement(javaNames, i));
            plugins.names.push_back(toString(env, name));
            env->DeleteLocalRef(name);
        }
        plugins.callMethod = call;
        plugins.manager = env->NewGlobalRef(manager);
    }else{
        // before Engine::systemInit, where Log can't run yet
        __android_log_print(ANDROID_LOG_ERROR, "Doriax", "The Java plugin manager does not match the engine, plugins are disabled");
    }

    if (javaNames) env->DeleteLocalRef(javaNames);
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(manager);
}

void releasePluginsJNI(JNIEnv* env){
    // the plugins hold the activity
    if (plugins.manager){
        env->DeleteGlobalRef(plugins.manager);
        plugins.manager = nullptr;
    }
    plugins.names.clear();
}

NativePluginBackend* DoriaxAndroid::getNativePluginBackend(){
    return plugins.manager ? &plugins : nullptr;
}

std::vector<std::string> AndroidPlugins::getPlugins(){
    return names;
}

bool AndroidPlugins::hasPlugin(const std::string& plugin){
    return std::find(names.begin(), names.end(), plugin) != names.end();
}

PluginValue AndroidPlugins::call(const std::string& plugin, const std::string& method, const std::vector<PluginValue>& args){
    JNIEnv* env = nullptr;
    JavaVM* vm = NativeEngine::getInstance()->getActivity()->vm;
    if (std::this_thread::get_id() != engineThread || vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env){
        Log::error("Plugin %s.%s was called outside the engine thread", plugin.c_str(), method.c_str());
        return PluginValue();
    }

    // This thread never returns to Java, which is what frees local references
    const jint argCount = static_cast<jint>(args.size());
    if (env->PushLocalFrame(argCount + 8) != JNI_OK){
        clearException(env);
        return PluginValue();
    }

    const JavaTypes& types = javaTypes(env);
    PluginValue result;

    jstring javaPlugin = toJavaString(env, plugin);
    jstring javaMethod = toJavaString(env, method);
    jobjectArray javaArgs = env->NewObjectArray(argCount, types.objectClass, nullptr);
    if (javaPlugin && javaMethod && javaArgs){
        for (jint i = 0; i < argCount; i++){
            env->SetObjectArrayElement(javaArgs, i, toJavaObject(env, types, args[i]));
        }
        // PluginManager catches and logs what the method throws
        jobject javaResult = env->CallObjectMethod(manager, callMethod, javaPlugin, javaMethod, javaArgs);
        if (!clearException(env)){
            result = toPluginValue(env, types, javaResult);
        }
    }
    clearException(env);

    env->PopLocalFrame(nullptr);

    return result;
}

extern "C" JNIEXPORT void JNICALL
Java_org_doriaxengine_doriax_Plugin_nativeEmit(JNIEnv* env, jclass cls, jstring plugin, jstring event, jobjectArray args){
    const JavaTypes& types = javaTypes(env);
    if (!types.ok)
        return;

    std::vector<PluginValue> values;
    const jsize count = args ? env->GetArrayLength(args) : 0;
    for (jsize i = 0; i < count; i++){
        jobject object = env->GetObjectArrayElement(args, i);
        values.push_back(toPluginValue(env, types, object));
        if (object) env->DeleteLocalRef(object);
    }

    NativePlugin::systemEvent(toString(env, plugin), toString(env, event), values);
}

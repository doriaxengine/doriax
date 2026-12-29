// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "DoriaxAndroid.h"

#include <errno.h>
#include <android/log.h>
#include <stdarg.h>
#include <android/asset_manager.h>
#include "NativeEngine.h"
#include "JniUtils.h"

int android_read(void* cookie, char* buf, int size) {
    return AAsset_read((AAsset*)cookie, buf, size);
}

static int android_write(void* cookie, const char* buf, int size) {
    return EACCES; // can't provide write access to the apk
}

static fpos_t android_seek(void* cookie, fpos_t offset, int whence) {
    return AAsset_seek((AAsset*)cookie, offset, whence);
}

static int android_close(void* cookie) {
    AAsset_close((AAsset*)cookie);
    return 0;
}

DoriaxAndroid::DoriaxAndroid(){
    logtag = "Doriax";
}

int DoriaxAndroid::getScreenWidth(){
    return NativeEngine::getInstance()->getSurfWidth();
}

int DoriaxAndroid::getScreenHeight(){
    return NativeEngine::getInstance()->getSurfHeight();
}

doriax::Vector4 DoriaxAndroid::getSafeInsets(){
    const ARect insets = NativeEngine::getInstance()->getSafeInsets();
    return doriax::Vector4(insets.left, insets.top, insets.right, insets.bottom);
}

bool DoriaxAndroid::isTouchDevice(){
    return true;
}

std::string DoriaxAndroid::getSystemLanguage(){
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    // per-app language too, where the player set one
    std::string tag;
    jclass localeClass = env->FindClass("java/util/Locale");
    if (!jni::clearException(env) && localeClass){
        jmethodID getDefault = env->GetStaticMethodID(localeClass, "getDefault", "()Ljava/util/Locale;");
        jmethodID getTag = env->GetMethodID(localeClass, "toLanguageTag", "()Ljava/lang/String;");

        if (!jni::clearException(env) && getDefault && getTag){
            jobject locale = env->CallStaticObjectMethod(localeClass, getDefault);
            if (!jni::clearException(env) && locale){
                jstring name = (jstring)env->CallObjectMethod(locale, getTag);
                if (!jni::clearException(env) && name){
                    tag = toLanguageTag(jni::toString(env, name));
                    env->DeleteLocalRef(name);
                }
                env->DeleteLocalRef(locale);
            }
        }
        env->DeleteLocalRef(localeClass);
    }

    return tag.empty() ? "en" : tag;
}

void DoriaxAndroid::showVirtualKeyboard(std::wstring text){
    NativeEngine::getInstance()->showSoftInput(text);
}

void DoriaxAndroid::hideVirtualKeyboard(){
    NativeEngine::getInstance()->hideSoftInput();
}

void DoriaxAndroid::setClipboardText(const std::string& text){
    NativeEngine::getInstance()->setClipboardText(text);
}

std::string DoriaxAndroid::getClipboardText(){
    return NativeEngine::getInstance()->getClipboardText();
}

void DoriaxAndroid::quit(){
    GameActivity_finish(NativeEngine::getInstance()->getActivity());
}

std::string DoriaxAndroid::getUserDataPath() {
    return NativeEngine::getInstance()->getInternalDataPath();
}

FILE* DoriaxAndroid::platformFopen(const char* fname, const char* mode) {
    std::string path = fname;

    //Return regular fopen if writable path is in path
    if (!NativeEngine::getInstance() || path.find(getUserDataPath()) != std::string::npos) {
        return fopen(path.c_str(), mode);
    }

    if (path[0] == '/'){
        path = path.substr(1, path.length());
    }

    if(mode[0] == 'w') return NULL;
    AAsset* asset = AAssetManager_open(NativeEngine::getInstance()->getAssetManager(), path.c_str(), 0);
    if(!asset) return NULL;
    return funopen(asset, android_read, android_write, android_seek, android_close);
}

void DoriaxAndroid::platformLog(const int type, const char *fmt, va_list args){
    int priority = ANDROID_LOG_VERBOSE;

    if (type == D_LOG_VERBOSE){
        priority = ANDROID_LOG_VERBOSE;
    }else if (type == D_LOG_DEBUG){
        priority = ANDROID_LOG_DEBUG;
    }else if (type == D_LOG_WARN){
        priority = ANDROID_LOG_WARN;
    }else if (type == D_LOG_ERROR){
        priority = ANDROID_LOG_ERROR;
    }

    __android_log_vprint(priority, logtag, fmt, args);
}

bool DoriaxAndroid::getBoolForKey(const char *key, bool defaultValue){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    bool value = env->CallBooleanMethod(jniData.userSettingsObjRef, jniData.getBoolForKeyRef, strKey, defaultValue);
    env->DeleteLocalRef(strKey);
    return value;
}

int DoriaxAndroid::getIntegerForKey(const char *key, int defaultValue){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    int value = env->CallIntMethod(jniData.userSettingsObjRef, jniData.getIntegerForKeyRef, strKey, defaultValue);
    env->DeleteLocalRef(strKey);
    return value;
}

long DoriaxAndroid::getLongForKey(const char *key, long defaultValue){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    long value = env->CallLongMethod(jniData.userSettingsObjRef, jniData.getLongForKeyRef, strKey, defaultValue);
    env->DeleteLocalRef(strKey);
    return value;
}

float DoriaxAndroid::getFloatForKey(const char *key, float defaultValue){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    float value = env->CallFloatMethod(jniData.userSettingsObjRef, jniData.getFloatForKeyRef, strKey, defaultValue);
    env->DeleteLocalRef(strKey);
    return value;
}

double DoriaxAndroid::getDoubleForKey(const char *key, double defaultValue){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    double value = env->CallDoubleMethod(jniData.userSettingsObjRef, jniData.getDoubleForKeyRef, strKey, defaultValue);
    env->DeleteLocalRef(strKey);
    return value;
}

std::string DoriaxAndroid::getStringForKey(const char *key, const std::string& defaultValue){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    jstring strDefaultValue = env->NewStringUTF(defaultValue.c_str());
    jstring rv = (jstring)env->CallObjectMethod(jniData.userSettingsObjRef, jniData.getStringForKeyRef, strKey, strDefaultValue);
    const char* chars = env->GetStringUTFChars(rv, nullptr);
    std::string value = chars;
    env->ReleaseStringUTFChars(rv, chars);
    env->DeleteLocalRef(strKey);
    env->DeleteLocalRef(strDefaultValue);
    env->DeleteLocalRef(rv);
    return value;
}

void DoriaxAndroid::setBoolForKey(const char *key, bool value){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    env->CallVoidMethod(jniData.userSettingsObjRef, jniData.setBoolForKeyRef, strKey, value);
    env->DeleteLocalRef(strKey);
}

void DoriaxAndroid::setIntegerForKey(const char *key, int value){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    env->CallVoidMethod(jniData.userSettingsObjRef, jniData.setIntegerForKeyRef, strKey, value);
    env->DeleteLocalRef(strKey);
}

void DoriaxAndroid::setLongForKey(const char *key, long value){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    env->CallVoidMethod(jniData.userSettingsObjRef, jniData.setLongForKeyRef, strKey, value);
    env->DeleteLocalRef(strKey);
}

void DoriaxAndroid::setFloatForKey(const char *key, float value){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    env->CallVoidMethod(jniData.userSettingsObjRef, jniData.setFloatForKeyRef, strKey, value);
    env->DeleteLocalRef(strKey);
}

void DoriaxAndroid::setDoubleForKey(const char *key, double value){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    env->CallVoidMethod(jniData.userSettingsObjRef, jniData.setDoubleForKeyRef, strKey, value);
    env->DeleteLocalRef(strKey);
}

void DoriaxAndroid::setStringForKey(const char* key, const std::string& value){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    jstring strValue = env->NewStringUTF(value.c_str());
    env->CallVoidMethod(jniData.userSettingsObjRef, jniData.setStringForKeyRef, strKey, strValue);
    env->DeleteLocalRef(strKey);
    env->DeleteLocalRef(strValue);
}

void DoriaxAndroid::removeKey(const char* key){
    JniData& jniData = NativeEngine::getInstance()->getJniData();
    JNIEnv* env = NativeEngine::getInstance()->getJniEnv();

    jstring strKey = env->NewStringUTF(key);
    env->CallVoidMethod(jniData.userSettingsObjRef, jniData.removeKeyRef, strKey);
    env->DeleteLocalRef(strKey);
}
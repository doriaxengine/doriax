// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef JniUtils_H_
#define JniUtils_H_

#include <jni.h>
#include <cstdint>
#include <string>
#include <vector>
#include "util/StringUtils.h"

// What the Java wrappers of AndroidServices.cpp and AndroidPlugins.cpp share
namespace jni {

    // A pending Java exception would abort the next JNI call
    inline bool clearException(JNIEnv* env){
        if (env->ExceptionCheck()){
            env->ExceptionDescribe();
            env->ExceptionClear();
            return true;
        }
        return false;
    }

    // Java strings are UTF-16; GetStringUTFChars gives modified UTF-8, which breaks emoji
    inline std::string toString(JNIEnv* env, jstring text){
        if (!text)
            return "";

        const jsize length = env->GetStringLength(text);
        const jchar* chars = env->GetStringChars(text, nullptr);
        if (!chars)
            return "";

        std::string utf8;
        for (jsize i = 0; i < length; i++){
            uint32_t code = chars[i];
            if (code >= 0xD800 && code <= 0xDBFF && i + 1 < length && chars[i + 1] >= 0xDC00 && chars[i + 1] <= 0xDFFF){
                code = 0x10000 + ((code - 0xD800) << 10) + (chars[++i] - 0xDC00);
            }
            utf8 += doriax::StringUtils::toUTF8(code);
        }
        env->ReleaseStringChars(text, chars);

        return utf8;
    }

    // NewStringUTF takes modified UTF-8 and rejects 4-byte sequences, so build UTF-16
    inline jstring toJavaString(JNIEnv* env, const std::string& text){
        bool hadInvalid;
        std::u16string utf16;
        for (uint32_t code : doriax::StringUtils::decodeUtf8ToCodepoints(text, hadInvalid)){
            if (code >= 0x10000){
                code -= 0x10000;
                utf16 += static_cast<char16_t>(0xD800 + (code >> 10));
                utf16 += static_cast<char16_t>(0xDC00 + (code & 0x3FF));
            }else{
                utf16 += static_cast<char16_t>(code);
            }
        }
        return env->NewString(reinterpret_cast<const jchar*>(utf16.data()), static_cast<jsize>(utf16.size()));
    }

    class JavaString{
    public:
        JavaString(JNIEnv* env, const std::string& text): env(env), value(toJavaString(env, text)) {}
        ~JavaString(){ if (value) env->DeleteLocalRef(value); }
        JavaString(const JavaString&) = delete;
        JavaString& operator=(const JavaString&) = delete;

        jstring get() const { return value; }

    private:
        JNIEnv* env;
        jstring value;
    };

    class JavaStringArray{
    public:
        JavaStringArray(JNIEnv* env, const std::vector<std::string>& values): env(env) {
            jclass stringClass = env->FindClass("java/lang/String");
            value = env->NewObjectArray(static_cast<jsize>(values.size()), stringClass, nullptr);
            for (size_t i = 0; value && i < values.size(); i++){
                jstring item = toJavaString(env, values[i]);
                env->SetObjectArrayElement(value, static_cast<jsize>(i), item);
                env->DeleteLocalRef(item);
            }
            env->DeleteLocalRef(stringClass);
        }
        ~JavaStringArray(){ if (value) env->DeleteLocalRef(value); }
        JavaStringArray(const JavaStringArray&) = delete;
        JavaStringArray& operator=(const JavaStringArray&) = delete;

        jobjectArray get() const { return value; }

    private:
        JNIEnv* env;
        jobjectArray value = nullptr;
    };

}

#endif /* JniUtils_H_ */

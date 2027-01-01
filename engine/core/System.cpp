// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "System.h"
#include "util/XMLUtils.h"
#include "util/Base64.h"
#include "util/StringUtils.h"
#include "Log.h"
#include <stdlib.h>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
    #define NOMINMAX
    #endif
    #include <windows.h>
#elif defined(__APPLE__)
    #include <CoreFoundation/CoreFoundation.h>
#endif

using namespace doriax;

System* System::systemInstance = nullptr;

#define USERSETTINGS_ROOT "userSettings"
#define USERSETTINGS_XML_FILE "data://UserSettings.xml"

System& System::instance(){
    if (!systemInstance) {
        // Log class uses instance(); stderr is unbuffered, so abort() keeps the message
        fprintf(stderr, "System instance not set. Engine must call System::setSystemInstance() during initialization.\n");
        abort();
    }

    return *systemInstance;
}

void System::setSystemInstance(System* system){
    systemInstance = system;
}

sg_environment System::getSokolEnvironment(){
    sg_environment env = {};

    env.defaults.sample_count = getSampleCount();
    env.defaults.color_format = SG_PIXELFORMAT_RGBA8;
    env.defaults.depth_format = SG_PIXELFORMAT_DEPTH_STENCIL;

    return env;
}

sg_swapchain System::getSokolSwapchain(){
    sg_swapchain swapchain = { 0 };

    swapchain.width = getScreenWidth();
    swapchain.height = getScreenHeight();
    swapchain.sample_count = getSampleCount();
    swapchain.color_format = SG_PIXELFORMAT_RGBA8;
    swapchain.depth_format = SG_PIXELFORMAT_DEPTH_STENCIL;

    // we just assume here that the GL framebuffer is always 0
    swapchain.gl.framebuffer = 0;

    return swapchain;
}

void System::setMouseCursor(CursorType type){

}

void System::setMouseMode(MouseMode mode){

}

void System::setMousePosition(float x, float y){

}

Vector4 System::getSafeInsets(){
    return Vector4(0, 0, 0, 0);
}

int System::getSampleCount(){
    return 1;
}

bool System::isTouchDevice(){
    return false;
}

// ASCII only, <cctype> follows the process locale
static bool isAsciiLetter(char c){
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool isAsciiDigit(char c){
    return c >= '0' && c <= '9';
}

static char toAsciiLower(char c){
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static char toAsciiUpper(char c){
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

std::string System::toLanguageTag(const std::string& locale){
    // no codeset or modifier, as in "pt_BR.UTF-8@euro"
    const std::string name = locale.substr(0, locale.find_first_of(".@"));

    std::string tag;
    size_t start = 0;
    while (start <= name.size()){
        size_t end = name.find_first_of("-_", start);
        if (end == std::string::npos)
            end = name.size();

        std::string subtag = name.substr(start, end - start);
        if (subtag.empty() || subtag.size() > 8)
            return "";

        bool letters = true;
        for (char& c : subtag){
            if (isAsciiLetter(c))
                c = toAsciiLower(c);
            else if (isAsciiDigit(c))
                letters = false;
            else
                return "";
        }

        if (tag.empty()){
            // Android gives "und-US" for a region with no language
            if (subtag.size() < 2 || !letters || subtag == "und")
                return "";
        }else{
            // extensions ("-u-ca-gregory") are not the language
            if (subtag.size() == 1)
                break;

            if (letters && subtag.size() == 4){
                subtag[0] = toAsciiUpper(subtag[0]); // script, "Hans"
            }else if (letters && subtag.size() == 2){
                for (char& c : subtag)
                    c = toAsciiUpper(c); // region, "BR"
            }
            tag += "-";
        }

        tag += subtag;
        start = end + 1;
    }

    if (tag == "posix")
        return "";

    return tag;
}

std::string System::getSystemLanguage(){
#if defined(_WIN32)
    // interface language, not the regional format
    ULONG count = 0;
    ULONG size = 0;
    if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, nullptr, &size) && size > 0){
        std::vector<wchar_t> names(size);
        if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, names.data(), &size)){
            // first of a double null terminated list
            std::string name;
            for (const wchar_t* c = names.data(); *c; c++){
                name += (*c < 0x80) ? (char)*c : '?';
            }

            std::string tag = toLanguageTag(name);
            if (!tag.empty())
                return tag;
        }
    }
#elif defined(__APPLE__)
    // apps opened from the Finder get no LANG
    CFArrayRef languages = CFLocaleCopyPreferredLanguages();
    if (languages){
        std::string tag;
        char name[128];
        if (CFArrayGetCount(languages) > 0){
            CFStringRef first = (CFStringRef)CFArrayGetValueAtIndex(languages, 0);
            if (CFStringGetCString(first, name, sizeof(name), kCFStringEncodingUTF8))
                tag = toLanguageTag(name);
        }
        CFRelease(languages);

        if (!tag.empty())
            return tag;
    }
#else
    // gettext order, LANGUAGE first unless the locale is C
    std::string tag;
    for (const char* variable : {"LC_ALL", "LC_MESSAGES", "LANG"}){
        const char* value = getenv(variable);
        if (value && *value){
            tag = toLanguageTag(value);
            break;
        }
    }

    if (!tag.empty()){
        const char* languages = getenv("LANGUAGE");
        if (languages){
            const std::string list = languages;
            size_t start = 0;
            while (start <= list.size()){
                size_t end = list.find(':', start);
                if (end == std::string::npos)
                    end = list.size();

                std::string first = toLanguageTag(list.substr(start, end - start));
                if (!first.empty())
                    return first;

                start = end + 1;
            }
        }

        return tag;
    }
#endif

    return "en";
}

// stays in the game where the platform has no clipboard
static std::string& gameClipboard(){
    static std::string text;
    return text;
}

void System::setClipboardText(const std::string& text){
    gameClipboard() = text;
}

std::string System::getClipboardText(){
    return gameClipboard();
}

void System::showVirtualKeyboard(std::wstring text){

}

void System::showVirtualKeyboard(const std::string& text){
    bool hadInvalid = false;
    showVirtualKeyboard(StringUtils::utf8ToWString(text, hadInvalid));
}

void System::hideVirtualKeyboard(){

}

bool System::isFullscreen(){
    return false;
}

void System::requestFullscreen(){

}

void System::exitFullscreen(){

}

bool System::isWindowMaximized(){
    return false;
}

void System::maximizeWindow(){

}

void System::restoreWindow(){

}

void System::setWindowSize(int width, int height){

}

bool System::isWindowResizable(){
    return false;
}

void System::setWindowResizable(bool resizable){

}

void System::setWindowTitle(const std::string& title){

}

void System::quit(){
    Log::warn("quit() is not supported on this platform");
}

char System::getDirSeparator(){
#if defined(_WIN32)
    return '\\';
#else
    return '/';
#endif
}

std::string System::getAssetPath(){
    return "";
}

std::string System::getUserDataPath(){
    return getAssetPath();
}

std::string System::getLuaPath(){
    return getAssetPath();
}

std::string System::getShaderPath(){
    return getAssetPath() + "/" + "shaders";
}

std::string System::getImportPath(){
    return "";
}

FILE* System::platformFopen(const char* fname, const char* mode){
    return fopen(fname, mode);
}

bool System::syncFileSystem(){
    return true;
}

void System::platformLog(const int type, const char *fmt, va_list args){
    const char* priority;

    if (type == D_LOG_VERBOSE){
        priority = "VERBOSE";
    }else if (type == D_LOG_DEBUG){
        priority = "DEBUG";
    }else if (type == D_LOG_WARN){
        priority = "WARN";
    }else if (type == D_LOG_ERROR){
        priority = "ERROR";
    }

    if ((type == D_LOG_VERBOSE) || (type == D_LOG_DEBUG) || (type == D_LOG_WARN) || (type == D_LOG_ERROR))
        printf("(%s): ", priority);

    vprintf(fmt, args);
    printf("\n");
    // stdout is fully buffered in a file or pipe; flush so a crash keeps the last lines
    fflush(stdout);
}

bool System::getBoolForKey(const char *key, bool defaultValue){
    return getStringForKey(key, defaultValue ? "true" : "false") == "true";
}

int System::getIntegerForKey(const char *key, int defaultValue){
    return std::stoi(getStringForKey(key, std::to_string(defaultValue).c_str()));
}

long System::getLongForKey(const char *key, long defaultValue){
    return std::stol(getStringForKey(key, std::to_string(defaultValue).c_str()));
}

float System::getFloatForKey(const char *key, float defaultValue){
    return std::stof(getStringForKey(key, std::to_string(defaultValue).c_str()));
}

double System::getDoubleForKey(const char *key, double defaultValue){
    return std::stod(getStringForKey(key, std::to_string(defaultValue).c_str()));
}

Data System::getDataForKey(const char *key, const Data& defaultValue){
    std::string ret = System::instance().getStringForKey(key, "");

    if (ret.empty())
        return defaultValue;
    
    std::vector<unsigned char> decodedData = Base64::decode(ret);

    return Data(&decodedData[0], (unsigned int)decodedData.size(), true, true);
}

std::string System::getStringForKey(const char *key, const std::string& defaultValue){
    std::string value = XMLUtils::getValueForKey(USERSETTINGS_XML_FILE, USERSETTINGS_ROOT, key);

    if (value.empty())
        return defaultValue;

    return value;
}

void System::setBoolForKey(const char *key, bool value){
    setStringForKey(key, value ? "true" : "false");
}

void System::setIntegerForKey(const char *key, int value){
    setStringForKey(key, std::to_string(value).c_str());
}

void System::setLongForKey(const char *key, long value){
    setStringForKey(key, std::to_string(value).c_str());
}

void System::setFloatForKey(const char *key, float value){
    setStringForKey(key, std::to_string(value).c_str());
}

void System::setDoubleForKey(const char *key, double value){
    setStringForKey(key, std::to_string(value).c_str());
}

void System::setDataForKey(const char *key, Data& value){
    if (value.getMemPtr()) {
        System::instance().setStringForKey(key, Base64::encode(value.getMemPtr(), value.length()));
    }else{
        Log::error("No data to add for key: %s", key);
    }
}

void System::setStringForKey(const char* key, const std::string& value){
    XMLUtils::setValueForKey(USERSETTINGS_XML_FILE, USERSETTINGS_ROOT, key, value.c_str());
}

void System::removeKey(const char *key){
    XMLUtils::removeKey(USERSETTINGS_XML_FILE, USERSETTINGS_ROOT, key);
}

AdMobBackend* System::getAdMobBackend(){
    return nullptr;
}

InAppPurchaseBackend* System::getInAppPurchaseBackend(){
    return nullptr;
}

WebPortalBackend* System::getWebPortalBackend(){
    return nullptr;
}

NativePluginBackend* System::getNativePluginBackend(){
    return nullptr;
}

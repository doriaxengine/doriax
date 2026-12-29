// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

// ---------------------------------------
// Based on samples: https://github.com/android/games-samples
// ---------------------------------------

#include "NativeEngine.h"

#include <game-activity/native_app_glue/android_native_app_glue.h>
#include <android/log.h>
#include <android/window.h>
#include <linux/input-event-codes.h>
#include <swappy/swappyGL.h>
#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <assert.h>
#include <math.h>

#include "AndroidServices.h"
#include "AndroidPlugins.h"
#include "DoriaxAndroid.h"
#include "JniUtils.h"
#include "Engine.h"
#include "Input.h"
#include "Log.h"

#define MAX_GL_ERRORS 200

namespace {

// These logical keycodes postdate the API 33 target currently configured by
// the project. Keep their stable platform values here so builds using older
// NDK headers can still recognize them on newer Android releases.
constexpr int32_t ANDROID_KEYCODE_F13 = 326;
constexpr int32_t ANDROID_KEYCODE_F24 = 337;

constexpr int getDoriaxKey(int32_t key, int32_t scanCode) {
    if (key == AKEYCODE_SPACE)
        return D_KEY_SPACE;
    if (key == AKEYCODE_APOSTROPHE)
        return D_KEY_APOSTROPHE;
    if (key == AKEYCODE_COMMA)
        return D_KEY_COMMA;
    if (key == AKEYCODE_MINUS)
        return D_KEY_MINUS;
    if (key == AKEYCODE_PERIOD)
        return D_KEY_PERIOD;
    if (key == AKEYCODE_SLASH)
        return D_KEY_SLASH;

    if (key >= AKEYCODE_0 && key <= AKEYCODE_9)
        return key + D_KEY_0 - AKEYCODE_0;

    if (key == AKEYCODE_SEMICOLON)
        return D_KEY_SEMICOLON;
    if (key == AKEYCODE_EQUALS)
        return D_KEY_EQUAL;

    if (key >= AKEYCODE_A && key <= AKEYCODE_Z)
        return key + D_KEY_A - AKEYCODE_A;

    if (key == AKEYCODE_LEFT_BRACKET)
        return D_KEY_LEFT_BRACKET;
    if (key == AKEYCODE_BACKSLASH)
        return D_KEY_BACKSLASH;
    if (key == AKEYCODE_RIGHT_BRACKET)
        return D_KEY_RIGHT_BRACKET;
    if (key == AKEYCODE_GRAVE)
        return D_KEY_GRAVE_ACCENT;

    if (key == AKEYCODE_ESCAPE)
        return D_KEY_ESCAPE;
    if (key == AKEYCODE_ENTER || key == AKEYCODE_DPAD_CENTER)
        return D_KEY_ENTER;
    if (key == AKEYCODE_TAB)
        return D_KEY_TAB;
    if (key == AKEYCODE_DEL)
        return D_KEY_BACKSPACE;
    if (key == AKEYCODE_INSERT)
        return D_KEY_INSERT;
    if (key == AKEYCODE_FORWARD_DEL)
        return D_KEY_DELETE;
    if (key == AKEYCODE_DPAD_RIGHT)
        return D_KEY_RIGHT;
    if (key == AKEYCODE_DPAD_LEFT)
        return D_KEY_LEFT;
    if (key == AKEYCODE_DPAD_DOWN)
        return D_KEY_DOWN;
    if (key == AKEYCODE_DPAD_UP)
        return D_KEY_UP;
    if (key == AKEYCODE_PAGE_UP)
        return D_KEY_PAGE_UP;
    if (key == AKEYCODE_PAGE_DOWN)
        return D_KEY_PAGE_DOWN;
    if (key == AKEYCODE_MOVE_HOME)
        return D_KEY_HOME;
    if (key == AKEYCODE_MOVE_END)
        return D_KEY_END;
    if (key == AKEYCODE_CAPS_LOCK)
        return D_KEY_CAPS_LOCK;
    if (key == AKEYCODE_SCROLL_LOCK)
        return D_KEY_SCROLL_LOCK;
    if (key == AKEYCODE_NUM_LOCK)
        return D_KEY_NUM_LOCK;
    if (key == AKEYCODE_SYSRQ)
        return D_KEY_PRINT_SCREEN;
    if (key == AKEYCODE_BREAK)
        return D_KEY_PAUSE;

    if (key >= AKEYCODE_F1 && key <= AKEYCODE_F12)
        return key + D_KEY_F1 - AKEYCODE_F1;

    if (key >= ANDROID_KEYCODE_F13 && key <= ANDROID_KEYCODE_F24)
        return key + D_KEY_F13 - ANDROID_KEYCODE_F13;

    if (key >= AKEYCODE_NUMPAD_0 && key <= AKEYCODE_NUMPAD_9)
        return key + D_KEY_KP_0 - AKEYCODE_NUMPAD_0;
    if (key == AKEYCODE_NUMPAD_DOT)
        return D_KEY_KP_DECIMAL;
    if (key == AKEYCODE_NUMPAD_COMMA)
        return D_KEY_KP_DECIMAL;
    if (key == AKEYCODE_NUMPAD_DIVIDE)
        return D_KEY_KP_DIVIDE;
    if (key == AKEYCODE_NUMPAD_MULTIPLY)
        return D_KEY_KP_MULTIPLY;
    if (key == AKEYCODE_NUMPAD_SUBTRACT)
        return D_KEY_KP_SUBTRACT;
    if (key == AKEYCODE_NUMPAD_ADD)
        return D_KEY_KP_ADD;
    if (key == AKEYCODE_NUMPAD_ENTER)
        return D_KEY_KP_ENTER;
    if (key == AKEYCODE_NUMPAD_EQUALS)
        return D_KEY_KP_EQUAL;

    if (key == AKEYCODE_SHIFT_LEFT)
        return D_KEY_LEFT_SHIFT;
    if (key == AKEYCODE_CTRL_LEFT)
        return D_KEY_LEFT_CONTROL;
    if (key == AKEYCODE_ALT_LEFT)
        return D_KEY_LEFT_ALT;
    if (key == AKEYCODE_META_LEFT)
        return D_KEY_LEFT_SUPER;
    if (key == AKEYCODE_SHIFT_RIGHT)
        return D_KEY_RIGHT_SHIFT;
    if (key == AKEYCODE_CTRL_RIGHT)
        return D_KEY_RIGHT_CONTROL;
    if (key == AKEYCODE_ALT_RIGHT)
        return D_KEY_RIGHT_ALT;
    if (key == AKEYCODE_META_RIGHT)
        return D_KEY_RIGHT_SUPER;
    if (key == AKEYCODE_MENU)
        return D_KEY_MENU;

    // Last resort: before Android 16 there are no logical keycodes for F13..F24,
    // so physical keyboards only expose them through their Linux evdev scan codes.
    // There is no standard Android or evdev representation for the engine's F25.
    if (scanCode >= KEY_F13 && scanCode <= KEY_F24)
        return scanCode + D_KEY_F13 - KEY_F13;

    return D_KEY_UNKNOWN;
}

constexpr int getDoriaxModifiers(int32_t mods) {
    int modifiers = 0;
    if (mods & AMETA_CTRL_ON) modifiers |= D_MODIFIER_CONTROL;
    if (mods & AMETA_SHIFT_ON) modifiers |= D_MODIFIER_SHIFT;
    if (mods & AMETA_ALT_ON) modifiers |= D_MODIFIER_ALT;
    if (mods & AMETA_META_ON) modifiers |= D_MODIFIER_SUPER;
    if (mods & AMETA_CAPS_LOCK_ON) modifiers |= D_MODIFIER_CAPS_LOCK;
    if (mods & AMETA_NUM_LOCK_ON) modifiers |= D_MODIFIER_NUM_LOCK;

    return modifiers;
}

constexpr int getDoriaxGamepadButton(int32_t key) {
    if (key == AKEYCODE_BUTTON_A)
        return D_GAMEPAD_BUTTON_A;
    if (key == AKEYCODE_BUTTON_B)
        return D_GAMEPAD_BUTTON_B;
    if (key == AKEYCODE_BUTTON_X)
        return D_GAMEPAD_BUTTON_X;
    if (key == AKEYCODE_BUTTON_Y)
        return D_GAMEPAD_BUTTON_Y;
    if (key == AKEYCODE_BUTTON_L1)
        return D_GAMEPAD_BUTTON_LEFT_BUMPER;
    if (key == AKEYCODE_BUTTON_R1)
        return D_GAMEPAD_BUTTON_RIGHT_BUMPER;
    if (key == AKEYCODE_BUTTON_SELECT)
        return D_GAMEPAD_BUTTON_BACK;
    if (key == AKEYCODE_BUTTON_START)
        return D_GAMEPAD_BUTTON_START;
    if (key == AKEYCODE_BUTTON_MODE)
        return D_GAMEPAD_BUTTON_GUIDE;
    if (key == AKEYCODE_BUTTON_THUMBL)
        return D_GAMEPAD_BUTTON_LEFT_THUMB;
    if (key == AKEYCODE_BUTTON_THUMBR)
        return D_GAMEPAD_BUTTON_RIGHT_THUMB;
    if (key == AKEYCODE_DPAD_UP)
        return D_GAMEPAD_BUTTON_DPAD_UP;
    if (key == AKEYCODE_DPAD_RIGHT)
        return D_GAMEPAD_BUTTON_DPAD_RIGHT;
    if (key == AKEYCODE_DPAD_DOWN)
        return D_GAMEPAD_BUTTON_DPAD_DOWN;
    if (key == AKEYCODE_DPAD_LEFT)
        return D_GAMEPAD_BUTTON_DPAD_LEFT;

    return -1;
}

static_assert(getDoriaxKey(AKEYCODE_0, 0) == D_KEY_0, "Android digit key mapping is broken");
static_assert(getDoriaxKey(AKEYCODE_9, 0) == D_KEY_9, "Android digit key range is broken");
static_assert(getDoriaxKey(AKEYCODE_A, 0) == D_KEY_A, "Android letter key mapping is broken");
static_assert(getDoriaxKey(AKEYCODE_Z, 0) == D_KEY_Z, "Android letter key range is broken");
static_assert(getDoriaxKey(AKEYCODE_DPAD_CENTER, 0) == D_KEY_ENTER, "Android DPAD center mapping is broken");
static_assert(getDoriaxKey(AKEYCODE_F1, 0) == D_KEY_F1, "Android function key mapping is broken");
static_assert(getDoriaxKey(AKEYCODE_F12, 0) == D_KEY_F12, "Android function key range is broken");
static_assert(getDoriaxKey(ANDROID_KEYCODE_F13, 0) == D_KEY_F13, "Android F13 key mapping is broken");
static_assert(getDoriaxKey(ANDROID_KEYCODE_F24, 0) == D_KEY_F24, "Android F24 key mapping is broken");
static_assert(getDoriaxKey(AKEYCODE_UNKNOWN, KEY_F13) == D_KEY_F13, "Android F13 scan-code mapping is broken");
static_assert(getDoriaxKey(AKEYCODE_UNKNOWN, KEY_F24) == D_KEY_F24, "Android F24 scan-code mapping is broken");
static_assert(getDoriaxKey(AKEYCODE_NUMPAD_0, 0) == D_KEY_KP_0, "Android numpad mapping is broken");
static_assert(getDoriaxKey(AKEYCODE_NUMPAD_9, 0) == D_KEY_KP_9, "Android numpad key range is broken");
static_assert(getDoriaxKey(AKEYCODE_NUMPAD_COMMA, 0) == D_KEY_KP_DECIMAL, "Android localized decimal mapping is broken");
static_assert(getDoriaxKey(AKEYCODE_BACK, 0) == D_KEY_UNKNOWN, "Android Back must not masquerade as a keyboard key");
static_assert(getDoriaxKey(AKEYCODE_UNKNOWN, 0) == D_KEY_UNKNOWN, "Unknown Android keys must stay unknown");
static_assert(getDoriaxModifiers(0) == 0, "Empty Android modifiers must stay empty");
static_assert(getDoriaxModifiers(AMETA_CTRL_ON | AMETA_SHIFT_ON | AMETA_ALT_ON | AMETA_META_ON |
                                AMETA_CAPS_LOCK_ON | AMETA_NUM_LOCK_ON) ==
              (D_MODIFIER_CONTROL | D_MODIFIER_SHIFT | D_MODIFIER_ALT | D_MODIFIER_SUPER |
               D_MODIFIER_CAPS_LOCK | D_MODIFIER_NUM_LOCK),
              "Android modifier mapping is broken");
static_assert(getDoriaxGamepadButton(AKEYCODE_BUTTON_A) == D_GAMEPAD_BUTTON_A,
              "Android gamepad face-button mapping is broken");
static_assert(getDoriaxGamepadButton(AKEYCODE_BUTTON_THUMBR) == D_GAMEPAD_BUTTON_RIGHT_THUMB,
              "Android gamepad thumb-button mapping is broken");
static_assert(getDoriaxGamepadButton(AKEYCODE_DPAD_LEFT) == D_GAMEPAD_BUTTON_DPAD_LEFT,
              "Android gamepad D-pad mapping is broken");
static_assert(getDoriaxGamepadButton(AKEYCODE_UNKNOWN) == -1,
              "Unknown Android gamepad buttons must stay unknown");

// GameTextInput takes Java's modified UTF-8: characters past U+FFFF are two 3-byte surrogates
std::string toModifiedUtf8(const std::wstring& text) {
    std::string out;
    auto append = [&out](uint32_t unit) {
        if (unit != 0 && unit < 0x80) {
            out += static_cast<char>(unit);
        } else if (unit < 0x800) {
            out += static_cast<char>(0xC0 | (unit >> 6));
            out += static_cast<char>(0x80 | (unit & 0x3F));
        } else {
            out += static_cast<char>(0xE0 | (unit >> 12));
            out += static_cast<char>(0x80 | ((unit >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (unit & 0x3F));
        }
    };
    for (wchar_t c : text) {
        if (c >= 0x10000) {
            append(0xD800 + ((c - 0x10000) >> 10));
            append(0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            append(c);
        }
    }
    return out;
}

// ART returns them as standard 4-byte sequences instead, so both forms are read
std::wstring fromModifiedUtf8(const char* text, int32_t length) {
    std::wstring out;
    for (int32_t i = 0; i < length;) {
        const unsigned char c = text[i];
        wchar_t cp = c;
        if (c >= 0xF0 && i + 3 < length) {
            cp = ((c & 0x07) << 18) | ((text[i + 1] & 0x3F) << 12) | ((text[i + 2] & 0x3F) << 6) | (text[i + 3] & 0x3F);
            i += 4;
        } else if (c >= 0xE0 && i + 2 < length) {
            cp = ((c & 0x0F) << 12) | ((text[i + 1] & 0x3F) << 6) | (text[i + 2] & 0x3F);
            i += 3;
        } else if (c >= 0xC0 && i + 1 < length) {
            cp = ((c & 0x1F) << 6) | (text[i + 1] & 0x3F);
            i += 2;
        } else {
            i++;
        }
        if (cp >= 0xDC00 && cp <= 0xDFFF && !out.empty() && out.back() >= 0xD800 && out.back() <= 0xDBFF) {
            out.back() = 0x10000 + ((out.back() - 0xD800) << 10) + (cp - 0xDC00);
        } else {
            out += cp;
        }
    }
    return out;
}

} // namespace

// Unused keys go back to the system, so volume and media keys keep working.
// Back goes to MainActivity's back callback, except IME backspaces sent as Back.
static bool is_game_key(const GameActivityKeyEvent* event) {
  if (event->keyCode == AKEYCODE_BACK)
    return (event->flags & AKEY_EVENT_FLAG_SOFT_KEYBOARD) != 0;
  // Android also sends it for gamepad buttons the game doesn't take
  if (event->keyCode == AKEYCODE_DPAD_CENTER && (event->flags & AKEY_EVENT_FLAG_FALLBACK))
    return false;
  return getDoriaxKey(event->keyCode, event->scanCode) != D_KEY_UNKNOWN ||
         getDoriaxGamepadButton(event->keyCode) >= 0;
}

enum class QueuedInputType { KEY, MOTION, TEXT, BACK };

// The order of everything the UI thread gets. Keys and motions stay in the buffers of android_app
struct QueuedInput {
    QueuedInputType type;
    std::wstring oldText;
    std::wstring newText;
    int session = 0;
};

static std::mutex queuedInputMutex;
static std::deque<QueuedInput> queuedInput;

// On the UI thread, the text that the next typing changes
static std::wstring typedText;
static int typedSession = 0;

// On the game thread, the text given to the last keyboard shown
static std::wstring shownText;
static int shownSession = 0;
static bool keyboardShown = false;

static void queue_input(const QueuedInput& input) {
    std::lock_guard<std::mutex> lock(queuedInputMutex);
    queuedInput.push_back(input);
}

static bool motion_filter(const GameActivityMotionEvent* event) {
  queue_input({QueuedInputType::MOTION});
  return true;
}

static bool key_filter(const GameActivityKeyEvent* event) {
  if (!is_game_key(event))
    return false;
  queue_input({QueuedInputType::KEY});
  return true;
}

static void queue_text(void* context, const GameTextInputState* state) {
    std::wstring text = fromModifiedUtf8(state->text_UTF8, state->text_length);
    queue_input({QueuedInputType::TEXT, typedText, text, typedSession});
    typedText = text;
}

static void _handle_cmd_proxy(struct android_app *app, int32_t cmd) {
    NativeEngine *engine = (NativeEngine *) app->userData;
    engine->handleCommand(cmd);
}

static void _log_opengl_error(GLenum err) {
    switch (err) {
        case GL_NO_ERROR:
            doriax::Log::error("*** OpenGL error: GL_NO_ERROR");
            break;
        case GL_INVALID_ENUM:
            doriax::Log::error("*** OpenGL error: GL_INVALID_ENUM");
            break;
        case GL_INVALID_VALUE:
            doriax::Log::error("*** OpenGL error: GL_INVALID_VALUE");
            break;
        case GL_INVALID_OPERATION:
            doriax::Log::error("*** OpenGL error: GL_INVALID_OPERATION");
            break;
        case GL_INVALID_FRAMEBUFFER_OPERATION:
            doriax::Log::error("*** OpenGL error: GL_INVALID_FRAMEBUFFER_OPERATION");
            break;
        case GL_OUT_OF_MEMORY:
            doriax::Log::error("*** OpenGL error: GL_OUT_OF_MEMORY");
            break;
        default:
            doriax::Log::error("*** OpenGL error: error %d", err);
            break;
    }
}

static NativeEngine *_singleton = NULL;

// workaround for internal bug b/149866792
static NativeEngineSavedState appState = {false};

static bool backEscapeDown = false;
// Enter keys whose press went to a field, by device and key
static std::set<std::pair<int32_t, int32_t>> typedEnters;

extern "C" JNIEXPORT void JNICALL
Java_org_doriaxengine_doriax_MainActivity_onBackPressedNative(JNIEnv* env, jobject obj) {
    queue_input({QueuedInputType::BACK});
}

extern "C" JNIEXPORT void JNICALL
Java_org_doriaxengine_doriax_MainActivity_onTextShownNative(JNIEnv* env, jobject obj, jstring text, jint session) {
    const char* chars = env->GetStringUTFChars(text, nullptr);
    typedText = fromModifiedUtf8(chars, (int32_t)strlen(chars));
    typedSession = session;
    env->ReleaseStringUTFChars(text, chars);
}


NativeEngine::NativeEngine(struct android_app *app) {
    mApp = app;
    mHasFocus = mIsVisible = mHasWindow = false;
    mHasGLObjects = false;
    mEglDisplay = EGL_NO_DISPLAY;
    mEglSurface = EGL_NO_SURFACE;
    mEglContext = EGL_NO_CONTEXT;
    mEglConfig = 0;
    mSurfWidth = mSurfHeight = 0;
    mApiVersion = 0;
    mScreenDensity = AConfiguration_getDensity(app->config);
    mActiveAxisIds = 0;
    mJniEnv = NULL;
    memset(&mState, 0, sizeof(mState));
    mIsFirstFrame = true;

    mInternalDataPath = mApp->activity->internalDataPath;
    mExternalDataPath = mApp->activity->externalDataPath;

    queuedInput.clear();
    typedEnters.clear();
    backEscapeDown = false;

    app->motionEventFilter = motion_filter;
    app->keyEventFilter = key_filter;

    // Flags to control how the IME behaves.
    // https://developer.android.com/reference/android/text/InputType
    constexpr int InputType_dot_TYPE_CLASS_TEXT = 1;
    constexpr int InputType_dot_TYPE_TEXT_FLAG_NO_SUGGESTIONS = 524288;
    // https://developer.android.com/reference/android/view/inputmethod/EditorInfo
    constexpr int IME_ACTION_NONE = 1;
    constexpr int IME_FLAG_NO_FULLSCREEN = 33554432;
    
    GameActivity_setImeEditorInfo(app->activity, InputType_dot_TYPE_CLASS_TEXT, IME_ACTION_NONE, IME_FLAG_NO_FULLSCREEN);

    if (app->savedState != NULL) {
        // we are starting with previously saved state -- restore it
        mState = *(struct NativeEngineSavedState *) app->savedState;
    }

    // only one instance of NativeEngine may exist!
    assert(_singleton == NULL);
    _singleton = this;

    // initialize Swappy to adjuest swap timing properly.
    SwappyGL_init(getJniEnv(), mApp->activity->javaGameActivity);
    SwappyGL_setSwapIntervalNS(SWAPPY_SWAP_60FPS);

    setupJNI();

    doriax::Engine::systemInit(0, nullptr, new DoriaxAndroid());
}

NativeEngine::~NativeEngine() {
    doriax::Engine::systemShutdown();

    SwappyGL_destroy();

    killContext();

    if (mJniEnv) {
    releaseServicesJNI(mJniEnv);
    releasePluginsJNI(mJniEnv);
    mApp->activity->vm->DetachCurrentThread();
    mJniEnv = NULL;
    }
    _singleton = NULL;
}

NativeEngine *NativeEngine::getInstance() {
    //assert(_singleton != NULL);
    return _singleton;
}

GameActivity* NativeEngine::getActivity(){
    return mApp->activity;
}

jobject NativeEngine::getJavaGameActivity(){
    return mApp->activity->javaGameActivity;
}

JniData& NativeEngine::getJniData(){
    return mJniData;
}

JNIEnv* NativeEngine::getJniEnv() {
    if (!mJniEnv) {
        if (0 != mApp->activity->vm->AttachCurrentThread(&mJniEnv, NULL)) {
            doriax::Log::error("*** FATAL ERROR: Failed to attach thread to JNI.");
        }
        assert(mJniEnv != NULL);
    }

    return mJniEnv;
}

int NativeEngine::getSurfWidth(){
    return mSurfWidth;
}

int NativeEngine::getSurfHeight(){
    return mSurfHeight;
}

int NativeEngine::getScreenDensity(){
    return mScreenDensity;
}

// The keyboard can be shown and hidden from any thread
void NativeEngine::callActivity(const std::function<void(JNIEnv*, jobject)>& call){
    JavaVM* vm = mApp->activity->vm;
    JNIEnv* env = nullptr;
    const bool attach = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK;
    if (attach && vm->AttachCurrentThread(&env, nullptr) != JNI_OK)
        return;

    call(env, mJniData.gameActivityObjRef);

    if (attach)
        vm->DetachCurrentThread();
}

void NativeEngine::showSoftInput(std::wstring text){
    shownText = text;
    shownSession++;
    keyboardShown = true;

    callActivity([&](JNIEnv* env, jobject activity){
        jstring jtext = env->NewStringUTF(toModifiedUtf8(shownText).c_str());
        env->CallVoidMethod(activity, mJniData.showTextInputRef, jtext, shownSession);
        env->DeleteLocalRef(jtext);
    });
}

void NativeEngine::hideSoftInput(){
    keyboardShown = false;

    callActivity([&](JNIEnv* env, jobject activity){
        env->CallVoidMethod(activity, mJniData.hideTextInputRef);
    });
}

void NativeEngine::setClipboardText(const std::string& text){
    callActivity([&](JNIEnv* env, jobject activity){
        jni::JavaString jtext(env, text);
        env->CallVoidMethod(activity, mJniData.setClipboardTextRef, jtext.get());
        jni::clearException(env);
    });
}

std::string NativeEngine::getClipboardText(){
    std::string text;
    callActivity([&](JNIEnv* env, jobject activity){
        jstring jtext = (jstring)env->CallObjectMethod(activity, mJniData.getClipboardTextRef);
        if (!jni::clearException(env) && jtext){
            text = jni::toString(env, jtext);
            env->DeleteLocalRef(jtext);
        }
    });

    return text;
}

std::string NativeEngine::getInternalDataPath(){
    return mInternalDataPath;
}

std::string NativeEngine::getExternalDataPath(){
    return mExternalDataPath;
}

AAssetManager* NativeEngine::getAssetManager(){
    return mApp->activity->assetManager;
}

bool NativeEngine::initGLObjects() {
    if (!mHasGLObjects) {
        doriax::Engine::systemViewLoaded();
        mHasGLObjects = true;
    }
    return true;
}

void NativeEngine::killGLObjects() {
    if (mHasGLObjects) {
        doriax::Engine::systemViewDestroyed();
        mHasGLObjects = false;
    }
}

void NativeEngine::gameLoop() {
    mApp->userData = this;
    mApp->onAppCmd = _handle_cmd_proxy;
    //mApp->onInputEvent = _handle_input_proxy;

    GameActivity_setWindowFlags(mApp->activity,
                                AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_TURN_SCREEN_ON |
                                AWINDOW_FLAG_FULLSCREEN |
                                AWINDOW_FLAG_SHOW_WHEN_LOCKED,
                                0);

    while (1) {
        int events;
        struct android_poll_source *source;

        // If not animating, block until we get an event; if animating, don't block.
        while ((ALooper_pollOnce(isAnimating() ? 0 : -1, NULL, &events, (void **) &source)) >= 0) {
            // process event
            if (source != NULL) {
                source->process(mApp, source);
            }

            // are we exiting?
            if (mApp->destroyRequested) {
                return;
            }
        }

        handleGameActivityInput();

        if (isAnimating()) {
            doFrame();
        }
    }
}

void NativeEngine::setupJNI(){
    JNIEnv* env = getJniEnv();

    mJniData.gameActivityObjRef = NativeEngine::getInstance()->getJavaGameActivity();
    mJniData.gameActivityClsRef = env->GetObjectClass(mJniData.gameActivityObjRef);

    mJniData.getUserSettingsRef = env->GetMethodID(mJniData.gameActivityClsRef, "getUserSettings", "()Lorg/doriaxengine/doriax/UserSettings;");

    mJniData.userSettingsObjRef = env->CallObjectMethod(mJniData.gameActivityObjRef, mJniData.getUserSettingsRef);
    mJniData.userSettingsClsRef = env->GetObjectClass(mJniData.userSettingsObjRef);

    mJniData.getBoolForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "getBoolForKey", "(Ljava/lang/String;Z)Z");
    mJniData.getIntegerForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "getIntegerForKey", "(Ljava/lang/String;I)I");
    mJniData.getLongForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "getLongForKey", "(Ljava/lang/String;J)J");
    mJniData.getFloatForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "getFloatForKey", "(Ljava/lang/String;F)F");
    mJniData.getDoubleForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "getDoubleForKey", "(Ljava/lang/String;D)D");
    mJniData.getStringForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "getStringForKey", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");

    mJniData.setBoolForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "setBoolForKey", "(Ljava/lang/String;Z)V");
    mJniData.setIntegerForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "setIntegerForKey", "(Ljava/lang/String;I)V");
    mJniData.setLongForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "setLongForKey", "(Ljava/lang/String;J)V");
    mJniData.setFloatForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "setFloatForKey", "(Ljava/lang/String;F)V");
    mJniData.setDoubleForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "setDoubleForKey", "(Ljava/lang/String;D)V");
    mJniData.setStringForKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "setStringForKey", "(Ljava/lang/String;Ljava/lang/String;)V");

    mJniData.removeKeyRef = env->GetMethodID(mJniData.userSettingsClsRef, "removeKey", "(Ljava/lang/String;)V");

    mJniData.showTextInputRef = env->GetMethodID(mJniData.gameActivityClsRef, "showTextInput", "(Ljava/lang/String;I)V");
    mJniData.hideTextInputRef = env->GetMethodID(mJniData.gameActivityClsRef, "hideTextInput", "()V");

    mJniData.setClipboardTextRef = env->GetMethodID(mJniData.gameActivityClsRef, "setClipboardText", "(Ljava/lang/String;)V");
    mJniData.getClipboardTextRef = env->GetMethodID(mJniData.gameActivityClsRef, "getClipboardText", "()Ljava/lang/String;");

    setupServicesJNI(env, mJniData.gameActivityObjRef, mJniData.gameActivityClsRef);
    setupPluginsJNI(env, mJniData.gameActivityObjRef, mJniData.gameActivityClsRef);
}

bool NativeEngine::initDisplay() {
    if (mEglDisplay != EGL_NO_DISPLAY) {
        return true;
    }

    mEglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (EGL_FALSE == eglInitialize(mEglDisplay, 0, 0)) {
        doriax::Log::error("NativeEngine: failed to init display, error %d", eglGetError());
        return false;
    }
    return true;
}

bool NativeEngine::initSurface() {
    assert(mEglDisplay != EGL_NO_DISPLAY);

    if (mEglSurface != EGL_NO_SURFACE) {
        return true;
    }

    EGLint numConfigs;

    const EGLint attribs[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, // request OpenGL ES 3.0
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_BLUE_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_RED_SIZE, 8,
            EGL_DEPTH_SIZE, 24,
            EGL_NONE
    };

    // Pick the first EGLConfig that matches.
    eglChooseConfig(mEglDisplay, attribs, &mEglConfig, 1, &numConfigs);

    if (!numConfigs){
        // fall back to 16bit depth buffer
        const EGLint attribs[] = {
                EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, // request OpenGL ES 3.0
                EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                EGL_BLUE_SIZE, 8,
                EGL_GREEN_SIZE, 8,
                EGL_RED_SIZE, 8,
                EGL_DEPTH_SIZE, 16,
                EGL_NONE
        };

        eglChooseConfig(mEglDisplay, attribs, &mEglConfig, 1, &numConfigs);
    }

    if (!numConfigs) {
        doriax::Log::error("Unable to retrieve EGL config");
        return false;
    }

    // create EGL surface
    mEglSurface = eglCreateWindowSurface(mEglDisplay, mEglConfig, mApp->window, NULL);
    if (mEglSurface == EGL_NO_SURFACE) {
        doriax::Log::error("Failed to create EGL surface, EGL error %d", eglGetError());
        return false;
    }

    return true;
}

bool NativeEngine::initContext() {
    // need a display
    assert(mEglDisplay != EGL_NO_DISPLAY);

    EGLint attribList[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE}; // OpenGL ES 3.0

    if (mEglContext != EGL_NO_CONTEXT) {
        return true;
    }

    mEglContext = eglCreateContext(mEglDisplay, mEglConfig, NULL, attribList);
    if (mEglContext == EGL_NO_CONTEXT) {
        doriax::Log::error("Failed to create EGL context, EGL error %d", eglGetError());
        return false;
    }

    return true;
}

void NativeEngine::killContext() {
    // killSurface() released the context, and GL deletes need it current
    if (mEglContext != EGL_NO_CONTEXT && eglGetCurrentContext() != mEglContext) {
        eglMakeCurrent(mEglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, mEglContext);
    }

    killGLObjects();

    eglMakeCurrent(mEglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    if (mEglContext != EGL_NO_CONTEXT) {
        eglDestroyContext(mEglDisplay, mEglContext);
        mEglContext = EGL_NO_CONTEXT;
    }
}

void NativeEngine::killSurface() {
    eglMakeCurrent(mEglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (mEglSurface != EGL_NO_SURFACE) {
        eglDestroySurface(mEglDisplay, mEglSurface);
        mEglSurface = EGL_NO_SURFACE;
    }
}

void NativeEngine::killDisplay() {
    killContext();
    killSurface();

    if (mEglDisplay != EGL_NO_DISPLAY) {
        eglTerminate(mEglDisplay);
        mEglDisplay = EGL_NO_DISPLAY;
    }
}

bool NativeEngine::handleEglError(EGLint error) {
    switch (error) {
        case EGL_SUCCESS:
            // nothing to do
            return true;
        case EGL_CONTEXT_LOST:
            doriax::Log::warn("NativeEngine: egl error: EGL_CONTEXT_LOST. Recreating context.");
            killContext();
            return true;
        case EGL_BAD_CONTEXT:
            doriax::Log::warn("NativeEngine: egl error: EGL_BAD_CONTEXT. Recreating context.");
            killContext();
            return true;
        case EGL_BAD_DISPLAY:
            doriax::Log::warn("NativeEngine: egl error: EGL_BAD_DISPLAY. Recreating display.");
            killDisplay();
            return true;
        case EGL_BAD_SURFACE:
            doriax::Log::warn("NativeEngine: egl error: EGL_BAD_SURFACE. Recreating display.");
            killSurface();
            return true;
        default:
            doriax::Log::warn("NativeEngine: unknown egl error: %d", error);
            return false;
    }
}

bool NativeEngine::prepareToRender() {
    if (mEglDisplay == EGL_NO_DISPLAY || mEglSurface == EGL_NO_SURFACE ||
        mEglContext == EGL_NO_CONTEXT) {

        // create display if needed
        if (!initDisplay()) {
            doriax::Log::error("NativeEngine: failed to create display.");
            return false;
        }

        // create surface if needed
        if (!initSurface()) {
            doriax::Log::error("NativeEngine: failed to create surface.");
            return false;
        }

        // create context if needed
        if (!initContext()) {
            doriax::Log::error("NativeEngine: failed to create context.");
            return false;
        }

        // bind them
        if (EGL_FALSE == eglMakeCurrent(mEglDisplay, mEglSurface, mEglSurface, mEglContext)) {
            const EGLint error = eglGetError();
            doriax::Log::error("NativeEngine: eglMakeCurrent failed, EGL error %d", error);
            handleEglError(error);
            // Every handle may still be set, which would skip this binding next frame.
            killSurface();
            return false;
        }

    }
    if (!mHasGLObjects) {
        if (!initGLObjects()) {
            doriax::Log::error("NativeEngine: unable to initialize OpenGL objects.");
            return false;
        }
    }

    doriax::Engine::systemViewChanged();

    // ready to render
    return true;
}

void NativeEngine::doFrame() {
    // prepare to render (create context, surfaces, etc, if needed)
    if (!prepareToRender()) {
        // not ready
        doriax::Log::error("NativeEngine: preparation to render failed.");
        return;
    }

    // how big is the surface? We query every frame because it's cheap, and some
    // strange devices out there change the surface size without calling any callbacks...
    int width, height;
    eglQuerySurface(mEglDisplay, mEglSurface, EGL_WIDTH, &width);
    eglQuerySurface(mEglDisplay, mEglSurface, EGL_HEIGHT, &height);

    if (width != mSurfWidth || height != mSurfHeight) {
        mSurfWidth = width;
        mSurfHeight = height;

        doriax::Engine::systemViewChanged();

        glViewport(0, 0, mSurfWidth, mSurfHeight);
    }

    if (mIsFirstFrame) {
        mIsFirstFrame = false;
        // if this is the first frame
    }

    doriax::Engine::systemDraw();

    // swap buffers
    if (!SwappyGL_swap(mEglDisplay, mEglSurface)) {        // failed to swap buffers...
        const EGLint error = eglGetError();
        doriax::Log::error("NativeEngine: SwappyGL_swap failed, EGL error %d", error);
        handleEglError(error);
        return;
    }

    // print out GL errors, if any
    GLenum e;
    static int errorsPrinted = 0;
    while ((e = glGetError()) != GL_NO_ERROR) {
        if (errorsPrinted < MAX_GL_ERRORS) {
            _log_opengl_error(e);
            ++errorsPrinted;
            if (errorsPrinted >= MAX_GL_ERRORS) {
                doriax::Log::error("*** NativeEngine: TOO MANY OPENGL ERRORS. NO LONGER PRINTING.");
            }
        }
    }
}

bool NativeEngine::isAnimating() {
    return mHasFocus && mIsVisible && mHasWindow;
}

ARect NativeEngine::getSafeInsets() {
    // a window that is not full screen has its surface between the bars
    if (mApp->contentRect.left > 0 || mApp->contentRect.top > 0) {
        return ARect{};
    }

    ARect cutout{};
    ARect bars{};
    GameActivity_getWindowInsets(mApp->activity, GAMECOMMON_INSETS_TYPE_DISPLAY_CUTOUT, &cutout);
    GameActivity_getWindowInsets(mApp->activity, GAMECOMMON_INSETS_TYPE_SYSTEM_BARS, &bars);

    return ARect{std::max(cutout.left, bars.left), std::max(cutout.top, bars.top),
                 std::max(cutout.right, bars.right), std::max(cutout.bottom, bars.bottom)};
}

// Gamepads are registered lazily on their first event; Android has no NDK-side
// disconnect notification, so slots stay allocated until the app restarts.
int NativeEngine::getGamepadSlot(int32_t deviceId){
    for (int i = 0; i < MAX_GAMEPADS; i++){
        if (mGamepads[i].deviceId == deviceId)
            return i;
    }
    for (int i = 0; i < MAX_GAMEPADS; i++){
        if (mGamepads[i].deviceId == -1){
            mGamepads[i] = GamepadDevice();
            mGamepads[i].deviceId = deviceId;
            // triggers rest at -1; seed so the first stick-only motion event
            // doesn't emit spurious trigger axis moves from 0 to -1
            mGamepads[i].axes[D_GAMEPAD_AXIS_LEFT_TRIGGER] = -1.0f;
            mGamepads[i].axes[D_GAMEPAD_AXIS_RIGHT_TRIGGER] = -1.0f;
            doriax::Engine::systemGamepadConnect(i, "Gamepad");
            return i;
        }
    }
    return -1;
}

void NativeEngine::handleGamepadMotion(GameActivityMotionEvent* motionEvent){
    if (motionEvent->pointerCount < 1)
        return;

    int slot = getGamepadSlot(motionEvent->deviceId);
    if (slot < 0)
        return;

    GamepadDevice& pad = mGamepads[slot];
    GameActivityPointerAxes* pointer = &motionEvent->pointers[0];

    auto forwardAxis = [&](int axis, float value){
        if (fabsf(value - pad.axes[axis]) > 0.001f){
            pad.axes[axis] = value;
            doriax::Engine::systemGamepadAxisMove(slot, axis, value);
        }
    };

    forwardAxis(D_GAMEPAD_AXIS_LEFT_X, GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_X));
    forwardAxis(D_GAMEPAD_AXIS_LEFT_Y, GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_Y));
    forwardAxis(D_GAMEPAD_AXIS_RIGHT_X, GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_Z));
    forwardAxis(D_GAMEPAD_AXIS_RIGHT_Y, GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_RZ));

    // triggers report 0..1 (some devices use BRAKE/GAS instead); convert to
    // the [-1, 1] engine convention where -1 is released
    float ltrigger = GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_LTRIGGER);
    if (ltrigger == 0.0f)
        ltrigger = GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_BRAKE);
    forwardAxis(D_GAMEPAD_AXIS_LEFT_TRIGGER, ltrigger * 2.0f - 1.0f);

    float rtrigger = GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_RTRIGGER);
    if (rtrigger == 0.0f)
        rtrigger = GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_GAS);
    forwardAxis(D_GAMEPAD_AXIS_RIGHT_TRIGGER, rtrigger * 2.0f - 1.0f);

    // dpad arrives as hat axes; convert to button events
    int hatX = (int)lroundf(GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_HAT_X));
    int hatY = (int)lroundf(GameActivityPointerAxes_getAxisValue(pointer, AMOTION_EVENT_AXIS_HAT_Y));

    auto forwardHat = [&](int& prev, int current, int negButton, int posButton){
        if (current == prev)
            return;
        if (prev < 0)
            doriax::Engine::systemGamepadButtonUp(slot, negButton);
        if (prev > 0)
            doriax::Engine::systemGamepadButtonUp(slot, posButton);
        if (current < 0)
            doriax::Engine::systemGamepadButtonDown(slot, negButton);
        if (current > 0)
            doriax::Engine::systemGamepadButtonDown(slot, posButton);
        prev = current;
    };

    forwardHat(pad.hatX, hatX, D_GAMEPAD_BUTTON_DPAD_LEFT, D_GAMEPAD_BUTTON_DPAD_RIGHT);
    forwardHat(pad.hatY, hatY, D_GAMEPAD_BUTTON_DPAD_UP, D_GAMEPAD_BUTTON_DPAD_DOWN);
}

void NativeEngine::handleText(const std::wstring& oldText, const std::wstring& newText, int session){
    size_t same = 0;
    while (same < oldText.length() && same < newText.length() && oldText[same] == newText[same]){
        same++;
    }

    for (size_t i = same; i < oldText.length(); i++){
        doriax::Engine::systemCharInput('\b');
    }
    for (size_t i = same; i < newText.length(); i++){
        doriax::Engine::systemCharInput(newText[i]);
    }

    // typed before a newer keyboard started, so it lacks this
    if (keyboardShown && session != shownSession) {
        const size_t removed = std::min(oldText.length() - same, shownText.length());
        showSoftInput(shownText.substr(0, shownText.length() - removed) + newText.substr(same));
    }
}

// Back plays as an Escape press, released on the next frame
void NativeEngine::releaseBack(){
    if (backEscapeDown) {
        doriax::Engine::systemKeyUp(D_KEY_ESCAPE, false, doriax::Input::getModifiers());
        backEscapeDown = false;
    }
}

void NativeEngine::handleBack(){
    releaseBack();
    doriax::Engine::systemCharInput('\x1b');
    doriax::Engine::systemKeyDown(D_KEY_ESCAPE, false, doriax::Input::getModifiers());
    backEscapeDown = true;
}

void NativeEngine::handleKey(GameActivityKeyEvent* keyEvent){
    if ((keyEvent->source & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD) {
        int gamepadButton = getDoriaxGamepadButton(keyEvent->keyCode);
        if (gamepadButton >= 0) {
            int slot = getGamepadSlot(keyEvent->deviceId);
            if (slot >= 0) {
                if (keyEvent->action == AKEY_EVENT_ACTION_DOWN && keyEvent->repeatCount == 0) {
                    doriax::Engine::systemGamepadButtonDown(slot, gamepadButton);
                } else if (keyEvent->action == AKEY_EVENT_ACTION_UP) {
                    doriax::Engine::systemGamepadButtonUp(slot, gamepadButton);
                }
            }
            return;
        }
    }

    // metaState works with capslock, numlock and others
    int keyCode = getDoriaxKey(keyEvent->keyCode, keyEvent->scanCode);
    int modifiers = getDoriaxModifiers(keyEvent->metaState);
    bool repeat = (keyEvent->repeatCount > 0)?true:false;

    // a field takes the whole press, so onSubmit can't also press a button it focuses
    if (keyCode == D_KEY_ENTER) {
        const std::pair<int32_t, int32_t> enter(keyEvent->deviceId, keyEvent->keyCode);
        if (keyEvent->action == AKEY_EVENT_ACTION_DOWN && !repeat) {
            typedEnters.erase(enter);
            if (doriax::Engine::isTypingInUI())
                typedEnters.insert(enter);
            doriax::Engine::systemCharInput('\r');
        }
        if (typedEnters.count(enter)) {
            if (keyEvent->action == AKEY_EVENT_ACTION_UP)
                typedEnters.erase(enter);
            return;
        }
    }

    if (keyEvent->action == AKEY_EVENT_ACTION_DOWN) {
        if (keyEvent->keyCode == AKEYCODE_TAB)
            doriax::Engine::systemCharInput('\t');
        if (keyEvent->keyCode == AKEYCODE_DEL)
            doriax::Engine::systemCharInput('\b');
        if (keyEvent->keyCode == AKEYCODE_ESCAPE)
            doriax::Engine::systemCharInput('\x1b');
        // some IMEs deliver the soft-keyboard backspace as BACK instead of DEL.
        // Only take it when the event really came from the software keyboard,
        // otherwise the system back button/gesture would erase a character.
        if (keyEvent->keyCode == AKEYCODE_BACK && (keyEvent->flags & AKEY_EVENT_FLAG_SOFT_KEYBOARD))
            doriax::Engine::systemCharInput('\b');

        // don't spam listeners with D_KEY_UNKNOWN
        if (keyCode != D_KEY_UNKNOWN)
            doriax::Engine::systemKeyDown(keyCode, repeat, modifiers);
    } else if (keyEvent->action == AKEY_EVENT_ACTION_UP) {
        if (keyCode != D_KEY_UNKNOWN)
            doriax::Engine::systemKeyUp(keyCode, repeat, modifiers);
    }
}

void NativeEngine::handleMotion(GameActivityMotionEvent* motionEvent){
    if ((motionEvent->source & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK) {
        handleGamepadMotion(motionEvent);
        return;
    }

    if (motionEvent->pointerCount > 0) {
        int action = motionEvent->action;
        int actionMasked = action & AMOTION_EVENT_ACTION_MASK;

        // MOVE has no pointer index. Every finger's position is in the array;
        // updating only index 0 freezes the other finger on its button.
        if (actionMasked == AMOTION_EVENT_ACTION_MOVE) {
            for (int p = 0; p < (int)motionEvent->pointerCount; ++p) {
                int motionPointerId = motionEvent->pointers[p].id;
                float motionX = GameActivityPointerAxes_getX(&motionEvent->pointers[p]);
                float motionY = GameActivityPointerAxes_getY(&motionEvent->pointers[p]);
                doriax::Engine::systemTouchMove(motionPointerId, motionX, motionY);
            }
        } else if (actionMasked == AMOTION_EVENT_ACTION_CANCEL) {
            doriax::Engine::systemTouchCancel();
        } else {
            int ptrIndex = (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
            if (ptrIndex >= 0 && ptrIndex < (int)motionEvent->pointerCount) {
                int motionPointerId = motionEvent->pointers[ptrIndex].id;
                float motionX = GameActivityPointerAxes_getX(&motionEvent->pointers[ptrIndex]);
                float motionY = GameActivityPointerAxes_getY(&motionEvent->pointers[ptrIndex]);

                if (actionMasked == AMOTION_EVENT_ACTION_DOWN || actionMasked == AMOTION_EVENT_ACTION_POINTER_DOWN) {
                    doriax::Engine::systemTouchStart(motionPointerId, motionX, motionY);
                } else if (actionMasked == AMOTION_EVENT_ACTION_UP || actionMasked == AMOTION_EVENT_ACTION_POINTER_UP) {
                    doriax::Engine::systemTouchEnd(motionPointerId, motionX, motionY);
                }
            }
        }
    }
}

void NativeEngine::handleGameActivityInput(){
    releaseBack();

    android_input_buffer* inputBuffer = android_app_swap_input_buffers(mApp);
    const uint64_t keys = inputBuffer ? inputBuffer->keyEventsCount : 0;
    const uint64_t motions = inputBuffer ? inputBuffer->motionEventsCount : 0;
    uint64_t key = 0;
    uint64_t motion = 0;

    while (true) {
        QueuedInput input;
        {
            std::lock_guard<std::mutex> lock(queuedInputMutex);
            if (queuedInput.empty())
                break;
            // the rest comes with the next buffer
            const QueuedInputType type = queuedInput.front().type;
            if ((type == QueuedInputType::KEY && key == keys) || (type == QueuedInputType::MOTION && motion == motions))
                break;
            input = std::move(queuedInput.front());
            queuedInput.pop_front();
        }

        switch (input.type) {
            case QueuedInputType::KEY:
                handleKey(&inputBuffer->keyEvents[key++]);
                break;
            case QueuedInputType::MOTION:
                handleMotion(&inputBuffer->motionEvents[motion++]);
                break;
            case QueuedInputType::TEXT:
                handleText(input.oldText, input.newText, input.session);
                break;
            case QueuedInputType::BACK:
                handleBack();
                break;
        }
    }

    if (inputBuffer) {
        android_app_clear_key_events(inputBuffer);
        android_app_clear_motion_events(inputBuffer);
    }
}

void NativeEngine::handleCommand(int32_t cmd) {
    switch (cmd) {
        case APP_CMD_SAVE_STATE:
            // The system has asked us to save our current state.
            mState.mHasFocus = mHasFocus;
            mApp->savedState = malloc(sizeof(mState));
            *((NativeEngineSavedState *) mApp->savedState) = mState;
            mApp->savedStateSize = sizeof(mState);
            break;
        case APP_CMD_INIT_WINDOW:
            if (mApp->window != NULL) {
                mHasWindow = true;
                SwappyGL_setWindow(mApp->window);
                if (mApp->savedStateSize == sizeof(mState) && mApp->savedState != nullptr) {
                    mState = *((NativeEngineSavedState *) mApp->savedState);
                    mHasFocus = mState.mHasFocus;
                } else {
                    // Workaround APP_CMD_GAINED_FOCUS issue where the focus state is not
                    // passed down from NativeActivity when restarting Activity
                    mHasFocus = appState.mHasFocus;
                }
            }
            break;
        case APP_CMD_TERM_WINDOW:
            // The window is going away -- kill the surface
            killSurface();
            mHasWindow = false;
            break;
        case APP_CMD_GAINED_FOCUS:
            mHasFocus = true;
            mState.mHasFocus = appState.mHasFocus = mHasFocus;
            break;
        case APP_CMD_LOST_FOCUS:
            mHasFocus = false;
            mState.mHasFocus = appState.mHasFocus = mHasFocus;
            break;
        case APP_CMD_PAUSE:
            doriax::Engine::systemPause();
            break;
        case APP_CMD_RESUME:
            doriax::Engine::systemResume();
            break;
        case APP_CMD_STOP:
            mIsVisible = false;
            break;
        case APP_CMD_START:
            // GameActivity creates it after the constructor can run
            GameTextInput_setEventCallback(GameActivity_getTextInput(mApp->activity), queue_text, nullptr);
            mIsVisible = true;
            break;
        case APP_CMD_WINDOW_RESIZED:
        case APP_CMD_CONFIG_CHANGED:
            // Window was resized or some other configuration changed.
            // Note: we don't handle this event because we check the surface dimensions
            // every frame, so that's how we know it was resized. If you are NOT doing that,
            // then you need to handle this event!
            break;
        case APP_CMD_LOW_MEMORY:
            // GameActivity sends this for every onTrimMemory, so also when going to the background
            if (!mHasWindow) {
                killContext();
            }
            break;
        default:
            break;
    }

}

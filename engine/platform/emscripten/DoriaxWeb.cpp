// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "DoriaxWeb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <emscripten/emscripten.h>

#include "Engine.h"
#include "Input.h"
#include "System.h"
#include "Log.h"
#include "AudioSystem.h"
#include "util/StringUtils.h"

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wmissing-braces"
#endif

std::string DoriaxWeb::canvas;

int DoriaxWeb::syncWaitTime;
bool DoriaxWeb::enabledIDB;

int DoriaxWeb::screenWidth;
int DoriaxWeb::screenHeight;

double DoriaxWeb::pixelRatio = 1.0;

double DoriaxWeb::mousePosX;
double DoriaxWeb::mousePosY;

int DoriaxWeb::sampleCount = 0;

bool DoriaxWeb::quitRequested = false;

unsigned int DoriaxWeb::pauseReasons = 0;

DoriaxWeb::GamepadState DoriaxWeb::gamepads[DORIAX_WEB_MAX_GAMEPADS];

#ifndef DORIAX_STORAGE_ID
#define DORIAX_STORAGE_ID "Doriax"
#endif

#ifndef DORIAX_WEB_MAX_PIXEL_RATIO
#define DORIAX_WEB_MAX_PIXEL_RATIO 2.0
#endif

EM_JS_DEPS(doriax_web, "$UTF8ToString,$ccall");

// CSS pixels of the canvas that a notch or a system bar covers, side 0 is left, 1 top, 2 right and 3 bottom
EM_JS(double, doriax_web_safe_inset, (const char* canvas, int side), {
    var page = Module.doriaxSafeArea;
    if (!page) {
        page = Module.doriaxSafeArea = document.createElement('div');
        page.style.cssText = 'position:fixed;left:0;top:0;right:0;bottom:0;box-sizing:border-box;visibility:hidden;pointer-events:none;'
            + 'padding:env(safe-area-inset-top) env(safe-area-inset-right) env(safe-area-inset-bottom) env(safe-area-inset-left)';
        document.body.appendChild(page);
    }
    var name = ['left', 'top', 'right', 'bottom'][side];
    var inset = parseFloat(getComputedStyle(page).getPropertyValue('padding-' + name));
    if (!(inset > 0)) return 0;

    var gap = document.querySelector(UTF8ToString(canvas)).getBoundingClientRect()[name] - page.getBoundingClientRect()[name];
    return Math.max(inset - Math.max(side < 2 ? gap : -gap, 0), 0);
});

// A hidden field, which the browser opens its keyboard for
EM_JS(void, doriax_web_open_keyboard, (const char* text, double x, double y), {
    var field = Module.doriaxKeyboard;
    if (!field) {
        field = Module.doriaxKeyboard = document.createElement('input');
        field.autocomplete = 'off';
        // Safari zooms the page for a font of less than 16 pixels
        field.style.cssText = 'position:fixed;width:1px;height:1px;padding:0;border:0;opacity:0;font-size:16px;'
            + 'pointer-events:none;-webkit-user-select:text;user-select:text';
        field.addEventListener('input', function() { ccall('keyboard_text_callback', null, ['string'], [field.value]); });
        field.addEventListener('compositionstart', function() { field.doriaxComposing = true; });
        field.addEventListener('compositionend', function() { field.doriaxComposing = false; });
        document.body.appendChild(field);
    }
    if (document.activeElement !== field) field.doriaxScroll = [window.scrollX, window.scrollY];

    // the Back button closes the keyboard only, and it opens for a field that gets the focus
    field.onblur = null;
    field.blur();
    field.onblur = function() { window.scrollTo(field.doriaxScroll[0], field.doriaxScroll[1]); };

    field.value = UTF8ToString(text);
    // the browser keeps this place above the keyboard
    field.style.left = x + 'px';
    field.style.top = y + 'px';
    field.focus();
});

EM_JS(int, doriax_web_has_keyboard, (), {
    return Module.doriaxKeyboard && document.activeElement === Module.doriaxKeyboard ? 1 : 0;
});

// what the field of the virtual keyboard has
static std::wstring keyboardText;

static std::string getKeyboardUTF8(){
    std::string text;
    for (wchar_t codepoint : keyboardText)
        text += doriax::StringUtils::toUTF8(codepoint);
    return text;
}

// a limit, a script or the caret of the game leaves another text there
static void syncKeyboardText(){
    std::wstring text;
    if (!doriax_web_has_keyboard() || doriax::Engine::getTypedText(text) == NULL_ENTITY || text == keyboardText)
        return;

    // it would end the word that an input method still writes
    if (EM_ASM_INT({ return Module.doriaxKeyboard.doriaxComposing ? 1 : 0; }))
        return;

    keyboardText = text;
    EM_ASM({ Module.doriaxKeyboard.value = UTF8ToString($0); }, getKeyboardUTF8().c_str());
}

// browsers open a keyboard as a press ends, not as it starts
static bool keyboardWaits = false;
static bool pressing = false;
static double pressX = 0;
static double pressY = 0;

static void startPress(double x, double y){
    pressing = true;
    pressX = x;
    pressY = y;
}

static void endPress(){
    pressing = false;
    if (!keyboardWaits)
        return;

    keyboardWaits = false;
    doriax_web_open_keyboard(getKeyboardUTF8().c_str(), pressX, pressY);
}

// miniaudio only resumes its AudioContext on click or touchend
static void resumeAudio(){
    EM_ASM({
        var ma = window.miniaudio;
        if (!ma || !ma.devices) return;
        for (var i = 0; i < ma.devices.length; ++i) {
            var device = ma.devices[i];
            if (device && device.webaudio && device.webaudio.state === 'suspended' && device.state === ma.device_state.started) {
                device.webaudio.resume().catch(function() {});
            }
        }
    });
}

extern "C" {
    EMSCRIPTEN_KEEPALIVE 
    int getScreenWidth() {
        return doriax::System::instance().getScreenWidth();
    }

    EMSCRIPTEN_KEEPALIVE 
    int getScreenHeight() {
        return doriax::System::instance().getScreenHeight();
    }

    EMSCRIPTEN_KEEPALIVE 
    void changeCanvasSize(int nWidth, int nHeight){
        DoriaxWeb::changeCanvasSize(nWidth, nHeight);
    }

    EMSCRIPTEN_KEEPALIVE 
    void syncfs_enable_callback(const char* err) {
	    if (!err || err[0]) {
		    doriax::Log::error("Failed to enable IndexedDB: %s", err);
            DoriaxWeb::setEnabledIDB(false);
	    }else{
            DoriaxWeb::setEnabledIDB(true);
        }
    }

    EMSCRIPTEN_KEEPALIVE
    void clipboard_paste_callback(const char* text) {
        // the browser gives a text only when the player pastes,
        // by a key or its menu: the paste is made here, once
        doriax::System::instance().System::setClipboardText(text);
        doriax::Engine::systemKeyDown(D_KEY_V, false, D_MODIFIER_CONTROL);
        doriax::Engine::systemKeyUp(D_KEY_V, false, 0);
    }

    EMSCRIPTEN_KEEPALIVE
    void keyboard_text_callback(const char* text) {
        bool hadInvalid = false;
        const std::wstring newText = doriax::StringUtils::utf8ToWString(text, hadInvalid);
        const std::wstring oldText = keyboardText;
        // first, the game can open another keyboard while it gets the text
        keyboardText = newText;
        doriax::Engine::systemTextInput(oldText, newText);
    }

    EMSCRIPTEN_KEEPALIVE 
    void syncfs_callback(const char* err) {
	    if (!err || err[0]) {
		    doriax::Log::error("Failed to save in iDB file system: %s", err);
	    }
    }
}



DoriaxWeb::DoriaxWeb(){

}

void DoriaxWeb::setEnabledIDB(bool enabledIDB){
    DoriaxWeb::enabledIDB = enabledIDB;
}

int DoriaxWeb::getScreenWidth(){
    return screenWidth;
}

int DoriaxWeb::getScreenHeight(){
    return screenHeight;
}

doriax::Vector4 DoriaxWeb::getSafeInsets(){
    float insets[4];
    for (int side = 0; side < 4; side++)
        insets[side] = (float)(doriax_web_safe_inset(canvas.c_str(), side) * pixelRatio);

    return doriax::Vector4(insets);
}

int DoriaxWeb::getSampleCount(){
    return sampleCount;
}

bool DoriaxWeb::isTouchDevice(){
    // a finger is the primary pointer of phones and tablets, not of touch laptops
    return EM_ASM_INT({
        return (window.matchMedia && window.matchMedia('(pointer: coarse)').matches) ? 1 : 0;
    });
}

std::string DoriaxWeb::getSystemLanguage(){
    // first language the browser sends to sites
    char* value = (char*)EM_ASM_INT({
        if (typeof navigator === 'undefined') return null;
        var lang = (navigator.languages && navigator.languages[0]) || navigator.language;
        if (!lang) return null;
        var len = lengthBytesUTF8(lang)+1;
        var buf = _malloc(len);
        stringToUTF8(lang, buf, len);
        return buf;
    });

    std::string tag;
    if (value){
        tag = toLanguageTag(value);
        free(value); //Each call to _malloc() must be paired with free() or heap memory will leak
    }

    return tag.empty() ? "en" : tag;
}

void DoriaxWeb::showVirtualKeyboard(std::wstring text){
    if (!isTouchDevice())
        return;

    keyboardText = text;
    keyboardWaits = true;
    if (!pressing)
        endPress();
}

void DoriaxWeb::hideVirtualKeyboard(){
    keyboardWaits = false;
    if (doriax_web_has_keyboard())
        EM_ASM({ Module.doriaxKeyboard.blur(); });
}

void DoriaxWeb::setClipboardText(const std::string& text){
    System::setClipboardText(text);

    EM_ASM({
        var text = UTF8ToString($0);
        // without HTTPS, or in a frame that is not allowed
        var copy = function() {
            var area = document.createElement('textarea');
            area.value = text;
            area.style.position = 'fixed';
            area.style.opacity = '0';
            document.body.appendChild(area);
            area.select();
            try { document.execCommand('copy'); } catch (e) {}
            document.body.removeChild(area);
        };
        if (navigator.clipboard && navigator.clipboard.writeText) navigator.clipboard.writeText(text).catch(copy);
        else copy();
    }, text.c_str());
}

int DoriaxWeb::init(int argc, char **argv){

    canvas = "#canvas";

    // where storage is denied (a third-party frame, like YouTube Playables) the keys stay in memory
    EM_ASM({
        var store = null;
        try {
            store = window.localStorage;
            if (store) store.getItem('doriax');
        } catch (e) {
            store = null;
        }
        if (!store) {
            var mem = {};
            store = {};
            store.getItem = function(key) { return Object.prototype.hasOwnProperty.call(mem, key) ? mem[key] : null; };
            store.setItem = function(key, value) { mem[key] = String(value); };
            store.removeItem = function(key) { delete mem[key]; };
        }
        Module.doriaxStorage = store;
    });

    int sWidth = DEFAULT_WINDOW_WIDTH;
    int sHeight = DEFAULT_WINDOW_HEIGHT;
    if ((argv[1] != NULL && argv[1] != 0) && (argv[2] != NULL && argv[2] != 0)){
        sWidth = atoi(argv[1]);
        sHeight = atoi(argv[2]);
    }

    bool antiAlias = true;

    EMSCRIPTEN_RESULT ret = emscripten_set_keypress_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, true, key_callback);
    ret = emscripten_set_keydown_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, true, key_callback);
    ret = emscripten_set_keyup_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, true, key_callback);
    // a capture would hear the fields of the page too
    ret = emscripten_set_blur_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, false, blur_callback);
    EM_ASM({
        Module.doriaxPaste = function(e) {
            // the field of the keyboard gets the text itself
            if (document.activeElement === Module.doriaxKeyboard) return;
            var text = e.clipboardData ? e.clipboardData.getData('text/plain') : "";
            ccall('clipboard_paste_callback', null, ['string'], [text]);
        };
        window.addEventListener('paste', Module.doriaxPaste);
        // the release of a drag outside the canvas arrives too
        Module.doriaxCapture = function(e) {
            if (e.pointerType === 'mouse' && !document.pointerLockElement) e.target.setPointerCapture(e.pointerId);
        };
        Module.canvas.addEventListener('pointerdown', Module.doriaxCapture);
    });
    ret = emscripten_set_mousedown_callback(canvas.c_str(), 0, true, mouse_callback);
    ret = emscripten_set_mouseup_callback(canvas.c_str(), 0, true, mouse_callback);
    ret = emscripten_set_mousemove_callback(canvas.c_str(), 0, true, mouse_callback);
    ret = emscripten_set_mouseenter_callback(canvas.c_str(), 0, true, mouse_callback);
    ret = emscripten_set_mouseleave_callback(canvas.c_str(), 0, true, mouse_callback);
    ret = emscripten_set_wheel_callback(canvas.c_str(), 0, true, wheel_callback);
    ret = emscripten_set_touchstart_callback(canvas.c_str(), 0, true, touch_callback);
    ret = emscripten_set_touchmove_callback(canvas.c_str(), 0, true, touch_callback);
    ret = emscripten_set_touchend_callback(canvas.c_str(), 0, true, touch_callback);
    ret = emscripten_set_touchcancel_callback(canvas.c_str(), 0, true, touch_callback);
    ret = emscripten_set_webglcontextlost_callback(canvas.c_str(), 0, true, webgl_context_callback);
    ret = emscripten_set_webglcontextrestored_callback(canvas.c_str(), 0, true, webgl_context_callback);
    // YouTube Playables pauses the game itself and forbids the Page Visibility API
#ifndef DORIAX_WEB_PORTAL_YOUTUBE
    ret = emscripten_set_visibilitychange_callback(0, true, visibility_callback);
#endif

    // necessary if canvas size is relative by window
    //ret = emscripten_set_resize_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, 1, resize_callback);

    // removed because emscripten_set_canvas_element_size is not working on this callback
    //ret = emscripten_set_fullscreenchange_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, 1, fullscreenchange_callback);

    syncWaitTime = 0;
    enabledIDB = false;
    EM_ASM(
		FS.mkdir('/datafs');
		FS.mount(IDBFS, {}, '/datafs');
	);

    doriax::Engine::systemInit(argc, argv, new DoriaxWeb());

    // events the web plugins sent while they started reach the engine now
    EM_ASM({
        if (typeof DoriaxPlugin !== 'undefined') DoriaxPlugin.start();
    });

    // after systemInit: where IndexedDB is denied (a third-party frame, like YouTube Playables) the callback runs at once and logs
    EM_ASM(
		FS.syncfs(true, function(err) {
			ccall('syncfs_enable_callback', null, ['string'], [err ? err.message : ""]);
		});
	);

    sampleCount = (antiAlias) ? 4 : 1;

    EmscriptenWebGLContextAttributes attr;
    emscripten_webgl_init_context_attributes(&attr);
    attr.alpha = true;
    attr.depth = true;
    attr.stencil = true;
    attr.antialias = false;
    attr.preserveDrawingBuffer = false;
    attr.failIfMajorPerformanceCaveat = false;
    attr.enableExtensionsByDefault = true;
    attr.premultipliedAlpha = true;
    attr.majorVersion = 2;
    attr.minorVersion = 0;
    attr.antialias = antiAlias;
    EMSCRIPTEN_WEBGL_CONTEXT_HANDLE ctx = emscripten_webgl_create_context(canvas.c_str(), &attr);
    
    emscripten_webgl_make_context_current(ctx);

    DoriaxWeb::screenWidth = sWidth;
    DoriaxWeb::screenHeight = sHeight;
    doriax::Engine::systemViewLoaded();
    setFramebufferSize(sWidth, sHeight);

    emscripten_request_animation_frame_loop(renderLoop, 0);

    return 0;
}

void DoriaxWeb::unregisterCallbacks(){
    emscripten_set_keypress_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, true, NULL);
    emscripten_set_keydown_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, true, NULL);
    emscripten_set_keyup_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, true, NULL);
    emscripten_set_blur_callback(EMSCRIPTEN_EVENT_TARGET_WINDOW, 0, false, NULL);
    EM_ASM({
        window.removeEventListener('paste', Module.doriaxPaste);
        Module.canvas.removeEventListener('pointerdown', Module.doriaxCapture);
        if (Module.doriaxKeyboard) Module.doriaxKeyboard.remove();
    });
    emscripten_set_mousedown_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_mouseup_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_mousemove_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_mouseenter_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_mouseleave_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_wheel_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_touchstart_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_touchmove_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_touchend_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_touchcancel_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_webglcontextlost_callback(canvas.c_str(), 0, true, NULL);
    emscripten_set_webglcontextrestored_callback(canvas.c_str(), 0, true, NULL);
#ifndef DORIAX_WEB_PORTAL_YOUTUBE
    emscripten_set_visibilitychange_callback(0, true, NULL);
#endif
}

void DoriaxWeb::setPaused(PauseReason reason, bool paused){
    const unsigned int flag = 1u << static_cast<unsigned int>(reason);
    const unsigned int previous = pauseReasons;
    pauseReasons = paused ? (previous | flag) : (previous & ~flag);

    if (pauseReasons != 0 && previous == 0){
        doriax::Engine::systemPause();
    }else if (pauseReasons == 0 && previous != 0){
        doriax::Engine::systemResume();
    }
}

void DoriaxWeb::changeCanvasSize(int width, int height){
    emscripten_set_element_css_size(canvas.c_str(), width, height);
}

// without the border, which shows no framebuffer
bool DoriaxWeb::getCanvasCssSize(double& width, double& height){
    if (emscripten_get_element_css_size(canvas.c_str(), &width, &height) != EMSCRIPTEN_RESULT_SUCCESS)
        return false;

    width -= EM_ASM_INT({
        var element = document.querySelector(UTF8ToString($0));
        return element.offsetWidth - element.clientWidth;
    }, canvas.c_str());
    height -= EM_ASM_INT({
        var element = document.querySelector(UTF8ToString($0));
        return element.offsetHeight - element.clientHeight;
    }, canvas.c_str());

    return true;
}

void DoriaxWeb::setFramebufferSize(int width, int height){
    emscripten_set_canvas_element_size(canvas.c_str(), width, height);

    DoriaxWeb::screenWidth = width;
    DoriaxWeb::screenHeight = height;
    doriax::Engine::systemViewChanged();
}

// Engine applies the project's Scaling mode to the size the canvas has on the page
void DoriaxWeb::updateFramebufferSize(){
    double cssWidth = 0, cssHeight = 0;
    if (!getCanvasCssSize(cssWidth, cssHeight))
        return;

    // a page wider than a phone's screen is shown zoomed out, over fewer device pixels
    const double deviceRatio = EM_ASM_DOUBLE({
        var zoom = window.visualViewport ? window.visualViewport.scale : 1;
        return window.devicePixelRatio * Math.min(zoom, 1);
    });
    pixelRatio = fmin(deviceRatio, DORIAX_WEB_MAX_PIXEL_RATIO);

    const int width = (int)round(cssWidth * pixelRatio);
    const int height = (int)round(cssHeight * pixelRatio);
    if (width <= 0 || height <= 0 || (width == screenWidth && height == screenHeight))
        return;

    setFramebufferSize(width, height);

    // a canvas with no CSS size takes the framebuffer's, and would grow every frame
    double newWidth = 0, newHeight = 0;
    getCanvasCssSize(newWidth, newHeight);
    if (fabs(newWidth - cssWidth) > 2.0 || fabs(newHeight - cssHeight) > 2.0)
        changeCanvasSize((int)round(cssWidth), (int)round(cssHeight));
}

bool DoriaxWeb::isFullscreen(){
    EmscriptenFullscreenChangeEvent fsce;
    EMSCRIPTEN_RESULT ret = emscripten_get_fullscreen_status(&fsce);

    return fsce.isFullscreen;
}

void DoriaxWeb::requestFullscreen(){
    EmscriptenFullscreenStrategy strategy;
    strategy.scaleMode = EMSCRIPTEN_FULLSCREEN_SCALE_STRETCH;
    strategy.canvasResolutionScaleMode = EMSCRIPTEN_FULLSCREEN_CANVAS_SCALE_NONE; // renderLoop sizes it
    strategy.filteringMode = EMSCRIPTEN_FULLSCREEN_FILTERING_DEFAULT;
    strategy.canvasResizedCallback = canvas_resize;
    strategy.canvasResizedCallbackUserData = NULL;

    EMSCRIPTEN_RESULT ret = emscripten_request_fullscreen_strategy(canvas.c_str(), 1, &strategy);
}

void DoriaxWeb::exitFullscreen(){
    EMSCRIPTEN_RESULT ret = emscripten_exit_fullscreen();
}

void DoriaxWeb::setWindowTitle(const std::string& title){
    emscripten_set_window_title(title.c_str());
}

void DoriaxWeb::quit(){
    quitRequested = true;
}

void DoriaxWeb::setMouseCursor(doriax::CursorType type){
    std::string cursor;

    if (type == doriax::CursorType::ARROW){
        cursor = "default";
    }else if (type == doriax::CursorType::IBEAM){
        cursor = "text";
    }else if (type == doriax::CursorType::CROSSHAIR){
        cursor = "crosshair";
    }else if (type == doriax::CursorType::POINTING_HAND){
        cursor = "pointer";
    }else if (type == doriax::CursorType::RESIZE_EW){
        cursor = "ew-resize";
    }else if (type == doriax::CursorType::RESIZE_NS){
        cursor = "ns-resize";
    }else if (type == doriax::CursorType::RESIZE_NWSE){
        cursor = "nwse-resize";
    }else if (type == doriax::CursorType::RESIZE_NESW){
        cursor = "nesw-resize";
    }else if (type == doriax::CursorType::RESIZE_ALL){
        cursor = "all-scroll";
    }else if (type == doriax::CursorType::NOT_ALLOWED){
        cursor = "not-allowed";
    }else{
        cursor = "auto";
    }

    EM_ASM({Module.canvas.style.cursor = UTF8ToString($0);}, cursor.c_str());

}

void DoriaxWeb::setMouseMode(doriax::MouseMode mode){
    if (mode == doriax::MouseMode::CAPTURED){
        emscripten_request_pointerlock(canvas.c_str(), 1);
        return;
    }

    emscripten_exit_pointerlock();

    // The browser can't confine the pointer without pointer lock, so CONFINED
    // behaves as NORMAL (visible cursor).
    if (mode == doriax::MouseMode::HIDDEN){
        EM_ASM({Module.canvas.style.cursor = UTF8ToString($0);}, "none");
    }else{
        setMouseCursor(doriax::Engine::getMouseCursor());
    }
}

std::string DoriaxWeb::getUserDataPath(){
    return "/datafs";
}

bool DoriaxWeb::syncFileSystem(){
    if (enabledIDB)
        syncWaitTime = 500;

    return true;
}

void DoriaxWeb::syncFileSystemNow(){
    syncWaitTime = 0;

    EM_ASM(
        FS.syncfs(function(err) {
            ccall('syncfs_callback', null, ['string'], [err ? err.message : ""]);
        });
    );
}

void DoriaxWeb::pollGamepads(){
    if (emscripten_sample_gamepad_data() != EMSCRIPTEN_RESULT_SUCCESS)
        return;

    int numGamepads = emscripten_get_num_gamepads();
    if (numGamepads > DORIAX_WEB_MAX_GAMEPADS)
        numGamepads = DORIAX_WEB_MAX_GAMEPADS;

    for (int i = 0; i < numGamepads; i++){
        GamepadState& state = gamepads[i];

        EmscriptenGamepadEvent ge;
        bool connected = (emscripten_get_gamepad_status(i, &ge) == EMSCRIPTEN_RESULT_SUCCESS) && ge.connected;

        if (connected && !state.connected){
            state = GamepadState();
            state.connected = true;
            // triggers rest at -1; seed so a resting trigger doesn't emit a
            // spurious axis move from 0 to -1 on connect
            state.triggers[0] = -1.0f;
            state.triggers[1] = -1.0f;
            doriax::Engine::systemGamepadConnect(i, ge.id);
        }else if (!connected && state.connected){
            state = GamepadState();
            doriax::Engine::systemGamepadDisconnect(i);
        }

        if (!connected)
            continue;

        bool standard = (strcmp(ge.mapping, "standard") == 0);

        int numButtons = (ge.numButtons < 64)? ge.numButtons : 64;
        for (int b = 0; b < numButtons; b++){
            // standard mapping: triggers are analog buttons 6 and 7; report them
            // as axes in [-1, 1] to match the GLFW gamepad convention
            if (standard && (b == 6 || b == 7)){
                int trigger = (b == 6)? 0 : 1;
                int axis = (b == 6)? D_GAMEPAD_AXIS_LEFT_TRIGGER : D_GAMEPAD_AXIS_RIGHT_TRIGGER;
                float value = (float)ge.analogButton[b] * 2.0f - 1.0f;
                if (fabsf(value - state.triggers[trigger]) > 0.001f){
                    state.triggers[trigger] = value;
                    doriax::Engine::systemGamepadAxisMove(i, axis, value);
                }
                continue;
            }

            bool pressed = ge.digitalButton[b];
            if (pressed != state.buttons[b]){
                state.buttons[b] = pressed;
                int button = (standard)? doriax_gamepad_button(b) : b;
                if (button >= 0){
                    if (pressed){
                        doriax::Engine::systemGamepadButtonDown(i, button);
                    }else{
                        doriax::Engine::systemGamepadButtonUp(i, button);
                    }
                }
            }
        }

        // standard mapping axes match D_GAMEPAD_AXIS_LEFT_X..RIGHT_Y order
        int numAxes = (ge.numAxes < 64)? ge.numAxes : 64;
        for (int a = 0; a < numAxes; a++){
            float value = (float)ge.axis[a];
            if (fabsf(value - state.axes[a]) > 0.001f){
                state.axes[a] = value;
                doriax::Engine::systemGamepadAxisMove(i, a, value);
            }
        }
    }
}

EM_BOOL DoriaxWeb::renderLoop(double time, void* userdata){
    if (quitRequested) {
        // input events would reach destroyed scenes and a closed Lua state
        unregisterCallbacks();

        doriax::Engine::systemViewDestroyed();
        doriax::Engine::systemShutdown();

        // shutdown also writes files and this loop will not run again
        if (syncWaitTime > 0)
            syncFileSystemNow();

        return EM_FALSE;
    }

    pollGamepads();

    updateFramebufferSize();

    doriax::Engine::systemDraw();

    syncKeyboardText();

    if (syncWaitTime > 0) {
		syncWaitTime -= (int)(doriax::Engine::getDeltatime()*1000);

        if (syncWaitTime <= 0){
            syncFileSystemNow();
        }
    }

    return EM_TRUE;
}

EM_BOOL DoriaxWeb::resize_callback(int event_type, const EmscriptenUiEvent* ui_event, void* user_data){
    int w, h;
    emscripten_get_canvas_element_size(canvas.c_str(), &w, &h);
    changeCanvasSize(w, h);

    return 0;
}

EM_BOOL DoriaxWeb::canvas_resize(int eventType, const void *reserved, void *userData){
    int w, h;
    emscripten_get_canvas_element_size(canvas.c_str(), &w, &h);

    DoriaxWeb::screenWidth = w;
    DoriaxWeb::screenHeight = h;
    doriax::Engine::systemViewChanged();

    return 0;
}

wchar_t DoriaxWeb::toCodepoint(const std::string &u){
    int l = u.length();
    if (l<1) return -1; unsigned char u0 = u[0]; if (u0>=0   && u0<=127) return u0;
    if (l<2) return -1; unsigned char u1 = u[1]; if (u0>=192 && u0<=223) return (u0-192)*64 + (u1-128);
    //if (u[0]==0xed && (u[1] & 0xa0) == 0xa0) return -1; //code points, 0xd800 to 0xdfff
    if (l<3) return -1; unsigned char u2 = u[2]; if (u0>=224 && u0<=239) return (u0-224)*4096 + (u1-128)*64 + (u2-128);
    if (l<4) return -1; unsigned char u3 = u[3]; if (u0>=240 && u0<=247) return (u0-240)*262144 + (u1-128)*4096 + (u2-128)*64 + (u3-128);
    return -1;
}

std::string DoriaxWeb::toUTF8(wchar_t cp) {
    char ch[5] = {0x00};
    if(cp <= 0x7F) { 
        ch[0] = cp; 
    }
    else if(cp <= 0x7FF) { 
        ch[0] = (cp >> 6) + 192; 
        ch[1] = (cp & 63) + 128; 
    }
    else if(0xd800 <= cp && cp <= 0xdfff) {}
    else if(cp <= 0xFFFF) { 
        ch[0] = (cp >> 12) + 224; 
        ch[1]= ((cp >> 6) & 63) + 128; 
        ch[2]= (cp & 63) + 128; 
    }
    else if(cp <= 0x10FFFF) { 
        ch[0] = (cp >> 18) + 240; 
        ch[1] = ((cp >> 12) & 63) + 128; 
        ch[2] = ((cp >> 6) & 63) + 128; 
        ch[3]= (cp & 63) + 128; 
    }
    return std::string(ch);
}

// the key of a paste whose press the engine did not get
static int pasteKey = 0;

EM_BOOL DoriaxWeb::key_callback(int eventType, const EmscriptenKeyboardEvent *e, void *userData){
    std::string keyStorage;
    const char* key = e->key;
    if ((!key) || (!(*key))) {
        keyStorage = toUTF8(e->keyCode);
        key = keyStorage.c_str();
    }
    if (!(*key)) {
        keyStorage = toUTF8(e->which);
        key = keyStorage.c_str();
    }

    int modifiers = 0;
    if (e->ctrlKey) modifiers |= D_MODIFIER_CONTROL;
    if (e->shiftKey) modifiers |= D_MODIFIER_SHIFT;
    if (e->altKey)  modifiers |= D_MODIFIER_ALT;
    if (e->metaKey) modifiers |= D_MODIFIER_SUPER;

    int code = doriax_input(e->code);
    if (code==0){
        code = doriax_legacy_input(e->which);
    }
    if (code==0){
        code = doriax_legacy_input(e->keyCode);
    }

    // its field tells the text, phones give keys no code, and 229 is a key that an input method takes
    const bool hasKeyboard = doriax_web_has_keyboard();
    if (hasKeyboard && (code == 0 || e->keyCode == 229)) return 0;

    int skey=0;
    if ((!strcmp(key,"Tab"))||(*key=='\t')) skey=1;
    if ((!strcmp(key,"Backspace"))||(*key=='\b')) skey=2;
    if ((!strcmp(key,"Enter"))||(*key=='\r')) skey=4;
    if ((!strcmp(key,"Escape"))||(*key=='\x1b')) skey=8;

    if (eventType == EMSCRIPTEN_EVENT_KEYDOWN){
        resumeAudio();

        // the paste event that follows makes it, with the text
        // Command on a Mac, where Control pastes nothing
        static const bool apple = EM_ASM_INT({ return /Mac|iPhone|iPad|iPod/.test(navigator.platform) ? 1 : 0; }) != 0;
        const bool paste = (code == D_KEY_V && (apple ? e->metaKey : e->ctrlKey)) || (code == D_KEY_INSERT && e->shiftKey);
        if (paste){
            pasteKey = code;
            return 0;
        }
        // held on past Control, or its release never came, as on a Mac
        if (code == pasteKey) pasteKey = 0;

        // the browser would select or copy the page as well
        if (doriax::Engine::systemKeyDown(code, e->repeat, modifiers) && (e->ctrlKey || e->metaKey)) return 1;
        if (skey==1) doriax::Engine::systemCharInput('\t');
        if (skey==2 && (!hasKeyboard || keyboardText.empty())) doriax::Engine::systemCharInput('\b');
        if (skey==4) doriax::Engine::systemCharInput('\r');
        if (skey==8) doriax::Engine::systemCharInput('\x1b');

        // the game moves its caret, and the field ends there
        if (hasKeyboard && code >= D_KEY_DELETE && code <= D_KEY_END){
            syncKeyboardText();
            return 1;
        }

    }else if (eventType == EMSCRIPTEN_EVENT_KEYUP){
        // the press of a paste was left to the browser
        if (code == pasteKey){
            pasteKey = 0;
            return 0;
        }
        doriax::Engine::systemKeyUp(code, e->repeat, modifiers);

    }else if (eventType == EMSCRIPTEN_EVENT_KEYPRESS){
        wchar_t cp = toCodepoint(std::string(e->key));
        if (cp == 0) cp = e->which;
        if (cp == 0) cp = e->keyCode;

        if (skey == 0 && cp != 0 && !hasKeyboard){
            doriax::Engine::systemCharInput(cp);
        }
    }

    return 0;
}

EM_BOOL DoriaxWeb::blur_callback(int eventType, const EmscriptenFocusEvent *e, void *userData) {
    doriax::Engine::systemFocusLost();
    return 0;
}

EM_BOOL DoriaxWeb::mouse_callback(int eventType, const EmscriptenMouseEvent *e, void *userData) {

    EmscriptenPointerlockChangeEvent pointerLockStatus = {};
    emscripten_get_pointerlock_status(&pointerLockStatus);
    bool mouseLocked = pointerLockStatus.isActive;

    if (!mouseLocked){
        mousePosX = e->targetX * pixelRatio;
        mousePosY = e->targetY * pixelRatio;
    }else{
        mousePosX += e->movementX * pixelRatio;
        mousePosY += e->movementY * pixelRatio;
    }

    int modifiers = 0;
    if (e->ctrlKey) modifiers |= D_MODIFIER_CONTROL;
    if (e->shiftKey) modifiers |= D_MODIFIER_SHIFT;
    if (e->altKey) modifiers |= D_MODIFIER_ALT;
    if (e->metaKey) modifiers |= D_MODIFIER_SUPER;

    doriax::Engine::systemMouseMove((float)mousePosX, (float)mousePosY, modifiers);
    if (eventType == EMSCRIPTEN_EVENT_MOUSEDOWN && e->buttons != 0){
        startPress(e->clientX, e->clientY);
        doriax::Engine::systemMouseDown(doriax_mouse_button(e->button), (float)mousePosX, (float)mousePosY, modifiers);
    }
    if (eventType == EMSCRIPTEN_EVENT_MOUSEUP){
        doriax::Engine::systemMouseUp(doriax_mouse_button(e->button), (float)mousePosX, (float)mousePosY, modifiers);
        endPress();
    }
    if (eventType == EMSCRIPTEN_EVENT_MOUSEENTER){
        doriax::Engine::systemMouseEnter();
    }
    if (eventType == EMSCRIPTEN_EVENT_MOUSELEAVE){
        doriax::Engine::systemMouseLeave();
    }

    return 0;
}

EM_BOOL DoriaxWeb::wheel_callback(int eventType, const EmscriptenWheelEvent *e, void *userData) {
    // a notch of the wheel is 1, as on desktop: 100 pixels or 3 lines
    float scale;
    switch (e->deltaMode) {
        case DOM_DELTA_LINE: scale = -1.0f / 3.0f; break;
        case DOM_DELTA_PAGE: scale = -2.5f; break;
        default:             scale = -0.01f; break;
    }

    int modifiers = 0;
    if (e->mouse.ctrlKey) modifiers |= D_MODIFIER_CONTROL;
    if (e->mouse.shiftKey) modifiers |= D_MODIFIER_SHIFT;
    if (e->mouse.altKey) modifiers |= D_MODIFIER_ALT;
    if (e->mouse.metaKey) modifiers |= D_MODIFIER_SUPER;

    // up and right are positive, the page counts down and right
    const bool taken = doriax::Engine::systemMouseScroll(-scale * (float)e->deltaX, scale * (float)e->deltaY, modifiers);

    // or the page would scroll with the list
    return taken;
}

EM_BOOL DoriaxWeb::touch_callback(int emsc_type, const EmscriptenTouchEvent* emsc_event, void* user_data) {
    bool retval = true;

    // Emscripten lists every finger. isChanged is the one this event is about.
    // Ending a finger that is still held releases its button, so a jump tap stops a run.
    // Cancel is not a release: pointer-up can click the control under the finger.
    switch (emsc_type) {
        case EMSCRIPTEN_EVENT_TOUCHSTART:
            for (int i = 0; i < emsc_event->numTouches; i++) {
                const EmscriptenTouchPoint* src = &emsc_event->touches[i];
                if (!src->isChanged) continue;
                startPress(src->clientX, src->clientY);
                doriax::Engine::systemTouchStart((int)src->identifier, src->targetX * pixelRatio, src->targetY * pixelRatio);
            }
            break;
        case EMSCRIPTEN_EVENT_TOUCHMOVE:
            for (int i = 0; i < emsc_event->numTouches; i++) {
                const EmscriptenTouchPoint* src = &emsc_event->touches[i];
                if (!src->isChanged) continue;
                doriax::Engine::systemTouchMove((int)src->identifier, src->targetX * pixelRatio, src->targetY * pixelRatio);
            }
            break;
        case EMSCRIPTEN_EVENT_TOUCHEND:
            for (int i = 0; i < emsc_event->numTouches; i++) {
                const EmscriptenTouchPoint* src = &emsc_event->touches[i];
                if (!src->isChanged) continue;
                doriax::Engine::systemTouchEnd((int)src->identifier, src->targetX * pixelRatio, src->targetY * pixelRatio);
            }
            endPress();
            break;
        case EMSCRIPTEN_EVENT_TOUCHCANCEL: {
            keyboardWaits = false;
            pressing = false;
            bool anyHeld = false;
            for (int i = 0; i < emsc_event->numTouches; i++) {
                if (!emsc_event->touches[i].isChanged) {
                    anyHeld = true;
                    break;
                }
            }
            if (!anyHeld) {
                // Clear all touches before notifying listeners of each cancellation.
                doriax::Engine::systemTouchCancel();
            } else {
                for (int i = 0; i < emsc_event->numTouches; i++) {
                    const EmscriptenTouchPoint* src = &emsc_event->touches[i];
                    if (src->isChanged)
                        doriax::Engine::systemTouchCancel((int)src->identifier);
                }
            }
            break;
        }
        default:
            retval = false;
            break;
    }

  return retval;
}

EM_BOOL DoriaxWeb::webgl_context_callback(int emsc_type, const void* reserved, void* user_data) {
    switch (emsc_type) {
        case EMSCRIPTEN_EVENT_WEBGLCONTEXTLOST:     setPaused(PauseReason::CONTEXT_LOST, true); break;
        case EMSCRIPTEN_EVENT_WEBGLCONTEXTRESTORED: setPaused(PauseReason::CONTEXT_LOST, false); break;
        default:                                    break;
    }

    return 0;
}

EM_BOOL DoriaxWeb::visibility_callback(int eventType, const EmscriptenVisibilityChangeEvent *e, void *userData) {
    setPaused(PauseReason::HIDDEN, e->hidden);

    // no frame may come before the page closes
    if (e->hidden && syncWaitTime > 0)
        syncFileSystemNow();

    return 0;
}

int DoriaxWeb::doriax_mouse_button(int button){
    if (button == 0) return D_MOUSE_BUTTON_1;
    if (button == 2) return D_MOUSE_BUTTON_2;
    if (button == 1) return D_MOUSE_BUTTON_3;
    if (button == 3) return D_MOUSE_BUTTON_4;
    if (button == 4) return D_MOUSE_BUTTON_5;
    if (button == 5) return D_MOUSE_BUTTON_6;
    if (button == 6) return D_MOUSE_BUTTON_7;
    if (button == 7) return D_MOUSE_BUTTON_8;

    return -1;
}

//W3C standard gamepad mapping (buttons 6 and 7 are handled as trigger axes)
int DoriaxWeb::doriax_gamepad_button(int button){
    if (button == 0) return D_GAMEPAD_BUTTON_A;
    if (button == 1) return D_GAMEPAD_BUTTON_B;
    if (button == 2) return D_GAMEPAD_BUTTON_X;
    if (button == 3) return D_GAMEPAD_BUTTON_Y;
    if (button == 4) return D_GAMEPAD_BUTTON_LEFT_BUMPER;
    if (button == 5) return D_GAMEPAD_BUTTON_RIGHT_BUMPER;
    if (button == 8) return D_GAMEPAD_BUTTON_BACK;
    if (button == 9) return D_GAMEPAD_BUTTON_START;
    if (button == 10) return D_GAMEPAD_BUTTON_LEFT_THUMB;
    if (button == 11) return D_GAMEPAD_BUTTON_RIGHT_THUMB;
    if (button == 12) return D_GAMEPAD_BUTTON_DPAD_UP;
    if (button == 13) return D_GAMEPAD_BUTTON_DPAD_DOWN;
    if (button == 14) return D_GAMEPAD_BUTTON_DPAD_LEFT;
    if (button == 15) return D_GAMEPAD_BUTTON_DPAD_RIGHT;
    if (button == 16) return D_GAMEPAD_BUTTON_GUIDE;

    return -1;
}

int DoriaxWeb::doriax_input(const char code[32]){
    if (!strcmp(code,"Space")) return D_KEY_SPACE;
    if (!strcmp(code,"Quote")) return D_KEY_APOSTROPHE;  /* ' */
    if (!strcmp(code,"Comma")) return D_KEY_COMMA;  /* , */
    if (!strcmp(code,"Minus")) return D_KEY_MINUS;  /* - */
    if (!strcmp(code,"Period")) return D_KEY_PERIOD;  /* . */
    if (!strcmp(code,"Slash")) return D_KEY_SLASH;  /* / */
    if (!strcmp(code,"Digit0")) return D_KEY_0;
    if (!strcmp(code,"Digit1")) return D_KEY_1;
    if (!strcmp(code,"Digit2")) return D_KEY_2;
    if (!strcmp(code,"Digit3")) return D_KEY_3;
    if (!strcmp(code,"Digit4")) return D_KEY_4;
    if (!strcmp(code,"Digit5")) return D_KEY_5;
    if (!strcmp(code,"Digit6")) return D_KEY_6;
    if (!strcmp(code,"Digit7")) return D_KEY_7;
    if (!strcmp(code,"Digit8")) return D_KEY_8;
    if (!strcmp(code,"Digit9")) return D_KEY_9;
    if (!strcmp(code,"Semicolon")) return D_KEY_SEMICOLON; /* ; */
    if (!strcmp(code,"Equal")) return D_KEY_EQUAL;  /* = */
    if (!strcmp(code,"KeyA")) return D_KEY_A;
    if (!strcmp(code,"KeyB")) return D_KEY_B;
    if (!strcmp(code,"KeyC")) return D_KEY_C;
    if (!strcmp(code,"KeyD")) return D_KEY_D;
    if (!strcmp(code,"KeyE")) return D_KEY_E;
    if (!strcmp(code,"KeyF")) return D_KEY_F;
    if (!strcmp(code,"KeyG")) return D_KEY_G;
    if (!strcmp(code,"KeyH")) return D_KEY_H;
    if (!strcmp(code,"KeyI")) return D_KEY_I;
    if (!strcmp(code,"KeyJ")) return D_KEY_J;
    if (!strcmp(code,"KeyK")) return D_KEY_K;
    if (!strcmp(code,"KeyL")) return D_KEY_L;
    if (!strcmp(code,"KeyM")) return D_KEY_M;
    if (!strcmp(code,"KeyN")) return D_KEY_N;
    if (!strcmp(code,"KeyO")) return D_KEY_O;
    if (!strcmp(code,"KeyP")) return D_KEY_P;
    if (!strcmp(code,"KeyQ")) return D_KEY_Q;
    if (!strcmp(code,"KeyR")) return D_KEY_R;
    if (!strcmp(code,"KeyS")) return D_KEY_S;
    if (!strcmp(code,"KeyT")) return D_KEY_T;
    if (!strcmp(code,"KeyU")) return D_KEY_U;
    if (!strcmp(code,"KeyV")) return D_KEY_V;
    if (!strcmp(code,"KeyW")) return D_KEY_W;
    if (!strcmp(code,"KeyX")) return D_KEY_X;
    if (!strcmp(code,"KeyY")) return D_KEY_Y;
    if (!strcmp(code,"KeyZ")) return D_KEY_Z;
    if (!strcmp(code,"BracketLeft")) return D_KEY_LEFT_BRACKET; /* [ */
    if (!strcmp(code,"Backslash")) return D_KEY_BACKSLASH;  /* \ */
    if (!strcmp(code,"BracketRight")) return D_KEY_RIGHT_BRACKET;  /* ] */
    if (!strcmp(code,"Backquote")) return D_KEY_GRAVE_ACCENT; /* ` */

    if (!strcmp(code,"Escape")) return D_KEY_ESCAPE;
    if (!strcmp(code,"Enter")) return D_KEY_ENTER;
    if (!strcmp(code,"Tab")) return D_KEY_TAB;
    if (!strcmp(code,"Backspace")) return D_KEY_BACKSPACE;
    if (!strcmp(code,"Insert")) return D_KEY_INSERT;
    if (!strcmp(code,"Delete")) return D_KEY_DELETE;
    if (!strcmp(code,"ArrowRight")) return D_KEY_RIGHT;
    if (!strcmp(code,"ArrowLeft")) return D_KEY_LEFT;
    if (!strcmp(code,"ArrowDown")) return D_KEY_DOWN;
    if (!strcmp(code,"ArrowUp")) return D_KEY_UP;
    if (!strcmp(code,"PageUp")) return D_KEY_PAGE_UP;
    if (!strcmp(code,"PageDown")) return D_KEY_PAGE_DOWN;
    if (!strcmp(code,"Home")) return D_KEY_HOME;
    if (!strcmp(code,"End")) return D_KEY_END;
    if (!strcmp(code,"CapsLock")) return D_KEY_CAPS_LOCK;
    if (!strcmp(code,"ScrollLock")) return D_KEY_SCROLL_LOCK;
    if (!strcmp(code,"NumLock")) return D_KEY_NUM_LOCK;
    if (!strcmp(code,"PrintScreen")) return D_KEY_PRINT_SCREEN;
    if (!strcmp(code,"Pause")) return D_KEY_PAUSE;
    if (!strcmp(code,"F1")) return D_KEY_F1;
    if (!strcmp(code,"F2")) return D_KEY_F2;
    if (!strcmp(code,"F3")) return D_KEY_F3;
    if (!strcmp(code,"F4")) return D_KEY_F4;
    if (!strcmp(code,"F5")) return D_KEY_F5;
    if (!strcmp(code,"F6")) return D_KEY_F6;
    if (!strcmp(code,"F7")) return D_KEY_F7;
    if (!strcmp(code,"F8")) return D_KEY_F8;
    if (!strcmp(code,"F9")) return D_KEY_F9;
    if (!strcmp(code,"F10")) return D_KEY_F10;
    if (!strcmp(code,"F11")) return D_KEY_F11;
    if (!strcmp(code,"F12")) return D_KEY_F12;
    if (!strcmp(code,"Numpad0")) return D_KEY_KP_0;
    if (!strcmp(code,"Numpad1")) return D_KEY_KP_1;
    if (!strcmp(code,"Numpad2")) return D_KEY_KP_2;
    if (!strcmp(code,"Numpad3")) return D_KEY_KP_3;
    if (!strcmp(code,"Numpad4")) return D_KEY_KP_4;
    if (!strcmp(code,"Numpad5")) return D_KEY_KP_5;
    if (!strcmp(code,"Numpad6")) return D_KEY_KP_6;
    if (!strcmp(code,"Numpad7")) return D_KEY_KP_7;
    if (!strcmp(code,"Numpad8")) return D_KEY_KP_8;
    if (!strcmp(code,"Numpad9")) return D_KEY_KP_9;
    if (!strcmp(code,"NumpadDecimal")) return D_KEY_KP_DECIMAL;
    if (!strcmp(code,"NumpadDivide")) return D_KEY_KP_DIVIDE;
    if (!strcmp(code,"NumpadMultiply")) return D_KEY_KP_MULTIPLY;
    if (!strcmp(code,"NumpadSubtract")) return D_KEY_KP_SUBTRACT;
    if (!strcmp(code,"NumpadAdd")) return D_KEY_KP_ADD;
    if (!strcmp(code,"NumpadEnter")) return D_KEY_KP_ENTER;
    if (!strcmp(code,"NumpadEqual")) return D_KEY_KP_EQUAL;
    if (!strcmp(code,"ShiftLeft")) return D_KEY_LEFT_SHIFT;
    if (!strcmp(code,"ControlLeft")) return D_KEY_LEFT_CONTROL;
    if (!strcmp(code,"AltLeft")) return D_KEY_LEFT_ALT;
    if (!strcmp(code,"MetaLeft")) return D_KEY_LEFT_SUPER;
    if (!strcmp(code,"ShiftRight")) return D_KEY_RIGHT_SHIFT;
    if (!strcmp(code,"ControlRight")) return D_KEY_RIGHT_CONTROL;
    if (!strcmp(code,"AltRight")) return D_KEY_RIGHT_ALT;
    if (!strcmp(code,"MetaRight")) return D_KEY_RIGHT_SUPER;
    if (!strcmp(code,"ContextMenu")) return D_KEY_MENU;


    return 0;
}

int DoriaxWeb::doriax_legacy_input(int code){
    if (code==8) return D_KEY_BACKSPACE;
    if (code==9) return D_KEY_TAB;
    if (code==13) return D_KEY_ENTER;
    if (code==16) return D_KEY_LEFT_SHIFT;
    if (code==17) return D_KEY_LEFT_CONTROL;
    if (code==18) return D_KEY_LEFT_ALT;
    if (code==19) return D_KEY_PAUSE;
    if (code==20) return D_KEY_CAPS_LOCK;
    if (code==27) return D_KEY_ESCAPE;
    if (code==32) return D_KEY_SPACE;
    if (code==33) return D_KEY_PAGE_UP;
    if (code==34) return D_KEY_PAGE_DOWN;
    if (code==35) return D_KEY_END;
    if (code==36) return D_KEY_HOME;
    if (code==37) return D_KEY_LEFT;
    if (code==38) return D_KEY_UP;
    if (code==39) return D_KEY_RIGHT;
    if (code==40) return D_KEY_DOWN;
    if (code==45) return D_KEY_INSERT;
    if (code==46) return D_KEY_DELETE;
    if (code==48) return D_KEY_0;
    if (code==49) return D_KEY_1;
    if (code==50) return D_KEY_2;
    if (code==51) return D_KEY_3;
    if (code==52) return D_KEY_4;
    if (code==53) return D_KEY_5;
    if (code==54) return D_KEY_6;
    if (code==55) return D_KEY_7;
    if (code==56) return D_KEY_8;
    if (code==57) return D_KEY_9;

    if (code==65) return D_KEY_A;
    if (code==66) return D_KEY_B;
    if (code==67) return D_KEY_C;
    if (code==68) return D_KEY_D;
    if (code==69) return D_KEY_E;
    if (code==70) return D_KEY_F;
    if (code==71) return D_KEY_G;
    if (code==72) return D_KEY_H;
    if (code==73) return D_KEY_I;
    if (code==74) return D_KEY_J;
    if (code==75) return D_KEY_K;
    if (code==76) return D_KEY_L;
    if (code==77) return D_KEY_M;
    if (code==78) return D_KEY_N;
    if (code==79) return D_KEY_O;
    if (code==80) return D_KEY_P;
    if (code==81) return D_KEY_Q;
    if (code==82) return D_KEY_R;
    if (code==83) return D_KEY_S;
    if (code==84) return D_KEY_T;
    if (code==85) return D_KEY_U;
    if (code==86) return D_KEY_V;
    if (code==87) return D_KEY_W;
    if (code==88) return D_KEY_X;
    if (code==89) return D_KEY_Y;
    if (code==90) return D_KEY_Z;

    if (code==91) return D_KEY_LEFT_SUPER;
    if (code==92) return D_KEY_RIGHT_SUPER;
    if (code==93) return 0; //SELECT key
    if (code==96) return D_KEY_KP_0;
    if (code==97) return D_KEY_KP_1;
    if (code==98) return D_KEY_KP_2;
    if (code==99) return D_KEY_KP_3;
    if (code==100) return D_KEY_KP_4;
    if (code==101) return D_KEY_KP_5;
    if (code==102) return D_KEY_KP_6;
    if (code==103) return D_KEY_KP_7;
    if (code==104) return D_KEY_KP_8;
    if (code==105) return D_KEY_KP_9;
    if (code==106) return D_KEY_KP_MULTIPLY;
    if (code==107) return D_KEY_KP_ADD;
    if (code==109) return D_KEY_KP_SUBTRACT;
    if (code==110) return D_KEY_KP_DECIMAL;
    if (code==111) return D_KEY_KP_DIVIDE;
    if (code==112) return D_KEY_F1;
    if (code==113) return D_KEY_F2;
    if (code==114) return D_KEY_F3;
    if (code==115) return D_KEY_F4;
    if (code==116) return D_KEY_F5;
    if (code==117) return D_KEY_F6;
    if (code==118) return D_KEY_F7;
    if (code==119) return D_KEY_F8;
    if (code==120) return D_KEY_F9;
    if (code==121) return D_KEY_F10;
    if (code==122) return D_KEY_F11;
    if (code==123) return D_KEY_F12;
    if (code==144) return D_KEY_NUM_LOCK;
    if (code==145) return D_KEY_SCROLL_LOCK;
    if (code==186) return D_KEY_SEMICOLON;
    if (code==187) return D_KEY_EQUAL;
    if (code==188) return D_KEY_COMMA;
    if (code==189) return D_KEY_MINUS;
    if (code==190) return D_KEY_PERIOD;
    if (code==191) return D_KEY_SLASH;
    if (code==192) return D_KEY_GRAVE_ACCENT;
    if (code==219) return D_KEY_LEFT_BRACKET;
    if (code==220) return D_KEY_BACKSLASH;
    if (code==222) return D_KEY_APOSTROPHE;

    return 0;
}

// Pages of one site share localStorage, so keys are prefixed. Older builds' bare keys are still read.
std::string DoriaxWeb::getStringForKey(const char *key, const std::string& defaultValue){
    char* value = (char*)EM_ASM_INT({
        var key = UTF8ToString($0);
        var val = Module.doriaxStorage.getItem(UTF8ToString($1) + '/' + key);
        if (val === null) val = Module.doriaxStorage.getItem(key);
        if (val) {
            var len = lengthBytesUTF8(val)+1;
            var buf = _malloc(len);
            stringToUTF8(val, buf, len);
            return buf;
        }
        return null;
    }, key, DORIAX_STORAGE_ID);

    if (value){
        std::string strValue = value;
        free(value); //Each call to _malloc() must be paired with free() or heap memory will leak
        return strValue;
    }

    return defaultValue;
}

void DoriaxWeb::setStringForKey(const char* key, const std::string& value){
    EM_ASM_ARGS({
        var key = UTF8ToString($0);
        var value = UTF8ToString($1);
        try {
            Module.doriaxStorage.setItem(UTF8ToString($2) + '/' + key, value);
        } catch (e) {
            console.warn('Failed to save ' + key + ': ' + e);
        }
    }, key, value.c_str(), DORIAX_STORAGE_ID);
}

void DoriaxWeb::removeKey(const char *key){
    // A bare key may be another game's, so an empty value hides it instead
    EM_ASM_ARGS({
        var key = UTF8ToString($0);
        var own = UTF8ToString($1) + '/' + key;
        if (Module.doriaxStorage.getItem(key) === null) Module.doriaxStorage.removeItem(own);
        else Module.doriaxStorage.setItem(own, "");
    }, key, DORIAX_STORAGE_ID);
}

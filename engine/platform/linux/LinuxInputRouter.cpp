// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "LinuxInputRouter.h"

#include "KeyCodesLinux.h"
#include "WindowLinux.h"

#include "Engine.h"
#include "util/StringUtils.h"

// XLookupKeysym is declared here, not in Xlib.h
#include <X11/Xutil.h>

using namespace doriax;

void LinuxInputRouter::setMousePosition(double x, double y) {
    mousePosX = x;
    mousePosY = y;
}

void LinuxInputRouter::handleKey(XKeyEvent& event, bool pressed, bool composed) {
    const unsigned int keycode = event.keycode & 0xff;

    // An input method sends back the keys it has no use for, with their time:
    // nothing new is as old as the last one it took
    Time& lastTaken = pressed ? keyPressTime[keycode] : keyReleaseTime[keycode];
    const bool sentBack = !composed && event.time <= lastTaken;
    if (composed) lastTaken = event.time;

    // Level-0 keysym keeps a key on its printed position, and where a layout
    // spells none the position it sits in answers for it
    const KeySym symbol = XLookupKeysym(&event, 0);
    int key = linuxKeyFromSym(symbol);
    if (key == D_KEY_UNKNOWN) key = linuxKeycodeTable(event.display)[keycode];
    const int mods = linuxKeyModifiers(event.state);

    // handleEvent swallows the release half of a repeat pair, so a press
    // arriving while the key is still held is a repeat.
    const bool repeat = pressed && keyHeld[keycode];
    if (!sentBack) keyHeld[keycode] = pressed;

    if (key != D_KEY_UNKNOWN && !sentBack) {
        if (pressed) Engine::systemKeyDown(key, repeat, mods);
        else Engine::systemKeyUp(key, false, mods);
    }

    if (!pressed || composed) return;

    bool hadInvalid = false;
    for (uint32_t codepoint : StringUtils::decodeUtf8ToCodepoints(WindowLinux::getKeyText(event), hadInvalid)) {
        if ((codepoint >= 32 && codepoint != 0x7f) || codepoint == '\t' ||
            codepoint == '\b' || codepoint == '\r' || codepoint == 0x1b)
            Engine::systemCharInput(codepoint);
    }
}

bool LinuxInputRouter::handleEvent(XEvent& event, bool composed) {
    Display* display = WindowLinux::display();

    switch (event.type) {
        case KeyPress:
            handleKey(event.xkey, true, composed);
            return true;

        case KeyRelease: {
            // X11 sends a press/release pair for auto-repeat; drop the release
            // half so the engine sees a held key.
            if (display && XPending(display)) {
                XEvent next{};
                XPeekEvent(display, &next);
                if (next.type == KeyPress &&
                    next.xkey.keycode == event.xkey.keycode &&
                    next.xkey.time - event.xkey.time < 20) {
                    // It comes back too
                    if (composed) keyReleaseTime[event.xkey.keycode & 0xff] = event.xkey.time;
                    return true;
                }
            }
            handleKey(event.xkey, false, composed);
            return true;
        }

        case MotionNotify: {
            const int mods = linuxKeyModifiers(event.xmotion.state);
            if (WindowLinux::isRelativeMouse()) {
                const int dx = event.xmotion.x - WindowLinux::lastWarpX();
                const int dy = event.xmotion.y - WindowLinux::lastWarpY();
                if (dx == 0 && dy == 0) return true; // our own warp
                mousePosX += dx;
                mousePosY += dy;
                WindowLinux::centerPointer();
            } else {
                mousePosX = event.xmotion.x;
                mousePosY = event.xmotion.y;
            }
            Engine::systemMouseMove(float(mousePosX), float(mousePosY), mods);
            return true;
        }

        case ButtonPress:
        case ButtonRelease: {
            const bool pressed = event.type == ButtonPress;
            const int mods = linuxKeyModifiers(event.xbutton.state);
            const unsigned int button = event.xbutton.button;

            // X11 reports the wheel as buttons 4-7
            if (button >= Button4 && button <= 7) {
                if (!pressed) return true;
                const float x = (button == 6) ? -1.0f : (button == 7) ? 1.0f : 0.0f;
                const float y = (button == Button4) ? 1.0f
                              : (button == Button5) ? -1.0f : 0.0f;
                Engine::systemMouseScroll(x, y, mods);
                return true;
            }

            if (!WindowLinux::isRelativeMouse()) {
                mousePosX = event.xbutton.x;
                mousePosY = event.xbutton.y;
            }
            int engineButton = D_MOUSE_BUTTON_LEFT;
            if (button == Button2) engineButton = D_MOUSE_BUTTON_MIDDLE;
            else if (button == Button3) engineButton = D_MOUSE_BUTTON_RIGHT;
            else if (button > 7) engineButton = int(button) - 8 + D_MOUSE_BUTTON_4;

            if (pressed)
                Engine::systemMouseDown(engineButton, float(mousePosX),
                                        float(mousePosY), mods);
            else
                Engine::systemMouseUp(engineButton, float(mousePosX),
                                      float(mousePosY), mods);
            return true;
        }

        case EnterNotify:
            Engine::systemMouseEnter();
            return true;

        case LeaveNotify:
            Engine::systemMouseLeave();
            return true;

        default:
            return false;
    }
}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "WindowLinux.h"

#include "util/StringUtils.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>

#include <poll.h>

#include <chrono>
#include <clocale>
#include <cstdio>
#include <cstring>

using namespace doriax;

namespace {

    // _NET_WM_STATE client message actions
    constexpr long NET_WM_STATE_REMOVE = 0;
    constexpr long NET_WM_STATE_ADD = 1;

    constexpr int CURSOR_TYPE_COUNT =
        static_cast<int>(CursorType::NOT_ALLOWED) + 1;

    Display* gDisplay = nullptr;
    bool gOwnsDisplay = false;
    int gScreen = 0;
    Window gRoot = 0;
    Window gWindow = 0;
    Colormap gColormap = 0;
    bool gOwnsWindow = false;

    Atom gWmProtocols = None;
    Atom gWmDeleteWindow = None;
    Atom gWmState = None;
    Atom gWmStateFullscreen = None;
    Atom gWmStateMaximizedVert = None;
    Atom gWmStateMaximizedHorz = None;
    Atom gWmStateHidden = None;
    Atom gNetWmName = None;
    Atom gUtf8String = None;
    Atom gClipboard = None;
    Atom gClipboardTargets = None;
    Atom gClipboardProperty = None;
    Atom gClipboardIncr = None;

    std::string gClipboardText;
    // Holds the clipboard, as scripts start before the game has its window
    Window gClipboardWindow = None;

    // Composes dead keys and the letters of other scripts
    XIM gInputMethod = nullptr;
    XIC gInputContext = nullptr;

    std::function<void(int, int)> gResizeCallback;
    int gWidth = 0;
    int gHeight = 0;
    bool gResizable = true;
    bool gFullscreen = false;

    Cursor gInvisibleCursor = None;
    // XCreateFontCursor allocates a server-side resource, so the shapes are
    // created once and reused rather than per setMouseCursor call.
    Cursor gShapeCursors[CURSOR_TYPE_COUNT]{};
    Cursor gCurrentCursor = None;
    bool gCursorHidden = false;
    bool gRelativeMouse = false;
    bool gPointerGrabbed = false;
    int gLastWarpX = 0;
    int gLastWarpY = 0;
    bool gHasSavedPointer = false;
    int gSavedPointerX = 0;
    int gSavedPointerY = 0;

    void internAtoms() {
        gWmProtocols = XInternAtom(gDisplay, "WM_PROTOCOLS", False);
        gWmDeleteWindow = XInternAtom(gDisplay, "WM_DELETE_WINDOW", False);
        gWmState = XInternAtom(gDisplay, "_NET_WM_STATE", False);
        gWmStateFullscreen = XInternAtom(gDisplay, "_NET_WM_STATE_FULLSCREEN", False);
        gWmStateMaximizedVert = XInternAtom(gDisplay, "_NET_WM_STATE_MAXIMIZED_VERT", False);
        gWmStateMaximizedHorz = XInternAtom(gDisplay, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
        gWmStateHidden = XInternAtom(gDisplay, "_NET_WM_STATE_HIDDEN", False);
        gNetWmName = XInternAtom(gDisplay, "_NET_WM_NAME", False);
        gUtf8String = XInternAtom(gDisplay, "UTF8_STRING", False);
        gClipboard = XInternAtom(gDisplay, "CLIPBOARD", False);
        gClipboardTargets = XInternAtom(gDisplay, "TARGETS", False);
        gClipboardProperty = XInternAtom(gDisplay, "DORIAX_CLIPBOARD", False);
        gClipboardIncr = XInternAtom(gDisplay, "INCR", False);
    }

    bool openClipboardWindow() {
        if (gClipboardWindow) return true;
        if (!WindowLinux::openDisplay()) return false;
        gClipboardWindow = XCreateSimpleWindow(gDisplay, gRoot, 0, 0, 1, 1, 0, 0, 0);
        XSelectInput(gDisplay, gClipboardWindow, PropertyChangeMask);
        return true;
    }

    // the other events stay in the queue
    bool waitClipboardEvent(int type, XEvent& event) {
        const auto start = std::chrono::steady_clock::now();
        while (!XCheckTypedWindowEvent(gDisplay, gClipboardWindow, type, &event)) {
            if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(500))
                return false;
            pollfd connection{ConnectionNumber(gDisplay), POLLIN, 0};
            poll(&connection, 1, 10);
        }
        return true;
    }

    // Takes the property the owner wrote, false when it is not bytes
    bool takeClipboardProperty(std::string& text, Atom& type) {
        int format = 0;
        unsigned long count = 0;
        unsigned long remaining = 0;
        unsigned char* data = nullptr;
        XGetWindowProperty(gDisplay, gClipboardWindow, gClipboardProperty, 0, 0x1fffffff, True,
                           AnyPropertyType, &type, &format, &count, &remaining, &data);
        const bool bytes = data && format == 8;
        if (bytes) text.append(reinterpret_cast<char*>(data), count);
        if (data) XFree(data);
        return bytes;
    }

    bool readSelection(Atom target, std::string& text) {
        text.clear();
        XDeleteProperty(gDisplay, gClipboardWindow, gClipboardProperty);
        XConvertSelection(gDisplay, gClipboard, target, gClipboardProperty, gClipboardWindow, CurrentTime);

        XEvent event{};
        if (!waitClipboardEvent(SelectionNotify, event) || event.xselection.property == None)
            return false;

        Atom type = None;
        if (takeClipboardProperty(text, type)) return true;
        if (type != gClipboardIncr) return false;

        // A long text comes in parts, each after the last was taken
        while (waitClipboardEvent(PropertyNotify, event)) {
            if (event.xproperty.atom != gClipboardProperty || event.xproperty.state != PropertyNewValue)
                continue;
            const size_t size = text.size();
            type = None;
            takeClipboardProperty(text, type);
            // None is the notice of a part already taken, an empty part the end
            if (type != None && text.size() == size) return true;
        }
        return false;
    }

    int ignoreError(Display*, XErrorEvent*) {
        return 0;
    }

    // Its program ended, the server side is gone already
    void forgetInputMethod(XIM, XPointer, XPointer) {
        gInputMethod = nullptr;
        gInputContext = nullptr;
    }

    void openInputMethod() {
        // Only the input method reads the player's locale
        const char* current = std::setlocale(LC_CTYPE, nullptr);
        const std::string locale = current ? current : "C";
        if (!std::setlocale(LC_CTYPE, "")) std::setlocale(LC_CTYPE, "C.UTF-8");

        XSetLocaleModifiers("");
        gInputMethod = XOpenIM(gDisplay, nullptr, nullptr, nullptr);
        if (!gInputMethod) {
            // The one of XMODIFIERS is not running, Xlib has its own
            XSetLocaleModifiers("@im=none");
            gInputMethod = XOpenIM(gDisplay, nullptr, nullptr, nullptr);
        }
        if (gInputMethod) {
            XIMCallback destroyed{nullptr, forgetInputMethod};
            XSetIMValues(gInputMethod, XNDestroyCallback, &destroyed, nullptr);
            gInputContext = XCreateIC(gInputMethod,
                XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                XNClientWindow, gWindow, XNFocusWindow, gWindow, nullptr);
        }

        std::setlocale(LC_CTYPE, locale.c_str());
    }

    // A 1x1 transparent pixmap is the portable way to hide the X cursor
    void createInvisibleCursor() {
        if (gInvisibleCursor != None || !gDisplay || !gWindow) return;
        static char noData[] = {0, 0, 0, 0, 0, 0, 0, 0};
        XColor black{};
        Pixmap pixmap = XCreateBitmapFromData(gDisplay, gWindow, noData, 8, 8);
        gInvisibleCursor = XCreatePixmapCursor(gDisplay, pixmap, pixmap,
                                               &black, &black, 0, 0);
        XFreePixmap(gDisplay, pixmap);
    }

    void sendWmState(long action, Atom first, Atom second) {
        if (!gDisplay || !gWindow) return;
        XEvent event{};
        event.type = ClientMessage;
        event.xclient.window = gWindow;
        event.xclient.message_type = gWmState;
        event.xclient.format = 32;
        event.xclient.data.l[0] = action;
        event.xclient.data.l[1] = static_cast<long>(first);
        event.xclient.data.l[2] = static_cast<long>(second);
        event.xclient.data.l[3] = 1; // normal application
        XSendEvent(gDisplay, gRoot, False,
                   SubstructureNotifyMask | SubstructureRedirectMask, &event);
        XFlush(gDisplay);
    }

    bool hasWmState(Atom first, Atom second) {
        if (!gDisplay || !gWindow) return false;

        Atom actualType = None;
        int actualFormat = 0;
        unsigned long count = 0;
        unsigned long bytesAfter = 0;
        unsigned char* data = nullptr;
        bool hasFirst = false;
        bool hasSecond = second == None;

        if (XGetWindowProperty(gDisplay, gWindow, gWmState, 0, 32, False, XA_ATOM,
                               &actualType, &actualFormat, &count, &bytesAfter,
                               &data) == Success && data) {
            Atom* states = reinterpret_cast<Atom*>(data);
            for (unsigned long i = 0; i < count; ++i) {
                if (states[i] == first) hasFirst = true;
                if (states[i] == second) hasSecond = true;
            }
            XFree(data);
        }
        return hasFirst && hasSecond;
    }

    void applySizeHints(int width, int height) {
        XSizeHints* hints = XAllocSizeHints();
        if (!hints) return;
        if (gResizable) {
            hints->flags = 0;
        } else {
            // Pinning min and max to one size is how X11 refuses a resize
            hints->flags = PMinSize | PMaxSize;
            hints->min_width = hints->max_width = width;
            hints->min_height = hints->max_height = height;
        }
        XSetWMNormalHints(gDisplay, gWindow, hints);
        XFree(hints);
    }

    unsigned int cursorShape(CursorType type) {
        switch (type) {
            case CursorType::ARROW:         return XC_left_ptr;
            case CursorType::IBEAM:         return XC_xterm;
            case CursorType::CROSSHAIR:     return XC_crosshair;
            case CursorType::POINTING_HAND: return XC_hand2;
            case CursorType::RESIZE_EW:     return XC_sb_h_double_arrow;
            case CursorType::RESIZE_NS:     return XC_sb_v_double_arrow;
            case CursorType::RESIZE_NWSE:   return XC_bottom_right_corner;
            case CursorType::RESIZE_NESW:   return XC_bottom_left_corner;
            case CursorType::RESIZE_ALL:    return XC_fleur;
            case CursorType::NOT_ALLOWED:   return XC_X_cursor;
        }
        return XC_left_ptr;
    }

}

bool WindowLinux::openDisplay() {
    if (gDisplay) return true;

    // Mesa Vulkan WSI threads share this connection; libX11 < 1.8 needs it
    XInitThreads();

    gDisplay = XOpenDisplay(nullptr);
    if (!gDisplay) {
        std::fprintf(stderr, "Error: Could not open the X display. "
                     "Set DISPLAY or install/enable XWayland.\n");
        return false;
    }
    gOwnsDisplay = true;
    gScreen = DefaultScreen(gDisplay);
    gRoot = RootWindow(gDisplay, gScreen);
    internAtoms();
    return true;
}

bool WindowLinux::create(const WindowLinuxConfig& config) {
    if (!gDisplay || !config.visual) return false;

    gWidth = config.width;
    gHeight = config.height;
    gResizable = config.resizable;

    gColormap = XCreateColormap(gDisplay, gRoot, config.visual, AllocNone);

    XSetWindowAttributes attributes{};
    attributes.colormap = gColormap;
    attributes.background_pixmap = None;
    // border_pixel is required whenever the visual differs from the root's
    attributes.border_pixel = 0;
    attributes.event_mask =
        StructureNotifyMask | PropertyChangeMask | ExposureMask | FocusChangeMask |
        KeyPressMask | KeyReleaseMask |
        ButtonPressMask | ButtonReleaseMask |
        PointerMotionMask | EnterWindowMask | LeaveWindowMask;

    gWindow = XCreateWindow(
        gDisplay, gRoot, 0, 0,
        static_cast<unsigned int>(config.width),
        static_cast<unsigned int>(config.height), 0,
        config.depth, InputOutput, config.visual,
        CWColormap | CWBackPixmap | CWBorderPixel | CWEventMask, &attributes);
    if (!gWindow) {
        std::fprintf(stderr, "Error: Could not create the X window.\n");
        return false;
    }
    gOwnsWindow = true;

    XSetWMProtocols(gDisplay, gWindow, &gWmDeleteWindow, 1);
    setTitle(config.title);
    if (!config.icon.empty()) {
        XChangeProperty(gDisplay, gWindow, XInternAtom(gDisplay, "_NET_WM_ICON", False),
                        XA_CARDINAL, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(config.icon.data()),
                        static_cast<int>(config.icon.size()));
    }

    XClassHint* classHint = XAllocClassHint();
    if (classHint) {
        classHint->res_name = const_cast<char*>(config.appId.c_str());
        classHint->res_class = const_cast<char*>(config.appId.c_str());
        XSetClassHint(gDisplay, gWindow, classHint);
        XFree(classHint);
    }

    if (!gResizable) applySizeHints(config.width, config.height);

    openInputMethod();
    createInvisibleCursor();
    return true;
}

void WindowLinux::adopt(Display* display, int screen, Window window) {
    gDisplay = display;
    gOwnsDisplay = false;
    gScreen = screen;
    gRoot = RootWindow(display, screen);
    gWindow = window;
    gOwnsWindow = false;
    internAtoms();
    createInvisibleCursor();
}

void WindowLinux::destroy() {
    if (!gDisplay) return;

    if (gPointerGrabbed) {
        XUngrabPointer(gDisplay, CurrentTime);
        gPointerGrabbed = false;
    }
    for (Cursor& cursor : gShapeCursors) {
        if (cursor != None) XFreeCursor(gDisplay, cursor);
        cursor = None;
    }
    if (gInvisibleCursor != None) {
        XFreeCursor(gDisplay, gInvisibleCursor);
        gInvisibleCursor = None;
    }
    if (gInputContext) XDestroyIC(gInputContext);
    if (gInputMethod) XCloseIM(gInputMethod);
    gInputContext = nullptr;
    gInputMethod = nullptr;
    if (gClipboardWindow) XDestroyWindow(gDisplay, gClipboardWindow);
    gClipboardWindow = None;
    if (gOwnsWindow && gWindow) XDestroyWindow(gDisplay, gWindow);
    if (gOwnsWindow && gColormap) XFreeColormap(gDisplay, gColormap);
    if (gOwnsDisplay) XCloseDisplay(gDisplay);

    gDisplay = nullptr;
    gWindow = 0;
    gColormap = 0;
    gOwnsWindow = gOwnsDisplay = false;
    gResizeCallback = nullptr;
    gWidth = gHeight = 0;
    gRelativeMouse = false;
    gHasSavedPointer = false;
    gCursorHidden = false;
    gCurrentCursor = None;
    gFullscreen = false;
}

Display* WindowLinux::display() { return gDisplay; }
int WindowLinux::screen() { return gScreen; }
Window WindowLinux::handle() { return gWindow; }

void WindowLinux::show() {
    if (!gDisplay || !gWindow) return;
    XMapWindow(gDisplay, gWindow);
    XFlush(gDisplay);
}

int WindowLinux::getWidth() { return gWidth; }
int WindowLinux::getHeight() { return gHeight; }

void WindowLinux::updateSize(int width, int height) {
    if (width == gWidth && height == gHeight) return;
    gWidth = width;
    gHeight = height;
    if (gResizeCallback) gResizeCallback(width, height);
}

void WindowLinux::setResizeCallback(std::function<void(int, int)> callback) {
    gResizeCallback = std::move(callback);
}

bool WindowLinux::isFullscreen() {
    return gFullscreen;
}

void WindowLinux::requestFullscreen() {
    if (gFullscreen) return;
    sendWmState(NET_WM_STATE_ADD, gWmStateFullscreen, None);
    gFullscreen = true;
}

void WindowLinux::exitFullscreen() {
    if (!gFullscreen) return;
    sendWmState(NET_WM_STATE_REMOVE, gWmStateFullscreen, None);
    gFullscreen = false;
}

bool WindowLinux::isMaximized() {
    return hasWmState(gWmStateMaximizedVert, gWmStateMaximizedHorz);
}

bool WindowLinux::isMinimized() {
    return hasWmState(gWmStateHidden, None);
}

bool WindowLinux::isStateEvent(const XEvent& event) {
    return event.type == PropertyNotify && event.xproperty.atom == gWmState;
}

void WindowLinux::maximize() {
    sendWmState(NET_WM_STATE_ADD, gWmStateMaximizedVert, gWmStateMaximizedHorz);
}

void WindowLinux::restore() {
    sendWmState(NET_WM_STATE_REMOVE, gWmStateMaximizedVert, gWmStateMaximizedHorz);
}

void WindowLinux::setSize(int width, int height) {
    if (width < 1 || height < 1 || !gDisplay || !gWindow) return;

    // In fullscreen the display mode stays; this resizes the window that
    // exitFullscreen restores.
    if (gFullscreen) {
        gWidth = width;
        gHeight = height;
        return;
    }

    if (!gResizable) applySizeHints(width, height);
    XResizeWindow(gDisplay, gWindow, static_cast<unsigned int>(width),
                  static_cast<unsigned int>(height));
    XFlush(gDisplay);
}

bool WindowLinux::isResizable() {
    return gResizable;
}

void WindowLinux::setResizable(bool resizable) {
    if (!gDisplay || !gWindow) return;
    gResizable = resizable;

    int width = gWidth;
    int height = gHeight;
    if (!resizable) {
        XWindowAttributes attributes{};
        XGetWindowAttributes(gDisplay, gWindow, &attributes);
        width = attributes.width;
        height = attributes.height;
    }
    applySizeHints(width, height);
    XFlush(gDisplay);
}

void WindowLinux::setTitle(const std::string& title) {
    if (!gDisplay || !gWindow) return;
    XStoreName(gDisplay, gWindow, title.c_str());
    // _NET_WM_NAME is the UTF-8 title modern desktops actually read
    XChangeProperty(gDisplay, gWindow, gNetWmName, gUtf8String, 8, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(title.c_str()),
                    static_cast<int>(title.size()));
    XFlush(gDisplay);
}

void WindowLinux::setClipboardText(const std::string& text) {
    if (!openClipboardWindow()) return;
    gClipboardText = text;
    XSetSelectionOwner(gDisplay, gClipboard, gClipboardWindow, CurrentTime);
    XFlush(gDisplay);
}

std::string WindowLinux::getClipboardText() {
    if (!openClipboardWindow()) return "";
    if (XGetSelectionOwner(gDisplay, gClipboard) == gClipboardWindow) return gClipboardText;

    std::string text;
    if (readSelection(gUtf8String, text)) return text;
    // An old program has only Latin-1
    if (!readSelection(XA_STRING, text)) return "";
    std::string utf8;
    for (unsigned char c : text) utf8 += StringUtils::toUTF8(c);
    return utf8;
}

bool WindowLinux::handleClipboardEvent(const XEvent& event) {
    if (event.type == SelectionClear) {
        gClipboardText.clear();
        return true;
    }
    if (event.type != SelectionRequest) return false;

    const XSelectionRequestEvent& request = event.xselectionrequest;
    XEvent reply{};
    reply.xselection.type = SelectionNotify;
    reply.xselection.requestor = request.requestor;
    reply.xselection.selection = request.selection;
    reply.xselection.target = request.target;
    reply.xselection.time = request.time;

    // The window that asked can be gone by now, which is an error to Xlib
    XSync(gDisplay, False);
    const XErrorHandler handler = XSetErrorHandler(ignoreError);

    const Atom property = request.property == None ? request.target : request.property;
    if (request.target == gClipboardTargets) {
        Atom targets[] = {gClipboardTargets, gUtf8String, XA_STRING};
        XChangeProperty(gDisplay, request.requestor, property, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<unsigned char*>(targets), 3);
        reply.xselection.property = property;
    } else if (request.target == gUtf8String || request.target == XA_STRING) {
        std::string text = gClipboardText;
        if (request.target == XA_STRING) {
            // Latin-1
            text.clear();
            bool hadInvalid = false;
            for (uint32_t codepoint : StringUtils::decodeUtf8ToCodepoints(gClipboardText, hadInvalid))
                text += codepoint < 256 ? static_cast<char>(codepoint) : '?';
        }
        XChangeProperty(gDisplay, request.requestor, property, request.target, 8, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(text.data()), static_cast<int>(text.size()));
        reply.xselection.property = property;
    }
    XSendEvent(gDisplay, request.requestor, False, NoEventMask, &reply);
    XSync(gDisplay, False);
    XSetErrorHandler(handler);
    return true;
}

void WindowLinux::setTextInputFocus(bool focused) {
    if (!gInputContext) return;
    if (focused) XSetICFocus(gInputContext);
    else XUnsetICFocus(gInputContext);
}

std::string WindowLinux::getKeyText(XKeyEvent& event) {
    std::string text(64, '\0');
    if (!gInputContext) {
        // Latin-1
        const int length = XLookupString(&event, &text[0], static_cast<int>(text.size()), nullptr, nullptr);
        std::string utf8;
        for (int i = 0; i < length; ++i)
            utf8 += StringUtils::toUTF8(static_cast<unsigned char>(text[i]));
        return utf8;
    }

    Status status = 0;
    int length = Xutf8LookupString(gInputContext, &event, &text[0], static_cast<int>(text.size()), nullptr, &status);
    if (status == XBufferOverflow) {
        // A whole sentence of an input method
        text.resize(static_cast<size_t>(length));
        length = Xutf8LookupString(gInputContext, &event, &text[0], length, nullptr, &status);
    }
    text.resize(status == XLookupChars || status == XLookupBoth ? static_cast<size_t>(length) : 0);
    return text;
}

void WindowLinux::quit() {
    if (!gDisplay || !gWindow) return;
    XEvent event{};
    event.type = ClientMessage;
    event.xclient.window = gWindow;
    event.xclient.message_type = gWmProtocols;
    event.xclient.format = 32;
    event.xclient.data.l[0] = static_cast<long>(gWmDeleteWindow);
    event.xclient.data.l[1] = CurrentTime;
    XSendEvent(gDisplay, gWindow, False, NoEventMask, &event);
    XFlush(gDisplay);
}

bool WindowLinux::isCloseEvent(const XEvent& event) {
    return event.type == ClientMessage &&
           event.xclient.message_type == gWmProtocols &&
           static_cast<Atom>(event.xclient.data.l[0]) == gWmDeleteWindow;
}

Cursor WindowLinux::invisibleCursor() {
    return gInvisibleCursor;
}

void WindowLinux::setMouseCursor(CursorType type) {
    if (!gDisplay || !gWindow) return;

    const int index = static_cast<int>(type);
    if (index < 0 || index >= CURSOR_TYPE_COUNT) return;
    if (gShapeCursors[index] == None)
        gShapeCursors[index] = XCreateFontCursor(gDisplay, cursorShape(type));
    if (gShapeCursors[index] == None) return;

    gCurrentCursor = gShapeCursors[index];
    // A hidden pointer keeps the invisible cursor until the mode changes
    if (!gCursorHidden) {
        XDefineCursor(gDisplay, gWindow, gCurrentCursor);
        XFlush(gDisplay);
    }
}

void WindowLinux::setMouseMode(MouseMode mode) {
    if (gCurrentCursor == None) setMouseCursor(CursorType::ARROW);

    switch (mode) {
        case MouseMode::NORMAL:
            setPointer(false, false, gCurrentCursor);
            break;
        case MouseMode::HIDDEN:
            setPointer(false, false, gInvisibleCursor);
            break;
        case MouseMode::CAPTURED:
            setPointer(true, true, gInvisibleCursor);
            centerPointer();
            break;
        case MouseMode::CONFINED:
            setPointer(false, true, gCurrentCursor);
            break;
    }
}

void WindowLinux::setMousePosition(float x, float y) {
    if (!gDisplay || !gWindow) return;
    gLastWarpX = static_cast<int>(x);
    gLastWarpY = static_cast<int>(y);
    XWarpPointer(gDisplay, None, gWindow, 0, 0, 0, 0, gLastWarpX, gLastWarpY);
    XFlush(gDisplay);
}

void WindowLinux::setPointer(bool relative, bool confined, Cursor cursor) {
    if (!gDisplay || !gWindow) return;

    // Relative mode warps the pointer away, so remember where it was
    if (relative && !gHasSavedPointer) {
        Window root = None;
        Window child = None;
        int rootX = 0, rootY = 0, winX = 0, winY = 0;
        unsigned int mask = 0;
        if (XQueryPointer(gDisplay, gWindow, &root, &child, &rootX, &rootY, &winX, &winY, &mask)) {
            gSavedPointerX = winX;
            gSavedPointerY = winY;
            gHasSavedPointer = true;
        }
    }

    if (gPointerGrabbed) {
        XUngrabPointer(gDisplay, CurrentTime);
        gPointerGrabbed = false;
    }
    gRelativeMouse = false;

    if (relative || confined) {
        // relative motion over other editor windows comes here too
        const int result = XGrabPointer(
            gDisplay, gWindow, relative ? False : True,
            PointerMotionMask | ButtonPressMask | ButtonReleaseMask,
            GrabModeAsync, GrabModeAsync,
            confined ? gWindow : None, cursor, CurrentTime);
        gPointerGrabbed = result == GrabSuccess;
        // Relative motion is measured against our own warp, so it only means
        // anything while the grab holds
        gRelativeMouse = relative && gPointerGrabbed;
    }

    gCursorHidden = cursor != None && cursor == gInvisibleCursor;
    if (cursor != None) XDefineCursor(gDisplay, gWindow, cursor);
    else XUndefineCursor(gDisplay, gWindow);
    XFlush(gDisplay);

    if (!relative && gHasSavedPointer) {
        gHasSavedPointer = false;
        setMousePosition(static_cast<float>(gSavedPointerX), static_cast<float>(gSavedPointerY));
    }
}

bool WindowLinux::isRelativeMouse() {
    return gRelativeMouse;
}

bool WindowLinux::isPointerGrabbed() {
    return gPointerGrabbed;
}

void WindowLinux::releasePointerGrab() {
    if (!gDisplay || !gPointerGrabbed) return;
    XUngrabPointer(gDisplay, CurrentTime);
    gPointerGrabbed = false;
}

void WindowLinux::releasePointer() {
    releasePointerGrab();
    gRelativeMouse = false;
}

void WindowLinux::discardSavedPointer() {
    gHasSavedPointer = false;
}

void WindowLinux::centerPointer() {
    if (!gDisplay || !gWindow) return;
    gLastWarpX = gWidth / 2;
    gLastWarpY = gHeight / 2;
    XWarpPointer(gDisplay, None, gWindow, 0, 0, 0, 0, gLastWarpX, gLastWarpY);
    XFlush(gDisplay);
}

int WindowLinux::lastWarpX() { return gLastWarpX; }
int WindowLinux::lastWarpY() { return gLastWarpY; }

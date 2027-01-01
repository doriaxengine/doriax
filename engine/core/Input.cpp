// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT


#include "Input.h"
#include "Engine.h"
#include "Log.h"
#include "manager/SceneManager.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

using namespace doriax;

#define ACTION_DEAD_ZONE 0.2f
// apart, so an axis held between them doesn't flicker
#define ACTION_PRESS 0.5f
#define ACTION_RELEASE 0.4f

std::map<int,bool> Input::keyPressed;
std::map<int,bool> Input::mousePressed;
Vector2 Input::mousePosition;
Vector2 Input::mouseScroll;
std::vector<Touch> Input::touches;
std::vector<Gamepad> Input::gamepads;
bool Input::mousedEntered;
int Input::modifiers;
std::map<std::string, Input::InputAction> Input::actions;
std::map<std::tuple<Input::InputSource, int, int>, Input::ActionInput> Input::actionInputs;
unsigned int Input::actionPresses = 0;

// asked for with no action of the name, told once
static std::set<std::string> missingActions;

static float restingAxis(int axis){
    return (axis == D_GAMEPAD_AXIS_LEFT_TRIGGER || axis == D_GAMEPAD_AXIS_RIGHT_TRIGGER) ? -1.0f : 0.0f;
}

void Input::addKeyPressed(int key){
    keyPressed[key] = true;
}

void Input::releaseKeyPressed(int key){
    keyPressed[key] = false;
    setActionInput(InputSource::KEY, 0, key, 0.0f);
}

void Input::addMousePressed(int button){
    mousePressed[button] = true;
}

void Input::releaseMousePressed(int button){
    mousePressed[button] = false;
    setActionInput(InputSource::MOUSE_BUTTON, 0, button, 0.0f);
}

void Input::setMousePosition(float x, float y){
    mousePosition.x = x;
    mousePosition.y = y;
}

void Input::setMouseScroll(float xoffset, float yoffset){
    mouseScroll.x = xoffset;
    mouseScroll.y = yoffset;
}

void Input::addTouch(int pointer, float x, float y){
    if (rawTouchIndex(pointer) == -1)
        touches.push_back({pointer, Vector2(x, y)});
}

void Input::setTouchPosition(int pointer, float x, float y){
    size_t index = rawTouchIndex(pointer);
    if (index >=0 && index < touches.size())
        touches[index].position = Vector2(x, y);
}

void Input::removeTouch(int pointer){
    size_t index = rawTouchIndex(pointer);
    if (index != -1)
        touches.erase (touches.begin()+index);
}

void Input::clearTouches(){
    touches.clear();
}

void Input::addGamepad(int id, const std::string& name){
    size_t index = findGamepadIndex(id);
    if (index == -1){
        Gamepad gamepad;
        gamepad.id = id;
        gamepad.name = name;
        // Triggers rest at -1 in the [-1, 1] convention. Platforms seed their own
        // local state to -1 and skip the connect event, so seed the queryable
        // state here too or getGamepadAxis would report a resting trigger as 0.
        gamepad.axisValue[D_GAMEPAD_AXIS_LEFT_TRIGGER] = -1.0f;
        gamepad.axisValue[D_GAMEPAD_AXIS_RIGHT_TRIGGER] = -1.0f;
        gamepads.push_back(gamepad);
    }else{
        gamepads[index].name = name;
    }
}

void Input::removeGamepad(int id){
    size_t index = findGamepadIndex(id);
    if (index != -1)
        gamepads.erase(gamepads.begin()+index);

    releaseActionInputs({InputSource::GAMEPAD_BUTTON, InputSource::GAMEPAD_AXIS}, id);
}

void Input::clearGamepads(){
    while (!gamepads.empty())
        removeGamepad(gamepads.back().id);
}

void Input::addGamepadButtonPressed(int id, int button){
    size_t index = findGamepadIndex(id);
    if (index != -1)
        gamepads[index].buttonPressed[button] = true;
}

void Input::releaseGamepadButtonPressed(int id, int button){
    size_t index = findGamepadIndex(id);
    if (index != -1)
        gamepads[index].buttonPressed[button] = false;
    setActionInput(InputSource::GAMEPAD_BUTTON, id, button, 0.0f);
}

void Input::setGamepadAxisValue(int id, int axis, float value){
    size_t index = findGamepadIndex(id);
    if (index != -1)
        gamepads[index].axisValue[axis] = value;
}

void Input::addMouseEntered(){
    mousedEntered = true;
}

void Input::releaseMouseEntered(){
    mousedEntered = false;
}

void Input::setModifiers(int mods){
    modifiers = mods;
}

// Keep tracking physical changes during startup, including releases.
// Gameplay reads neutral values until the cover has finished fading.
bool Input::isKeyPressed(int key){
    if (SceneManager::hasSplashScreen()) return false;
    return keyPressed[key];
}

bool Input::isMousePressed(int button){
    if (SceneManager::hasSplashScreen()) return false;
    return mousePressed[button];
}

bool Input::isTouch(){
    if (SceneManager::hasSplashScreen()) return false;
    return (touches.size() > 0);
}

bool Input::isMouseEntered(){
    if (SceneManager::hasSplashScreen()) return false;
    return mousedEntered;
}

Vector2 Input::getMousePosition(){
    if (SceneManager::hasSplashScreen()) return Vector2(-1, -1);
    return mousePosition;
}

Vector2 Input::getMouseScroll(){
    if (SceneManager::hasSplashScreen()) return Vector2(0, 0);
    return mouseScroll;
}

Vector2 Input::getTouchPosition(int pointer){
    size_t index = findTouchIndex(pointer);
    if (index >=0 && index < touches.size())
        return touches[index].position;
    
    return Vector2(-1, -1); 
}

std::vector<Touch> Input::getTouches(){
    if (SceneManager::hasSplashScreen()) return {};
    return touches;
}

size_t Input::numTouches(){
    if (SceneManager::hasSplashScreen()) return 0;
    return touches.size();
}

bool Input::isGamepadConnected(int id){
    return (findGamepadIndex(id) != -1);
}

std::string Input::getGamepadName(int id){
    size_t index = findGamepadIndex(id);
    if (index != -1)
        return gamepads[index].name;

    return "";
}

bool Input::isGamepadButtonPressed(int id, int button){
    if (SceneManager::hasSplashScreen()) return false;
    size_t index = findGamepadIndex(id);
    if (index != -1)
        return gamepads[index].buttonPressed[button];

    return false;
}

float Input::getGamepadAxis(int id, int axis){
    if (SceneManager::hasSplashScreen()) return restingAxis(axis);
    size_t index = findGamepadIndex(id);
    if (index != -1)
        return gamepads[index].axisValue[axis];

    return 0.0f;
}

std::vector<Gamepad> Input::getGamepads(){
    if (SceneManager::hasSplashScreen()){
        auto neutral = gamepads;
        for (auto& pad : neutral){
            pad.buttonPressed.clear();
            for (auto& [axis, value] : pad.axisValue) value = restingAxis(axis);
        }
        return neutral;
    }
    return gamepads;
}

size_t Input::numGamepads(){
    return gamepads.size();
}

int Input::getGamepadId(size_t index){
    if (index < gamepads.size())
        return gamepads[index].id;

    return -1;
}

int Input::getModifiers(){
    if (SceneManager::hasSplashScreen()) return 0;
    return modifiers;
}

size_t Input::findTouchIndex(int pointer){
    return SceneManager::hasSplashScreen() ? size_t(-1) : rawTouchIndex(pointer);
}

size_t Input::rawTouchIndex(int pointer){
    size_t index = -1;
    for(int i = 0; i < touches.size(); i++){
        if (touches[i].pointer == pointer)
            index = i;
    }

    return index;
}

size_t Input::findGamepadIndex(int id){
    size_t index = -1;
    for(int i = 0; i < gamepads.size(); i++){
        if (gamepads[i].id == id)
            index = i;
    }

    return index;
}

const std::vector<Input::InputName>& Input::getNames(){
    #define KEY_NAME(name) {"KEY_" #name, InputSource::KEY, D_KEY_##name}
    #define MOUSE_NAME(name) {"MOUSE_BUTTON_" #name, InputSource::MOUSE_BUTTON, D_MOUSE_BUTTON_##name}
    #define BUTTON_NAME(name) {"GAMEPAD_BUTTON_" #name, InputSource::GAMEPAD_BUTTON, D_GAMEPAD_BUTTON_##name}
    #define AXIS_NAME(name) {"GAMEPAD_AXIS_" #name, InputSource::GAMEPAD_AXIS, D_GAMEPAD_AXIS_##name}

    static const std::vector<InputName> names = {
        KEY_NAME(SPACE), KEY_NAME(ENTER), KEY_NAME(ESCAPE), KEY_NAME(TAB), KEY_NAME(BACKSPACE),
        KEY_NAME(UP), KEY_NAME(DOWN), KEY_NAME(LEFT), KEY_NAME(RIGHT),
        KEY_NAME(LEFT_SHIFT), KEY_NAME(LEFT_CONTROL), KEY_NAME(LEFT_ALT), KEY_NAME(LEFT_SUPER),
        KEY_NAME(RIGHT_SHIFT), KEY_NAME(RIGHT_CONTROL), KEY_NAME(RIGHT_ALT), KEY_NAME(RIGHT_SUPER),
        KEY_NAME(A), KEY_NAME(B), KEY_NAME(C), KEY_NAME(D), KEY_NAME(E), KEY_NAME(F), KEY_NAME(G),
        KEY_NAME(H), KEY_NAME(I), KEY_NAME(J), KEY_NAME(K), KEY_NAME(L), KEY_NAME(M), KEY_NAME(N),
        KEY_NAME(O), KEY_NAME(P), KEY_NAME(Q), KEY_NAME(R), KEY_NAME(S), KEY_NAME(T), KEY_NAME(U),
        KEY_NAME(V), KEY_NAME(W), KEY_NAME(X), KEY_NAME(Y), KEY_NAME(Z),
        KEY_NAME(0), KEY_NAME(1), KEY_NAME(2), KEY_NAME(3), KEY_NAME(4),
        KEY_NAME(5), KEY_NAME(6), KEY_NAME(7), KEY_NAME(8), KEY_NAME(9),
        KEY_NAME(APOSTROPHE), KEY_NAME(COMMA), KEY_NAME(MINUS), KEY_NAME(PERIOD), KEY_NAME(SLASH),
        KEY_NAME(SEMICOLON), KEY_NAME(EQUAL), KEY_NAME(LEFT_BRACKET), KEY_NAME(BACKSLASH),
        KEY_NAME(RIGHT_BRACKET), KEY_NAME(GRAVE_ACCENT), KEY_NAME(WORLD_1), KEY_NAME(WORLD_2),
        KEY_NAME(INSERT), KEY_NAME(DELETE), KEY_NAME(PAGE_UP), KEY_NAME(PAGE_DOWN), KEY_NAME(HOME), KEY_NAME(END),
        KEY_NAME(CAPS_LOCK), KEY_NAME(SCROLL_LOCK), KEY_NAME(NUM_LOCK), KEY_NAME(PRINT_SCREEN), KEY_NAME(PAUSE), KEY_NAME(MENU),
        KEY_NAME(F1), KEY_NAME(F2), KEY_NAME(F3), KEY_NAME(F4), KEY_NAME(F5), KEY_NAME(F6), KEY_NAME(F7),
        KEY_NAME(F8), KEY_NAME(F9), KEY_NAME(F10), KEY_NAME(F11), KEY_NAME(F12), KEY_NAME(F13),
        KEY_NAME(F14), KEY_NAME(F15), KEY_NAME(F16), KEY_NAME(F17), KEY_NAME(F18), KEY_NAME(F19),
        KEY_NAME(F20), KEY_NAME(F21), KEY_NAME(F22), KEY_NAME(F23), KEY_NAME(F24), KEY_NAME(F25),
        KEY_NAME(KP_0), KEY_NAME(KP_1), KEY_NAME(KP_2), KEY_NAME(KP_3), KEY_NAME(KP_4),
        KEY_NAME(KP_5), KEY_NAME(KP_6), KEY_NAME(KP_7), KEY_NAME(KP_8), KEY_NAME(KP_9),
        KEY_NAME(KP_DECIMAL), KEY_NAME(KP_DIVIDE), KEY_NAME(KP_MULTIPLY), KEY_NAME(KP_SUBTRACT),
        KEY_NAME(KP_ADD), KEY_NAME(KP_ENTER), KEY_NAME(KP_EQUAL),

        MOUSE_NAME(LEFT), MOUSE_NAME(RIGHT), MOUSE_NAME(MIDDLE),
        MOUSE_NAME(4), MOUSE_NAME(5), MOUSE_NAME(6), MOUSE_NAME(7), MOUSE_NAME(8),

        BUTTON_NAME(A), BUTTON_NAME(B), BUTTON_NAME(X), BUTTON_NAME(Y),
        BUTTON_NAME(LEFT_BUMPER), BUTTON_NAME(RIGHT_BUMPER), BUTTON_NAME(BACK), BUTTON_NAME(START),
        BUTTON_NAME(GUIDE), BUTTON_NAME(LEFT_THUMB), BUTTON_NAME(RIGHT_THUMB),
        BUTTON_NAME(DPAD_UP), BUTTON_NAME(DPAD_RIGHT), BUTTON_NAME(DPAD_DOWN), BUTTON_NAME(DPAD_LEFT),

        AXIS_NAME(LEFT_X), AXIS_NAME(LEFT_Y), AXIS_NAME(RIGHT_X), AXIS_NAME(RIGHT_Y),
        AXIS_NAME(LEFT_TRIGGER), AXIS_NAME(RIGHT_TRIGGER),

        // other names of the ones above
        MOUSE_NAME(1), MOUSE_NAME(2), MOUSE_NAME(3),
        BUTTON_NAME(CROSS), BUTTON_NAME(CIRCLE), BUTTON_NAME(SQUARE), BUTTON_NAME(TRIANGLE)
    };

    #undef KEY_NAME
    #undef MOUSE_NAME
    #undef BUTTON_NAME
    #undef AXIS_NAME

    return names;
}

std::string Input::getName(InputSource source, int code){
    for (const InputName& input : getNames()){
        if (input.source == source && input.code == code)
            return input.name;
    }

    return "";
}

const Input::InputAction* Input::findAction(const std::string& action){
    auto it = actions.find(action);
    if (it != actions.end())
        return &it->second;

    if (missingActions.insert(action).second)
        Log::warn("There is no input action %s", action.c_str());

    return nullptr;
}

void Input::setActionInput(InputSource source, int gamepad, int code, float value){
    if (source == InputSource::GAMEPAD_AXIS){
        // a trigger goes from 0 to 1
        if (restingAxis(code) != 0.0f)
            value = (value + 1.0f) * 0.5f;
        const float amount = std::max(std::abs(value) - ACTION_DEAD_ZONE, 0.0f) / (1.0f - ACTION_DEAD_ZONE);
        value = std::copysign(amount, value);
    }

    const auto input = std::make_tuple(source, gamepad, code);
    if (value != 0.0f){
        auto [held, pressed] = actionInputs.try_emplace(input);
        held->second.value = value;
        // an axis moves on while it is held
        if (pressed || source != InputSource::GAMEPAD_AXIS)
            held->second.press = ++actionPresses;
    }else if (actionInputs.erase(input) == 0)
        return;

    updateActions();
}

void Input::releaseActionInputs(std::initializer_list<InputSource> sources, int gamepad){
    // at once, an action with two ways is pressed by the one let go last
    for (InputSource source : sources){
        actionInputs.erase(actionInputs.lower_bound({source, gamepad, std::numeric_limits<int>::min()}),
                           actionInputs.upper_bound({source, gamepad, std::numeric_limits<int>::max()}));
    }

    updateActions();
}

void Input::updateActions(){
    // a change still to be told is not lost to the next one
    tellActions();

    for (auto& [name, action] : actions){
        float value = action.scriptValue;
        for (const ActionBinding& binding : action.bindings){
            // of several gamepads, the one that gives the most
            float strongest = 0.0f;
            for (const auto& [input, given] : actionInputs){
                if (std::get<0>(input) == binding.source && std::get<2>(input) == binding.code && given.press > binding.since && std::abs(given.value) > std::abs(strongest))
                    strongest = given.value;
            }
            value += strongest * binding.scale;
        }
        action.value = std::clamp(value, -1.0f, 1.0f);

        action.pressed = action.value > (action.pressed ? ACTION_RELEASE : ACTION_PRESS);
    }

    tellActions();
}

void Input::tellActions(){
    // what a handler changes is told after, by the next frame
    static bool telling = false;
    if (telling)
        return;

    std::vector<std::string> changed;
    for (const auto& [name, action] : actions){
        if (action.pressed != action.told)
            changed.push_back(name);
    }

    // cleared by the destructor, a C++ handler can throw
    struct Telling {
        Telling() { telling = true; }
        ~Telling() { telling = false; }
    } scope;

    for (const std::string& name : changed){
        // the handler of another one can have changed it again
        auto it = actions.find(name);
        if (it == actions.end() || it->second.pressed == it->second.told)
            continue;

        auto& event = it->second.pressed ? Engine::onActionDown : Engine::onActionUp;
        if (event.isEnabled()){
            it->second.told = it->second.pressed;
            event.call(name);
        }
    }
}

void Input::setActionBindings(const std::string& action, const std::vector<std::string>& inputs){
    InputAction& bound = actions[action];
    bound.bindings.clear();

    for (const std::string& input : inputs){
        const bool opposite = !input.empty() && input[0] == '-';
        const std::string name = input.substr(opposite ? 1 : 0);
        const std::vector<InputName>& names = getNames();
        auto it = std::find_if(names.begin(), names.end(), [&](const InputName& item){ return name == item.name; });
        if (it == names.end()){
            Log::error("Input action %s: there is no input %s", action.c_str(), input.c_str());
            continue;
        }

        // one given twice counts once
        const float scale = opposite ? -1.0f : 1.0f;
        const bool given = std::any_of(bound.bindings.begin(), bound.bindings.end(), [&](const ActionBinding& item){
            return item.source == it->source && item.code == it->code && item.scale == scale;
        });
        if (!given)
            bound.bindings.push_back({it->source, it->code, scale, actionPresses});
    }

    updateActions();
}

std::vector<std::string> Input::getActionBindings(const std::string& action){
    std::vector<std::string> inputs;
    if (const InputAction* bound = findAction(action)){
        for (const ActionBinding& binding : bound->bindings)
            inputs.push_back((binding.scale < 0.0f ? "-" : "") + getName(binding.source, binding.code));
    }

    return inputs;
}

std::vector<std::string> Input::getActions(){
    std::vector<std::string> names;
    for (const auto& [name, action] : actions)
        names.push_back(name);

    return names;
}

void Input::clearActions(){
    actions.clear();
    missingActions.clear();
}

bool Input::isActionPressed(const std::string& action){
    const InputAction* found = findAction(action);
    return found && found->pressed;
}

float Input::getActionValue(const std::string& action){
    const InputAction* found = findAction(action);
    return found ? found->value : 0.0f;
}

void Input::setActionValue(const std::string& action, float value){
    if (!findAction(action))
        return;

    actions[action].scriptValue = value;
    updateActions();
}

std::string Input::getKeyName(int key){
    return getName(InputSource::KEY, key);
}

std::string Input::getMouseButtonName(int button){
    return getName(InputSource::MOUSE_BUTTON, button);
}

std::string Input::getGamepadButtonName(int button){
    return getName(InputSource::GAMEPAD_BUTTON, button);
}

std::string Input::getGamepadAxisName(int axis){
    return getName(InputSource::GAMEPAD_AXIS, axis);
}

std::vector<std::string> Input::getInputNames(){
    std::vector<std::string> names;
    for (const InputName& input : getNames())
        names.push_back(input.name);

    return names;
}

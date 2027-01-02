// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "LogicNodes.h"

#include "networking/Network.h"
#include "subsystem/UISystem.h"
#include "util/ScriptEvents.h"
#include "engine_api_suggestions.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>
#include <sstream>

using namespace doriax;

namespace {

    editor::NodePin in(const char* name, const char* label, const std::string& type, editor::GraphValue value = editor::GraphValue()) {
        editor::NodePin pin;
        pin.name = name;
        pin.label = label;
        pin.type = type;
        pin.value = value;
        return pin;
    }

    editor::NodePin out(const char* name, const char* label, const std::string& type) {
        editor::NodePin pin;
        pin.name = name;
        pin.label = label;
        pin.type = type;
        return pin;
    }

    editor::NodePin execIn(const char* name = "in", const char* label = "") {
        editor::NodePin pin;
        pin.name = name;
        pin.label = label;
        pin.kind = editor::PinKind::EXECUTION;
        return pin;
    }

    editor::NodePin execOut(const char* name = "out", const char* label = "") {
        return execIn(name, label);
    }

    // of the contact events, whose contacts they run for
    const char* const ownContacts = "This Entity";

    editor::NodeSetting choice(const char* name, const char* label, std::vector<std::string> options) {
        editor::NodeSetting setting;
        setting.name = name;
        setting.label = label;
        setting.type = "choice";
        setting.value = options.front();
        setting.options = std::move(options);
        return setting;
    }

    editor::NodeSetting setting(const char* name, const char* label, const char* type, editor::GraphValue value = editor::GraphValue()) {
        editor::NodeSetting item;
        item.name = name;
        item.label = label;
        item.type = type;
        item.value = value;
        return item;
    }

    std::string trim(const std::string& text) {
        size_t begin = text.find_first_not_of(" \t");
        size_t end = text.find_last_not_of(" \t");
        return begin == std::string::npos ? std::string() : text.substr(begin, end - begin + 1);
    }

    // a type of the API table as a pin type
    std::string pinType(std::string type) {
        // a default follows the name, a note the type
        type = trim(type.substr(0, type.find_first_of("=(")));
        for (const char* word : {"const ", "std::", "doriax::", "&", "*"}) {
            size_t at;
            while ((at = type.find(word)) != std::string::npos)
                type.erase(at, std::char_traits<char>::length(word));
        }
        type = trim(type);
        // what a preprocessor line left before it
        if (size_t space = type.rfind(' '); space != std::string::npos && type.compare(0, 2, "if") == 0)
            type = type.substr(space + 1);
        else if (type.compare(0, 6, "endif ") == 0)
            type = type.substr(6);

        static const std::set<std::string> numbers = {
            "float", "double", "int", "unsigned int", "unsigned", "long", "unsigned long", "unsigned char", "short", "size_t",
            "uint8_t", "uint16_t", "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t", "int64_t", "wchar_t",
            "long long", "unsigned long long"};
        if (numbers.count(type))
            return "number";
        if (type == "string" || type == "char")
            return "string";
        if (type.empty() || type == "void")
            return std::string();
        if (type.find_first_of("<> ") != std::string::npos)
            return "any";
        return type;
    }

    bool isConstantName(const std::string& name) {
        bool letters = false;
        for (char c : name) {
            if (std::islower(static_cast<unsigned char>(c)))
                return false;
            letters |= std::isupper(static_cast<unsigned char>(c)) != 0;
        }
        return letters;
    }

    // what the engine passes for an input left alone; a bool stays off
    editor::GraphValue getDefault(const std::string& type, const std::string& text) {
        static const std::map<std::string, int> constants = {{"MOUSE_POINTER", UISystem::MOUSE_POINTER}, {"SERVER", Network::SERVER}};
        float number = 0.0f;
        if (!editor::LogicNodes::getEnumMembers(type).empty())
            return text.substr(text.rfind(':') + 1);
        if (type != "number")
            return editor::GraphValue();
        if (auto constant = constants.find(text); constant != constants.end())
            return (float)constant->second;
        return editor::GraphValue::parseNumber(text, number) ? editor::GraphValue(number) : editor::GraphValue();
    }

    bool startsWithWord(const std::string& name, const char* word) {
        const size_t length = std::char_traits<char>::length(word);
        return name.size() > length && name.compare(0, length, word) == 0 && std::isupper(static_cast<unsigned char>(name[length]));
    }

    struct ApiClasses {
        std::map<std::string, std::string> base;                    // by class
        std::map<std::string, std::vector<std::string>> members;    // by enum
    };

    const ApiClasses& apiClasses() {
        static const ApiClasses classes = [] {
            ApiClasses list;
            for (const editor::EngineAPISymbol& symbol : editor::getEngineAPISymbols()) {
                const std::string kind = symbol.kind;
                const std::string detail = symbol.detail;
                if (kind == "Class") {
                    // listed again without its base by the C++ headers
                    const size_t colon = detail.find(" : ");
                    std::string& base = list.base[symbol.name];
                    if (colon != std::string::npos)
                        base = trim(detail.substr(colon + 3));
                } else if (kind == "EnumMember") {
                    list.members[symbol.parent].push_back(symbol.name);
                }
            }
            return list;
        }();
        return classes;
    }

    bool derives(const std::string& type, const std::string& base) {
        const ApiClasses& classes = apiClasses();
        std::string current = type;
        // a chain is a few classes long
        for (int depth = 0; depth < 16 && !current.empty(); depth++) {
            if (current == base)
                return true;
            auto it = classes.base.find(current);
            if (it == classes.base.end())
                return false;
            current = it->second;
        }
        return false;
    }

    struct CppSymbol {
        std::string read;
        std::string write;
        editor::CppResult result = editor::CppResult::VALUE;
        std::string pointers;
    };

    const CppSymbol* cppSymbol(const std::string& key) {
        static const std::map<std::string, CppSymbol> symbols = [] {
            std::map<std::string, CppSymbol> list;
            for (const editor::EngineCppSymbol& symbol : editor::getEngineCppSymbols()) {
                const std::string result = symbol.result;
                const editor::CppResult kind = result == "*" ? editor::CppResult::POINTER
                                             : (result == "&" ? editor::CppResult::REFERENCE : editor::CppResult::VALUE);
                list[symbol.key] = {symbol.read, symbol.write, kind, symbol.pointers};
            }
            return list;
        }();
        auto it = symbols.find(key);
        return it != symbols.end() ? &it->second : nullptr;
    }

    // the events that run a node, by id
    std::set<int> findEvents(const editor::GraphDocument& graph, const editor::GraphNode& node) {
        std::set<int> events;
        std::vector<int> found = {node.id};
        for (size_t i = 0; i < found.size(); i++) {
            const editor::GraphNode* at = graph.findNode(found[i]);
            const editor::LogicNodeType* type = at ? editor::LogicNodes::get().find(at->type) : nullptr;
            if (type && type->flow == editor::LogicFlow::EVENT)
                events.insert(at->id);
            for (const editor::GraphLink& link : graph.links) {
                const editor::NodePin* pin = type && link.toNode == at->id ? type->findInput(link.toPin) : nullptr;
                if (pin && pin->kind == editor::PinKind::EXECUTION && std::find(found.begin(), found.end(), link.fromNode) == found.end())
                    found.push_back(link.fromNode);
            }
        }
        return events;
    }

}

std::string editor::LogicNodes::getTitle(const std::string& name) {
    std::string title;
    for (size_t i = 0; i < name.size(); i++) {
        const char c = name[i];
        if (c == '_') {
            title += ' ';
            continue;
        }
        const bool upper = std::isupper(static_cast<unsigned char>(c));
        const bool afterLower = i > 0 && std::islower(static_cast<unsigned char>(name[i - 1]));
        if (i > 0 && upper && afterLower)
            title += ' ';
        title += i == 0 ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
    }
    return title;
}

bool editor::LogicNodes::isLuaKeyword(const std::string& word) {
    static const std::set<std::string> keywords = {
        "and", "break", "do", "else", "elseif", "end", "false", "for", "function", "goto", "if", "in", "local",
        "nil", "not", "or", "repeat", "return", "then", "true", "until", "while"};
    return keywords.count(word) > 0;
}

bool editor::LogicNodes::isCppKeyword(const std::string& word) {
    static const std::set<std::string> keywords = {
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "bool", "break", "case", "catch", "char", "char8_t",
        "char16_t", "char32_t", "class", "compl", "concept", "const", "consteval", "constexpr", "constinit", "const_cast", "continue",
        "co_await", "co_return", "co_yield", "decltype", "default", "delete", "do", "double",
        "dynamic_cast", "else", "enum", "explicit", "export", "extern", "false", "float", "for", "friend", "goto", "if", "inline",
        "int", "long", "mutable", "namespace", "new", "noexcept", "not", "not_eq", "nullptr", "operator", "or", "or_eq", "private",
        "protected", "public", "register", "reinterpret_cast", "requires", "return", "short", "signed", "sizeof", "static",
        "static_assert", "static_cast", "struct", "switch", "template", "this", "thread_local", "throw", "true", "try", "typedef", "typeid",
        "typename", "union", "unsigned", "using", "virtual", "void", "volatile", "wchar_t", "while", "xor", "xor_eq",
        // macros
        "errno", "linux", "unix"};
    return keywords.count(word) > 0;
}

const std::string* editor::LogicNodes::findCppSymbol(const std::string& key, bool write) {
    const CppSymbol* symbol = cppSymbol(key);
    if (!symbol)
        return nullptr;
    const std::string& text = write ? symbol->write : symbol->read;
    return text.empty() ? nullptr : &text;
}

editor::CppResult editor::LogicNodes::getCppResult(const std::string& key) {
    const CppSymbol* symbol = cppSymbol(key);
    return symbol ? symbol->result : CppResult::VALUE;
}

const std::string* editor::LogicNodes::findHeader(const std::string& type) {
    static const std::map<std::string, std::string> headers = [] {
        std::map<std::string, std::string> list;
        for (const EngineTypeHeader& item : getEngineTypeHeaders())
            list[item.name] = item.header;
        return list;
    }();
    auto it = headers.find(type);
    return it != headers.end() ? &it->second : nullptr;
}

bool editor::LogicNodes::isPointerClass(const std::string& type) {
    return type == "Scene" || type == "EntityRegistry" || (type.size() > 6 && type.compare(type.size() - 6, 6, "System") == 0);
}

bool editor::LogicNodes::isEngineType(const std::string& id) {
    const std::string group = id.substr(0, id.find('/'));
    return group == "call" || group == "get" || group == "set" || group == "const";
}

int editor::LogicNodes::getComponentCount(const std::string& pinType) {
    if (pinType == "Vector2")
        return 2;
    if (pinType == "Vector3" || pinType == "Quaternion")
        return 3;
    if (pinType == "Vector4")
        return 4;
    return 1;
}

editor::GraphValue editor::LogicNodes::getVariableDefault(const std::string& variableType) {
    if (variableType == "string" || variableType == "entity")
        return GraphValue();
    // a color starts white, the rest at zero
    const bool color = variableType.rfind("color", 0) == 0;
    return GraphValue(std::vector<float>(getComponentCount(getVariablePinType(variableType)), color ? 1.0f : 0.0f));
}

bool editor::LogicNodeType::runs() const {
    for (const NodePin& pin : inputs)
        if (pin.kind == PinKind::EXECUTION)
            return true;
    return flow == LogicFlow::EVENT;
}

const editor::LogicNodes& editor::LogicNodes::get() {
    static LogicNodes instance;
    return instance;
}

const editor::NodeType* editor::LogicNodes::findType(const std::string& id) const {
    return find(id);
}

std::vector<const editor::NodeType*> editor::LogicNodes::getTypes() const {
    std::vector<const NodeType*> list;
    for (const auto& type : types)
        list.push_back(type.get());
    return list;
}

const editor::LogicNodeType* editor::LogicNodes::find(const std::string& id) const {
    auto it = byId.find(id);
    return it != byId.end() ? it->second : nullptr;
}

const std::vector<std::string>& editor::LogicNodes::getVariableTypes() {
    static const std::vector<std::string> list = {"float", "int", "bool", "string", "vector2", "vector3", "vector4", "color3", "color4", "entity"};
    return list;
}

std::string editor::LogicNodes::getVariablePinType(const std::string& variableType) {
    if (variableType == "float" || variableType == "int")
        return "number";
    if (variableType == "bool" || variableType == "string")
        return variableType;
    if (variableType == "vector2")
        return "Vector2";
    if (variableType == "vector3" || variableType == "color3")
        return "Vector3";
    if (variableType == "vector4" || variableType == "color4")
        return "Vector4";
    if (variableType == "entity")
        return "Object";
    return "any";
}

bool editor::LogicNodes::getMethod(const GraphNode& node, LogicMethod& method) {
    method = LogicMethod();
    auto setting = node.settings.find("method");
    const std::string text = setting != node.settings.end() ? setting->second.text : std::string();
    const size_t open = text.find('(');
    const size_t close = text.rfind(')');
    method.listed = open != std::string::npos;
    if ((method.listed || close != std::string::npos) && (close == std::string::npos || close < open || !trim(text.substr(close + 1)).empty()))
        return false;

    // a name, with its type before it
    auto read = [](const std::string& words, std::string& type, std::string& name) {
        const std::string item = trim(words);
        const size_t space = item.find_last_of(" \t");
        name = item.substr(space == std::string::npos ? 0 : space + 1);
        if (space == std::string::npos)
            return !name.empty();
        type = trim(item.substr(0, space));
        const std::vector<std::string>& types = getVariableTypes();
        return std::find(types.begin(), types.end(), type) != types.end();
    };
    if (!read(text.substr(0, open), method.result, method.name))
        return false;
    const std::string inputs = method.listed ? trim(text.substr(open + 1, close - open - 1)) : std::string();
    if (!inputs.empty() && inputs.back() == ',')
        return false;
    std::istringstream list(inputs);
    for (std::string item; std::getline(list, item, ',');) {
        std::pair<std::string, std::string> param;
        if (!read(item, param.first, param.second) || param.first.empty())
            return false;
        method.params.push_back(param);
    }
    return true;
}

const editor::GraphNode* editor::LogicNodes::findMethod(const GraphDocument& graph, const std::string& name, LogicMethod& method) {
    for (const GraphNode& node : graph.nodes)
        if (node.type == "event/method" && getMethod(node, method) && method.name == name)
            return &node;
    return nullptr;
}

std::string editor::LogicNodes::getMethodPinType(const std::string& variableType) {
    return variableType == "entity" ? "Entity" : getVariablePinType(variableType);
}

const std::vector<std::string>& editor::LogicNodes::getEnumMembers(const std::string& type) {
    static const std::vector<std::string> none;
    const ApiClasses& classes = apiClasses();
    auto it = classes.members.find(type);
    return it != classes.members.end() ? it->second : none;
}

bool editor::LogicNodes::isEntityClass(const std::string& type) {
    return type != "EntityHandle" && derives(type, "EntityHandle");
}

bool editor::LogicNodes::isEntityCast(const std::string& fromType, const std::string& toType) {
    auto general = [](const std::string& type) { return type == "Entity" || type == "EntityHandle" || type == "Object"; };
    if (derives(fromType, toType) || (!general(fromType) && !general(toType)))
        return false;
    return (general(fromType) || isEntityClass(fromType)) && (general(toType) || isEntityClass(toType));
}

bool editor::LogicNodes::isBits(const GraphValue& value) {
    const float bits = value.number();
    return value.numbers.size() == 1 && bits >= 0.0f && bits <= 65535.0f && bits == std::floor(bits);
}

bool editor::LogicNodes::canLink(const std::string& fromType, const std::string& toType) {
    if (fromType == toType || fromType == "any" || toType == "any")
        return true;
    // an enum is a number in Lua
    if (toType == "number" && !getEnumMembers(fromType).empty())
        return true;
    if (fromType == "number" && !getEnumMembers(toType).empty())
        return true;
    return derives(fromType, toType) || isEntityCast(fromType, toType);
}

bool editor::LogicNodes::getPins(const GraphDocument& graph, const GraphNode& node, const LogicNodeType& type, std::vector<NodePin>& inputs, std::vector<NodePin>& outputs) {
    inputs = type.inputs;
    outputs = type.outputs;

    if (node.type == "variable/get" || node.type == "variable/set") {
        auto setting = node.settings.find("variable");
        const GraphParameter* variable = setting != node.settings.end() ? graph.findParameter((int)setting->second.number()) : nullptr;
        const std::string valueType = variable ? getVariablePinType(variable->type) : std::string("any");
        for (NodePin& pin : inputs)
            if (pin.name == "value")
                pin.type = valueType;
        for (NodePin& pin : outputs)
            if (pin.name == "value")
                pin.type = valueType;
    } else if (node.type == "self/object") {
        auto setting = node.settings.find("class");
        if (setting != node.settings.end() && !setting->second.text.empty())
            outputs[0].type = setting->second.text;
    } else if (LogicMethod method; node.type == "event/method" || node.type == "utility/call") {
        // what the method takes and gives
        if (!getMethod(node, method))
            return false;
        const bool event = node.type == "event/method";
        if (!event && !method.result.empty())
            outputs.back().type = getMethodPinType(method.result);
        // by its name alone, A and B stay
        if (!event && method.listed) {
            inputs.resize(2);
            if (method.result.empty())
                outputs.pop_back();
        } else if (LogicMethod own; !event && method.result.empty() && !graph.findLinkInto(node.id, "self")) {
            if (findMethod(graph, method.name, own) && !own.result.empty())
                outputs.back().type = getMethodPinType(own.result);
        }
        for (const auto& [paramType, name] : method.params)
            (event ? outputs : inputs).push_back(in(name.c_str(), getTitle(name).c_str(), getMethodPinType(paramType)));
    } else if (type.flow == LogicFlow::RETURN) {
        // takes any value until an event leads to it
        const std::set<int> events = findEvents(graph, node);
        if (events.empty())
            inputs.back().type = "any";
        for (int id : events) {
            const GraphNode* event = graph.findNode(id);
            if (event->type != "event/method" || !getMethod(*event, method) || method.result.empty() || method.result == "bool")
                continue;
            inputs.back() = in("value", "Result", getMethodPinType(method.result));
            break;
        }
    } else if (type.event >= 0) {
        // A and B of its own contacts
        auto setting = node.settings.find("bodies");
        if (setting == node.settings.end() || setting->second.text != ownContacts)
            return true;
        for (NodePin& pin : outputs) {
            const std::string side = pin.label.size() > 2 ? pin.label.substr(pin.label.size() - 2) : std::string();
            if (side == " A" || side == " B")
                pin.label = (side == " A" ? "Own " : "Other ") + pin.label.substr(0, pin.label.size() - 2);
        }
    }
    return true;
}

editor::LogicNodeType& editor::LogicNodes::add(const std::string& id, const std::string& name, const std::string& category, const std::string& description,
                                               std::vector<NodePin> inputs, std::vector<NodePin> outputs, std::vector<std::string> code) {
    auto type = std::make_unique<LogicNodeType>();
    type->id = id;
    type->name = name;
    type->category = category;
    type->description = description;
    type->inputs = std::move(inputs);
    type->outputs = std::move(outputs);
    type->code = std::move(code);
    LogicNodeType& added = *type;
    byId[id] = type.get();
    types.push_back(std::move(type));
    return added;
}

void editor::LogicNodes::addEvents() {
    LogicNodeType& start = add("event/start", "On Start", "Events", "Once, when the script starts on its entity.", {}, {execOut()}, {});
    start.flow = LogicFlow::EVENT;

    LogicNodeType& call = add("event/method", "On Call", "Events",
        "When another script calls the method, with what it takes and gives written as addScore(float points) or bool held(string what). Return gives the result.",
        {}, {execOut()}, {});
    call.settings = {setting("method", "Method", "text")};
    call.flow = LogicFlow::EVENT;

    const std::vector<ScriptEvent>& events = ScriptEvents::getEvents();
    for (size_t i = 0; i < events.size(); i++) {
        const ScriptEvent& event = events[i];
        const ScriptEventSourceInfo* source = nullptr;
        for (const ScriptEventSourceInfo& info : ScriptEvents::getSources())
            if (info.source == event.source)
                source = &info;
        if (!source)
            continue;

        std::string sourceId = source->label;
        sourceId.erase(std::remove_if(sourceId.begin(), sourceId.end(), [](char c) { return !std::isalnum(static_cast<unsigned char>(c)); }), sourceId.end());

        std::vector<NodePin> outputs = {execOut()};
        for (const ScriptEventParam& param : event.params) {
            NodePin pin;
            pin.name = param.name;
            pin.label = editor::LogicNodes::getTitle(param.name);
            // Lua gets a typed character as a text
            pin.type = std::string(param.type) == "wchar_t" ? "string" : pinType(param.type);
            outputs.push_back(pin);
        }
        LogicNodeType& type = add("event/" + sourceId + "." + event.name, editor::LogicNodes::getTitle(event.name), std::string("Events: ") + source->label,
                                  std::string(event.description) + ".", {}, std::move(outputs), {});
        type.flow = LogicFlow::EVENT;
        type.event = static_cast<int>(i);

        // a filter asks the first script only, so it takes all
        if (event.returnsBool)
            continue;
        if (type.findOutput("bodyA")) {
            type.settings = {choice("bodies", "Bodies", {"Any", ownContacts})};
            type.description += std::string(" With ") + ownContacts + ", A is the script's entity and B the other.";
        } else if (type.findOutput("sensorBody")) {
            type.settings = {choice("bodies", "Bodies", {"Any", "This Sensor", "This Visitor"})};
        } else if (type.findOutput("action")) {
            type.settings = {setting("action", "Action", "action")};
            type.description += " With no Action chosen, it runs for all of them.";
        }
        // Contact keeps the engine's order, which may be the reverse of A and B
        if (type.findOutput("contact")) {
            type.outputs.push_back(out("normal", "Normal", "Vector3"));
            type.outputs.push_back(out("swapped", "Swapped", "bool"));
            type.description += " Contact keeps the engine's order: Swapped tells that its first side is B.";
        }
    }
}

void editor::LogicNodes::addEngineApi() {
    const ApiClasses& classes = apiClasses();
    // what their functions return is a value, with nothing to run
    static const std::set<std::string> valueClasses = {"Vector2", "Vector3", "Vector4", "Quaternion", "Matrix2", "Matrix3", "Matrix4",
                                                       "Rect", "AABB", "OBB", "Ray", "Plane", "Sphere", "Angle", "Color", "Base64"};

    // lists and events are not in it
    static const std::unordered_map<std::string, std::string> held = getEnginePropertyTypes();
    auto heldType = [](const std::string& property, const std::string& other) {
        auto it = held.find(property);
        return it != held.end() ? pinType(it->second) : other;
    };

    std::vector<std::string> keys;

    for (const EngineAPISymbol& symbol : getEngineAPISymbols()) {
        const std::string kind = symbol.kind;
        const std::string name = symbol.name;
        const std::string parent = symbol.parent;
        const std::string detail = symbol.detail;
        if (parent.empty() || name.empty() || name.compare(0, 2, "__") == 0)
            continue;

        if (kind == "Method" || kind == "LuaMethod" || kind == "Function") {
            const bool method = kind != "Function";
            const size_t open = detail.find('(');
            const size_t close = detail.rfind(')');
            if (open == std::string::npos || close == std::string::npos || close < open)
                continue;
            const size_t arrow = detail.find("->", close);
            const std::string result = arrow == std::string::npos ? std::string() : pinType(detail.substr(arrow + 2));

            const bool reads = startsWithWord(name, "get") || startsWithWord(name, "is") || startsWithWord(name, "has") ||
                               startsWithWord(name, "can") || startsWithWord(name, "num") || startsWithWord(name, "find");
            // a getter the table has no type for still gives something
            const std::string given = result.empty() && reads ? std::string("any") : result;
            const bool value = !given.empty() && (reads || (!method && valueClasses.count(parent)));

            std::vector<NodePin> inputs;
            if (!value)
                inputs.push_back(execIn());
            std::string call = method ? "{self}:" + name + "(" : parent + "." + name + "(";
            if (method)
                inputs.push_back(in("self", parent.c_str(), parent));
            // a bound C++ member, or a lambda that only passes on
            std::string cppCall;
            CppResult cppResult = getCppResult("call/" + parent + "." + name);
            if (const std::string* callee = findCppSymbol("call/" + parent + "." + name))
                cppCall = (method ? "{self}." : std::string()) + *callee + "(";
            else if (!method && parent == "System")
                cppCall = "System::instance()." + name + "(";
            else if (!method && parent == "Log")
                cppCall = "Log::" + name + "(\"%s\", nodes::text(";
            else if (method && parent == "Scene" && name.size() > 9 && name.compare(name.size() - 6, 6, "System") == 0) {
                cppCall = "{self}.getSystem<" + name.substr(3) + ">().get(";
                cppResult = CppResult::POINTER;
            }

            const CppSymbol* bound = cppSymbol("call/" + parent + "." + name);
            std::string cppArguments;

            std::string list = detail.substr(open + 1, close - open - 1);
            int count = 0;
            size_t begin = 0;
            // templates keep their commas
            int depth = 0;
            for (size_t i = 0; i <= list.size(); i++) {
                if (i < list.size() && list[i] == '<')
                    depth++;
                if (i < list.size() && list[i] == '>')
                    depth--;
                if (i < list.size() && (list[i] != ',' || depth > 0))
                    continue;
                std::string param = trim(list.substr(begin, i - begin));
                begin = i + 1;
                // what follows a format's text is not a pin
                if (param.empty() || param.find("...") != std::string::npos)
                    continue;
                const size_t equals = param.find('=');
                const std::string standard = equals == std::string::npos ? std::string() : trim(param.substr(equals + 1));
                param = trim(param.substr(0, equals));
                const size_t space = param.rfind(' ');
                const std::string paramName = space == std::string::npos ? "value" + std::to_string(count) : param.substr(space + 1);
                const std::string paramType = space == std::string::npos ? pinType(param) : pinType(param.substr(0, space));
                NodePin pin;
                pin.name = paramName;
                pin.label = editor::LogicNodes::getTitle(paramName);
                pin.type = paramType.empty() ? "any" : paramType;
                pin.value = getDefault(pin.type, standard);
                inputs.push_back(pin);
                const std::string argument = "{" + paramName + "}";
                call += (count ? ", " : "") + argument;
                const bool pointer = bound && bound->pointers.find(std::to_string(count)) != std::string::npos;
                cppArguments += (count ? ", " : "") + (pointer && !isPointerClass(pin.type) ? "nodes::address(" + argument + ")" : argument);
                count++;
            }
            call += ")";

            std::vector<NodePin> outputs;
            if (!value)
                outputs.push_back(execOut());
            if (!given.empty())
                outputs.push_back(out("result", "", given));

            LogicNodeType& type = add("call/" + parent + "." + name, editor::LogicNodes::getTitle(name), parent, detail, std::move(inputs), std::move(outputs), {call});
            type.atomic = true;
            if (!cppCall.empty()) {
                type.cpp = {cppCall + cppArguments + (parent == "Log" && !method ? ").c_str())" : ")")};
                type.result = cppResult;
            }
            // C++ knows a script by its class
            if (type.id == "call/EntityRegistry.findScript") {
                type.cpp = {"{self}.findScript<{name}>({entity})"};
                type.result = CppResult::POINTER;
            }
        } else if (kind == "Property") {
            // an event is registered for, through its event node
            static const std::unordered_set<std::string> events = getEngineEventProperties();
            if (events.count(parent + "." + name))
                continue;
            // a type a class declares, which the table lists with its members
            if (std::isupper(static_cast<unsigned char>(name[0])) && !isConstantName(name))
                continue;
            const std::string valueType = heldType(parent + "." + name, "any");
            static const std::unordered_set<std::string> statics = getEngineStaticProperties();
            const bool shared = statics.count(parent + "." + name) > 0;

            if (isConstantName(name)) {
                if (parent == "Input" && name.compare(0, 4, "KEY_") == 0) {
                    keys.push_back(name.substr(4));
                    continue;
                }
                LogicNodeType& constant = add("const/" + parent + "." + name, parent + "." + name, parent, detail, {}, {out("value", "", "number")}, {parent + "." + name});
                constant.atomic = true;
                if (const std::string* read = findCppSymbol("prop/" + parent + "." + name))
                    constant.cpp = {*read};
                continue;
            }

            std::vector<NodePin> getInputs;
            std::vector<NodePin> setInputs = {execIn()};
            if (!shared) {
                getInputs.push_back(in("self", parent.c_str(), parent));
                setInputs.push_back(in("self", parent.c_str(), parent));
            }
            setInputs.push_back(in("value", "Value", valueType));
            // function is a word of Lua, so it is read as a key
            const std::string access = (shared ? parent : std::string("{self}")) + (isLuaKeyword(name) ? "[\"" + name + "\"]" : "." + name);

            LogicNodeType& get = add("get/" + parent + "." + name, "Get " + editor::LogicNodes::getTitle(name), parent, "Reads " + parent + "." + name + ".",
                                     std::move(getInputs), {out("value", "", valueType)}, {access});
            get.atomic = true;
            const std::string* read = findCppSymbol("prop/" + parent + "." + name);
            const std::string target = shared ? std::string() : std::string("{self}.");
            if (read) {
                get.cpp = {target + *read};
                get.result = getCppResult("prop/" + parent + "." + name);
                if (!shared && get.result == CppResult::VALUE && read->find('(') == std::string::npos)
                    get.result = CppResult::MEMBER;
            }
            // one bound with a getter alone is read, not set
            static const std::unordered_set<std::string> readOnly = getEngineReadOnlyProperties();
            if (!readOnly.count(parent + "." + name)) {
                LogicNodeType& set = add("set/" + parent + "." + name, "Set " + editor::LogicNodes::getTitle(name), parent, "Sets " + parent + "." + name + ".",
                    std::move(setInputs), {execOut()}, {access + " = {value}"});
                const std::string* write = findCppSymbol("prop/" + parent + "." + name, true);
                if (read && write)
                    set.cpp = {*write == "=" ? target + *read + " = {value}" : target + *write + "({value})"};
            }
        } else if (kind == "Constant") {
            LogicNodeType& constant = add("const/" + parent + "." + name, parent + "." + name, parent, detail, {}, {out("value", "", heldType(parent + "." + name, parent))}, {parent + "." + name});
            constant.atomic = true;
            if (const std::string* read = findCppSymbol("prop/" + parent + "." + name))
                constant.cpp = {*read};
        }
    }

    for (const auto& [name, members] : classes.members) {
        LogicNodeType& type = add("enum/" + name, name, "Enums", "A value of " + name + ".", {}, {out("value", "", name)}, {name + ".{value}"});
        type.settings = {choice("value", "Value", members)};
        type.atomic = true;
        type.cpp = {"@enum/" + name + ".{value}"};
    }

    if (!keys.empty()) {
        LogicNodeType& key = add("input/key", "Key", "Input", "A keyboard key, as key events and Is Key Pressed name it.", {}, {out("value", "", "number")}, {"Input.KEY_{key}"});
        key.settings = {choice("key", "Key", keys)};
        key.settings[0].value = "SPACE";
        key.atomic = true;
        key.cpp = {"@prop/Input.KEY_{key}"};
    }
}

editor::LogicNodes::LogicNodes() {
    addEvents();

    // flow
    {
        LogicNodeType& branch = add("flow/branch", "Branch", "Flow", "Runs one side or the other.",
            {execIn(), in("condition", "Condition", "bool", 1.0f)}, {execOut("true", "True"), execOut("false", "False")}, {});
        branch.flow = LogicFlow::BRANCH;

        LogicNodeType& sequence = add("flow/sequence", "Sequence", "Flow", "Runs each output in turn.",
            {execIn()}, {execOut("then0", "1"), execOut("then1", "2"), execOut("then2", "3"), execOut("then3", "4")}, {});
        sequence.flow = LogicFlow::SEQUENCE;

        LogicNodeType& loop = add("flow/for", "For Loop", "Flow", "Runs the body once for each whole number from First to Last.",
            {execIn(), in("first", "First", "number", 1.0f), in("last", "Last", "number", 10.0f)},
            {execOut("body", "Body"), out("index", "Index", "number"), execOut("out", "Completed")}, {});
        loop.flow = LogicFlow::FOR;

        LogicNodeType& each = add("flow/forEach", "For Each", "Flow", "Runs the body once for each item of a list.",
            {execIn(), in("list", "List", "any")},
            {execOut("body", "Body"), out("index", "Index", "number"), out("item", "Item", "any"), execOut("out", "Completed")}, {});
        each.flow = LogicFlow::FOR_EACH;

        LogicNodeType& whileLoop = add("flow/while", "While Loop", "Flow", "Runs the body while the condition holds.",
            {execIn(), in("condition", "Condition", "bool")}, {execOut("body", "Body"), execOut("out", "Completed")}, {});
        whileLoop.flow = LogicFlow::WHILE;

        LogicNodeType& once = add("flow/once", "Do Once", "Flow", "Lets the first run through and stops the next ones.",
            {execIn()}, {execOut()}, {});
        once.flow = LogicFlow::ONCE;

        LogicNodeType& flip = add("flow/flipFlop", "Flip Flop", "Flow", "Runs A and B in turns, A first.",
            {execIn()}, {execOut("a", "A"), execOut("b", "B"), out("isA", "Is A", "bool")}, {});
        flip.flow = LogicFlow::FLIP_FLOP;

        LogicNodeType& stop = add("flow/return", "Return", "Flow", "Ends the event here. Result answers an event that asks, as Should Collide, or is what an On Call gives.",
            {execIn(), in("value", "Result", "bool", 1.0f)}, {}, {});
        stop.flow = LogicFlow::RETURN;
    }

    // variables
    {
        LogicNodeType& get = add("variable/get", "Get Variable", "Variables", "Reads a variable of the graph.", {}, {out("value", "", "any")}, {"self.{variable}"});
        get.settings = {setting("variable", "Variable", "parameter")};
        get.settings[0].options = getVariableTypes();
        get.atomic = true;

        LogicNodeType& set = add("variable/set", "Set Variable", "Variables", "Sets a variable of the graph.",
            {execIn(), in("value", "Value", "any")}, {execOut(), out("value", "", "any")}, {"self.{variable} = {value}"});
        set.settings = {setting("variable", "Variable", "parameter")};
        set.settings[0].options = getVariableTypes();
    }

    // the script's own entity
    {
        LogicNodeType& entity = add("self/entity", "Self Entity", "Self", "The entity the script is on.", {}, {out("value", "", "Entity")}, {"self.entity"});
        entity.atomic = true;
        LogicNodeType& scene = add("self/scene", "Self Scene", "Self", "The scene of the script's entity.", {}, {out("value", "", "Scene")}, {"self.scene"});
        scene.atomic = true;
        scene.result = CppResult::POINTER;
        LogicNodeType& object = add("self/object", "Self", "Self", "The script's entity as an engine class, as Object, Mesh or Sprite.",
            {}, {out("value", "", "Object")}, {"self._{class}"});
        object.settings = {setting("class", "Class", "text", "Object")};
        object.atomic = true;
        LogicNodeType& other = add("self/entityObject", "Entity As", "Self", "Another entity of the scene as an engine class.",
            {in("entity", "Entity", "Entity")}, {out("value", "", "any")}, {"{class}(self.scene, {entity})"});
        other.settings = {setting("class", "Class", "text", "Object")};
        other.atomic = true;
    }

    // values
    {
        LogicNodeType& number = add("value/number", "Number", "Values", "A number.", {}, {out("value", "", "number")}, {"{value}"});
        number.settings = {setting("value", "Value", "number", 0.0f)};
        number.atomic = true;
        LogicNodeType& boolean = add("value/bool", "Boolean", "Values", "True or false.", {}, {out("value", "", "bool")}, {"{value}"});
        boolean.settings = {choice("value", "Value", {"true", "false"})};
        boolean.atomic = true;
        LogicNodeType& text = add("value/string", "Text", "Values", "A piece of text.", {}, {out("value", "", "string")}, {"{value}"});
        text.settings = {setting("value", "Value", "text")};
        text.atomic = true;
        LogicNodeType& nil = add("value/nil", "Nil", "Values", "No value.", {}, {out("value", "", "any")}, {"nil"});
        nil.atomic = true;

        add("value/vector2", "Vector2", "Values", "A vector of two numbers.",
            {in("x", "X", "number", 0.0f), in("y", "Y", "number", 0.0f)}, {out("value", "", "Vector2")}, {"Vector2({x}, {y})"}).atomic = true;
        add("value/vector3", "Vector3", "Values", "A vector of three numbers.",
            {in("x", "X", "number", 0.0f), in("y", "Y", "number", 0.0f), in("z", "Z", "number", 0.0f)}, {out("value", "", "Vector3")}, {"Vector3({x}, {y}, {z})"}).atomic = true;
        add("value/vector4", "Vector4", "Values", "A vector of four numbers.",
            {in("x", "X", "number", 0.0f), in("y", "Y", "number", 0.0f), in("z", "Z", "number", 0.0f), in("w", "W", "number", 0.0f)},
            {out("value", "", "Vector4")}, {"Vector4({x}, {y}, {z}, {w})"}).atomic = true;
        add("value/quaternion", "Quaternion", "Values", "A rotation from angles around X, Y and Z.",
            {in("x", "X", "number", 0.0f), in("y", "Y", "number", 0.0f), in("z", "Z", "number", 0.0f)}, {out("value", "", "Quaternion")}, {"Quaternion({x}, {y}, {z})"}).atomic = true;
        add("value/splitVector2", "Split Vector2", "Values", "The numbers of a vector.",
            {in("vector", "Vector", "Vector2")}, {out("x", "X", "number"), out("y", "Y", "number")}, {"{vector}.x", "{vector}.y"}).atomic = true;
        add("value/splitVector3", "Split Vector3", "Values", "The numbers of a vector.",
            {in("vector", "Vector", "Vector3")}, {out("x", "X", "number"), out("y", "Y", "number"), out("z", "Z", "number")},
            {"{vector}.x", "{vector}.y", "{vector}.z"}).atomic = true;
        add("value/splitVector4", "Split Vector4", "Values", "The numbers of a vector.",
            {in("vector", "Vector", "Vector4")}, {out("x", "X", "number"), out("y", "Y", "number"), out("z", "Z", "number"), out("w", "W", "number")},
            {"{vector}.x", "{vector}.y", "{vector}.z", "{vector}.w"}).atomic = true;
        add("value/ray", "Ray", "Values", "A ray from a point, as long as its direction.",
            {in("origin", "Origin", "Vector3"), in("direction", "Direction", "Vector3")}, {out("value", "", "Ray")}, {"Ray({origin}, {direction})"}).atomic = true;
    }

    // math, on numbers and on what the engine gives operators, as vectors
    {
        auto binary = [&](const char* id, const char* name, const char* description, const char* op, float b) {
            add(std::string("math/") + id, name, "Math", description, {in("a", "A", "any", 0.0f), in("b", "B", "any", b)}, {out("value", "", "any")},
                {std::string("{a} ") + op + " {b}"});
        };
        binary("add", "Add", "A plus B.", "+", 0.0f);
        binary("subtract", "Subtract", "A minus B.", "-", 0.0f);
        binary("multiply", "Multiply", "A times B.", "*", 1.0f);
        binary("divide", "Divide", "A divided by B.", "/", 1.0f);
        add("math/modulo", "Modulo", "Math", "What is left of A divided by B.", {in("a", "A", "number", 0.0f), in("b", "B", "number", 1.0f)}, {out("value", "", "number")}, {"{a} % {b}"});
        add("math/power", "Power", "Math", "A raised to B.", {in("a", "A", "number", 0.0f), in("b", "B", "number", 2.0f)}, {out("value", "", "number")}, {"{a} ^ {b}"});
        add("math/negate", "Negate", "Math", "The value with its sign changed.", {in("a", "A", "any", 0.0f)}, {out("value", "", "any")}, {"-{a}"});

        auto function = [&](const char* id, const char* name, const char* description, const char* call, std::vector<NodePin> inputs) {
            add(std::string("math/") + id, name, "Math", description, std::move(inputs), {out("value", "", "number")}, {call}).atomic = true;
        };
        function("abs", "Absolute", "The value without its sign.", "math.abs({a})", {in("a", "A", "number", 0.0f)});
        function("floor", "Floor", "The whole number below.", "math.floor({a})", {in("a", "A", "number", 0.0f)});
        function("ceil", "Ceil", "The whole number above.", "math.ceil({a})", {in("a", "A", "number", 0.0f)});
        function("sqrt", "Square Root", "The square root.", "math.sqrt({a})", {in("a", "A", "number", 0.0f)});
        function("sin", "Sine", "The sine of an angle in radians.", "math.sin({a})", {in("a", "A", "number", 0.0f)});
        function("cos", "Cosine", "The cosine of an angle in radians.", "math.cos({a})", {in("a", "A", "number", 0.0f)});
        function("atan2", "Arctangent 2", "The angle of the point X, Y, in radians.", "math.atan({y}, {x})", {in("y", "Y", "number", 0.0f), in("x", "X", "number", 1.0f)});
        function("min", "Minimum", "The smaller of two numbers.", "math.min({a}, {b})", {in("a", "A", "number", 0.0f), in("b", "B", "number", 0.0f)});
        function("max", "Maximum", "The larger of two numbers.", "math.max({a}, {b})", {in("a", "A", "number", 0.0f), in("b", "B", "number", 0.0f)});
        function("clamp", "Clamp", "The value kept between Min and Max.", "math.max({min}, math.min({max}, {a}))",
                 {in("a", "A", "number", 0.0f), in("min", "Min", "number", 0.0f), in("max", "Max", "number", 1.0f)});
        function("random", "Random", "A random number from 0 up to 1.", "math.random()", {});
        function("randomRange", "Random Range", "A random number between Min and Max.", "randomRange({min}, {max})",
                 {in("min", "Min", "number", 0.0f), in("max", "Max", "number", 1.0f)});
        add("math/lerp", "Lerp", "Math", "A at 0, B at 1, and between them in between.",
            {in("a", "A", "any", 0.0f), in("b", "B", "any", 1.0f), in("t", "T", "number", 0.5f)}, {out("value", "", "any")}, {"lerp({a}, {b}, {t})"}).atomic = true;
        function("pi", "Pi", "The number pi.", "math.pi", {});
    }

    // comparisons and logic
    {
        auto compare = [&](const char* id, const char* name, const char* description, const char* op) {
            add(std::string("logic/") + id, name, "Logic", description, {in("a", "A", "any", 0.0f), in("b", "B", "any", 0.0f)}, {out("value", "", "bool")},
                {std::string("{a} ") + op + " {b}"});
        };
        compare("equal", "Equal", "Whether A is B.", "==");
        compare("notEqual", "Not Equal", "Whether A is not B.", "~=");
        compare("less", "Less", "Whether A is below B.", "<");
        compare("lessEqual", "Less or Equal", "Whether A is B or below it.", "<=");
        compare("greater", "Greater", "Whether A is above B.", ">");
        compare("greaterEqual", "Greater or Equal", "Whether A is B or above it.", ">=");
        add("logic/and", "And", "Logic", "Whether both hold.", {in("a", "A", "bool", 1.0f), in("b", "B", "bool", 1.0f)}, {out("value", "", "bool")}, {"{a} and {b}"});
        add("logic/or", "Or", "Logic", "Whether one of them holds.", {in("a", "A", "bool"), in("b", "B", "bool")}, {out("value", "", "bool")}, {"{a} or {b}"});
        add("logic/not", "Not", "Logic", "The opposite.", {in("a", "A", "bool")}, {out("value", "", "bool")}, {"not {a}"});
        add("logic/select", "Select", "Logic", "A when the condition holds, else B.",
            {in("condition", "Condition", "bool", 1.0f), in("a", "A", "any", 0.0f), in("b", "B", "any", 0.0f)}, {out("value", "", "any")},
            {"choose({condition}, {a}, {b})"}).atomic = true;
        add("logic/isNil", "Is Nil", "Logic", "Whether there is no value.", {in("a", "A", "any")}, {out("value", "", "bool")}, {"{a} == nil"});
    }

    // text
    {
        add("text/join", "Join", "Text", "A followed by B.", {in("a", "A", "any", ""), in("b", "B", "any", "")}, {out("value", "", "string")},
            {"tostring({a}) .. tostring({b})"}).textInputs = true;
        add("text/toString", "To Text", "Text", "A value as text.", {in("a", "A", "any", 0.0f)}, {out("value", "", "string")}, {"tostring({a})"}).atomic = true;
        add("text/toNumber", "To Number", "Text", "A text as a number, 0 when it is none.", {in("a", "A", "string", "")}, {out("value", "", "number")},
            {"(tonumber({a}) or 0)"}).atomic = true;
        add("text/length", "Length", "Text", "How many characters a text has, or items a list.", {in("a", "A", "any", "")}, {out("value", "", "number")}, {"#{a}"}).textInputs = true;
        LogicNodeType& format = add("text/format", "Format", "Text", "A text with %s, %d or %.2f replaced by the values, as string.format.",
            {in("format", "Format", "string", "%s"), in("a", "A", "any", ""), in("b", "B", "any", ""), in("c", "C", "any", "")}, {out("value", "", "string")},
            {"string.format({format}, {a}, {b}, {c})"});
        format.atomic = true;
        format.textInputs = true;
    }

    // utility
    {
        add("utility/print", "Print", "Utility", "Writes a line to the log.", {execIn(), in("text", "Text", "any", "")}, {execOut()}, {"Log.print(tostring({text}))"}).textInputs = true;

        LogicNodeType& expression = add("utility/expression", "Code Expression", "Utility",
            "A value written in the script's language, Lua or C++. It reads the inputs as a, b, c and d, and the script as self, or this in C++.",
            {in("a", "A", "any"), in("b", "B", "any"), in("c", "C", "any"), in("d", "D", "any")}, {out("value", "", "any")}, {});
        expression.settings = {setting("code", "Code", "text", "a")};

        LogicNodeType& statement = add("utility/statement", "Code", "Utility",
            "Lines written in the script's language, Lua or C++. They read the inputs as a, b, c and d, the script as self, or this in C++, and give a value with return.",
            {execIn(), in("a", "A", "any"), in("b", "B", "any"), in("c", "C", "any"), in("d", "D", "any")}, {execOut(), out("value", "", "any")}, {});
        statement.settings = {setting("body", "Code", "text")};

        add("utility/call", "Call Method", "Utility",
            "Calls a method of the script Find Script gives, or of this one: what an On Call names, or one written in code. Written as addScore(float points), it has those inputs; by its name alone, A and B.",
            {execIn(), in("self", "Target", "any"), in("a", "A", "any"), in("b", "B", "any")}, {execOut(), out("result", "", "any")},
            {}).settings = {setting("method", "Method", "text")};
    }

    // physics
    {
        LogicNodeType& raycast = add("physics/raycast", "Raycast", "Physics",
            "What a ray meets first in the scene: 2D bodies, 3D bodies, or the bounds of meshes. It passes through Ignore, the script's own entity when unlinked. Fraction is where along the ray, from 0 to 1. Only Static and the collision bits Category and Mask leave bodies out, not bounds.",
            {execIn(), in("self", "Ray", "Ray"), in("ignore", "Ignore", "Entity"), in("onlyStatic", "Only Static", "bool"), in("categoryBits", "Category", "number", 65535.0f), in("maskBits", "Mask", "number", 65535.0f)},
            {execOut(), out("hit", "Hit", "bool"), out("body", "Entity", "Entity"), out("point", "Point", "Vector3"), out("normal", "Normal", "Vector3"), out("distance", "Fraction", "number")},
            {"{self}:intersects(self.scene, RayFilter.{filter}, {onlyStatic}, {categoryBits}, {maskBits}, {ignore})"});
        for (NodePin& pin : raycast.inputs)
            pin.bits = pin.name == "categoryBits" || pin.name == "maskBits";
        raycast.settings = {choice("filter", "Finds", getEnumMembers("RayFilter"))};
        raycast.settings[0].value = "BODY_3D";
    }

    addEngineApi();

    // C++ of the nodes above; the others read the same in both
    static const std::map<std::string, std::vector<std::string>> cppCode = {
        {"variable/get", {"{variable}"}},
        {"variable/set", {"{variable} = {value}"}},
        {"self/entity", {"entity"}},
        {"self/scene", {"scene"}},
        {"self/entityObject", {"{class}(scene, {entity})"}},
        {"value/nil", {"nullptr"}},
        {"math/divide", {"nodes::divide({a}, {b})"}},
        {"math/modulo", {"nodes::modulo({a}, {b})"}},
        {"math/power", {"std::pow({a}, {b})"}},
        {"math/abs", {"std::abs({a})"}},
        {"math/floor", {"std::floor({a})"}},
        {"math/ceil", {"std::ceil({a})"}},
        {"math/sqrt", {"std::sqrt({a})"}},
        {"math/sin", {"std::sin({a})"}},
        {"math/cos", {"std::cos({a})"}},
        {"math/atan2", {"std::atan2({y}, {x})"}},
        {"math/min", {"std::min<float>({a}, {b})"}},
        {"math/max", {"std::max<float>({a}, {b})"}},
        {"math/clamp", {"std::max<float>({min}, std::min<float>({max}, {a}))"}},
        {"math/random", {"nodes::random()"}},
        {"math/randomRange", {"nodes::randomRange({min}, {max})"}},
        {"math/lerp", {"nodes::lerp({a}, {b}, {t})"}},
        {"math/pi", {"3.14159265358979f"}},
        {"logic/notEqual", {"{a} != {b}"}},
        {"logic/and", {"{a} && {b}"}},
        {"logic/or", {"{a} || {b}"}},
        {"logic/not", {"!{a}"}},
        {"logic/select", {"({condition} ? {a} : {b})"}},
        {"logic/isNil", {"{a} == nullptr"}},
        {"text/join", {"nodes::text({a}) + nodes::text({b})"}},
        {"text/toString", {"nodes::text({a})"}},
        {"text/toNumber", {"nodes::toNumber({a})"}},
        {"text/length", {"nodes::length({a})"}},
        {"text/format", {"nodes::format({format}, {a}, {b}, {c})"}},
        {"utility/print", {"Log::print(\"%s\", nodes::text({text}).c_str())"}},
        {"physics/raycast", {"{self}.intersects(scene, RayFilter::{filter}, {onlyStatic}, {categoryBits}, {maskBits}, Entity({ignore}))"}}};
    for (const auto& type : types) {
        if (isEngineType(type->id) || !type->cpp.empty())
            continue;
        auto listed = cppCode.find(type->id);
        type->cpp = listed != cppCode.end() ? listed->second : type->code;
    }
}

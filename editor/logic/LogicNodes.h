// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "graph/NodeRegistry.h"

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace doriax::editor {

    // how a node with execution pins is written
    enum class LogicFlow {
        NONE,
        EVENT,
        BRANCH,
        SEQUENCE,
        FOR,
        FOR_EACH,
        WHILE,
        ONCE,
        FLIP_FLOP,
        RETURN
    };

    // what the C++ form of a node gives
    enum class CppResult {
        VALUE,
        REFERENCE,   // one the graph can change through, as a component
        MEMBER,      // a data member, a reference when its object is one
        POINTER      // its members are reached with ->
    };

    // pin types: number, bool, string, any and the engine's classes
    struct LogicNodeType : NodeType {
        // Lua per output, or a statement; {name} is an input or setting
        std::vector<std::string> code;
        // in C++; empty when Lua only, @ looks the result up
        std::vector<std::string> cpp;
        CppResult result = CppResult::VALUE;
        LogicFlow flow = LogicFlow::NONE;
        bool atomic = false;         // a call or a name, read without parentheses
        bool textInputs = false;     // an any input left unset reads as empty text
        int event = -1;              // of the ScriptEvents catalogue, -1 for the script's start

        // whether it runs in the order its execution pins are linked
        bool runs() const;
    };

    // a method of a script, written as bool held(string what)
    struct LogicMethod {
        std::string name;
        std::string result;                                         // a variable type, empty when it gives nothing
        std::vector<std::pair<std::string, std::string>> params;    // type and name
        bool listed = false;                                        // with parentheses, which tell what it takes
    };

    class LogicNodes : public NodeRegistry {
    public:
        static const LogicNodes& get();

        const NodeType* findType(const std::string& id) const override;
        std::vector<const NodeType*> getTypes() const override;

        const LogicNodeType* find(const std::string& id) const;

        // a node's pins, with variable types and Self's class; false on a bad method
        static bool getPins(const GraphDocument& graph, const GraphNode& node, const LogicNodeType& type, std::vector<NodePin>& inputs, std::vector<NodePin>& outputs);
        static bool canLink(const std::string& fromType, const std::string& toType);

        // the pin type of a variable type, as float gives number
        static std::string getVariablePinType(const std::string& variableType);
        static const std::vector<std::string>& getVariableTypes();
        // what a new variable of a type holds
        static GraphValue getVariableDefault(const std::string& variableType);
        // the method On Call or Call Method names; false when it does not read as one
        static bool getMethod(const GraphNode& node, LogicMethod& method);
        // the On Call of that name
        static const GraphNode* findMethod(const GraphDocument& graph, const std::string& name, LogicMethod& method);
        // the pin type of what it takes or gives: an entity itself, not the object a variable holds
        static std::string getMethodPinType(const std::string& variableType);
        // numbers in a pin type, 1 for scalars
        static int getComponentCount(const std::string& pinType);
        // a method, property or constant of the engine API
        static bool isEngineType(const std::string& id);
        // setPosition as Set Position
        static std::string getTitle(const std::string& name);
        static bool isLuaKeyword(const std::string& word);
        static bool isCppKeyword(const std::string& word);
        // a bound symbol in C++, by call/, prop/ or enum/
        static const std::string* findCppSymbol(const std::string& key, bool write = false);
        // what that symbol gives when read
        static CppResult getCppResult(const std::string& key);
        // what C++ holds by pointer, as Scene
        static bool isPointerClass(const std::string& type);
        // the header of an engine class or enum, null for another type
        static const std::string* findHeader(const std::string& type);
        // the members of an engine enum, empty for another type
        static const std::vector<std::string>& getEnumMembers(const std::string& type);
        // classes built as Object(self.scene, self.entity)
        static bool isEntityClass(const std::string& type);
        // an entity in general read as one of those, or the reverse
        static bool isEntityCast(const std::string& fromType, const std::string& toType);
        // collision bits, a whole number from 0 to 65535
        static bool isBits(const GraphValue& value);

    private:
        LogicNodes();

        LogicNodeType& add(const std::string& id, const std::string& name, const std::string& category, const std::string& description,
                           std::vector<NodePin> inputs, std::vector<NodePin> outputs, std::vector<std::string> code);
        void addEvents();
        void addEngineApi();

        std::vector<std::unique_ptr<LogicNodeType>> types;
        std::map<std::string, const LogicNodeType*> byId;
    };

}

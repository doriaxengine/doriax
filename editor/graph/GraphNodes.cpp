// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "GraphNodes.h"

#include "logic/LogicNodes.h"
#include "shader/graph/ShaderNodes.h"

#include <algorithm>

using namespace doriax;

namespace {

    // the pin that takes the place of another once the text names others, empty for none
    std::string renamedPin(const std::string& pin, const std::vector<editor::NodePin>& before, const std::vector<editor::NodePin>& after) {
        auto place = [](const std::vector<editor::NodePin>& pins, const std::string& name) {
            return (size_t)(std::find_if(pins.begin(), pins.end(), [&](const editor::NodePin& item) { return item.name == name; }) - pins.begin());
        };
        const size_t at = place(before, pin);
        if (at == before.size() || place(after, pin) < after.size())
            return pin;
        return at < after.size() && place(before, after[at].name) == before.size() ? after[at].name : std::string();
    }

}

bool editor::GraphNodes::isLogic(const GraphDocument& graph) {
    return graph.kind == "logic";
}

const editor::NodeRegistry& editor::GraphNodes::getRegistry(const GraphDocument& graph) {
    if (isLogic(graph))
        return LogicNodes::get();
    return ShaderNodes::get();
}

bool editor::GraphNodes::readPins(const GraphDocument& graph, const GraphNode& node, std::vector<NodePin>& inputs, std::vector<NodePin>& outputs) {
    const NodeType* type = getRegistry(graph).findType(node.type);
    if (!type)
        return false;
    if (isLogic(graph))
        return LogicNodes::getPins(graph, node, *static_cast<const LogicNodeType*>(type), inputs, outputs);
    return ShaderNodes::getPins(node, *static_cast<const ShaderNodeType*>(type), inputs, outputs);
}

bool editor::GraphNodes::getPins(const GraphDocument& graph, const GraphNode& node, std::vector<NodePin>& inputs, std::vector<NodePin>& outputs, const NodeType** found) {
    const NodeType* type = getRegistry(graph).findType(node.type);
    if (found)
        *found = type;
    if (!type)
        return false;
    if (!readPins(graph, node, inputs, outputs)) {
        inputs = type->inputs;
        outputs = type->outputs;
    }
    return true;
}

bool editor::GraphNodes::namesPins(const std::string& setting) {
    return setting == "method" || setting == "signature";
}

void editor::GraphNodes::followPins(GraphDocument& graph, GraphNode& node, const NamedPins& before) {
    std::vector<NodePin> inputs, outputs;
    const bool reads = readPins(graph, node, inputs, outputs);

    graph.links.clear();
    for (GraphLink link : before.links) {
        bool kept = true;
        if (reads && link.toNode == node.id)
            kept = !(link.toPin = renamedPin(link.toPin, before.inputs, inputs)).empty();
        // the output of a shader's function is always out, with or without a swizzle
        if (reads && isLogic(graph) && link.fromNode == node.id)
            kept &= !(link.fromPin = renamedPin(link.fromPin, before.outputs, outputs)).empty();
        if (kept)
            graph.links.push_back(link);
    }
    node.inputs.clear();
    for (const auto& [pin, value] : before.constants) {
        const std::string name = reads ? renamedPin(pin, before.inputs, inputs) : pin;
        // an entity comes by a link only
        const bool linked = std::any_of(inputs.begin(), inputs.end(), [&](const NodePin& item) { return item.name == name && item.type == "Entity"; });
        if (!name.empty() && !linked)
            node.inputs[name] = value;
    }
}

std::string editor::GraphNodes::getPinType(const GraphDocument& graph, const GraphNode& node, const NodePin& pin) {
    if (pin.kind == PinKind::EXECUTION)
        return executionType;
    return isLogic(graph) ? pin.type : ShaderNodes::getPinType(graph, node, pin);
}

bool editor::GraphNodes::canLink(const GraphDocument& graph, const std::string& fromType, const std::string& toType) {
    if (fromType == executionType || toType == executionType)
        return fromType == toType;
    return isLogic(graph) ? LogicNodes::canLink(fromType, toType) : ShaderNodes::canLink(fromType, toType);
}

bool editor::GraphNodes::isExecutionOutput(const GraphDocument& graph, int node, const std::string& pin) {
    const GraphNode* from = graph.findNode(node);
    const NodeType* type = from ? getRegistry(graph).findType(from->type) : nullptr;
    const NodePin* output = type ? type->findOutput(pin) : nullptr;
    return output && output->kind == PinKind::EXECUTION;
}

void editor::GraphNodes::connect(GraphDocument& graph, int fromNode, const std::string& fromPin, int toNode, const std::string& toPin) {
    if (isExecutionOutput(graph, fromNode, fromPin))
        graph.connectExecution(fromNode, fromPin, toNode, toPin);
    else
        graph.connect(fromNode, fromPin, toNode, toPin);
}

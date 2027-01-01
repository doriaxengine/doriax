// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "Graph.h"
#include "NodeRegistry.h"

#include <map>
#include <string>
#include <vector>

namespace doriax::editor {

    // a node before the text that names its pins changes
    struct NamedPins {
        std::vector<NodePin> inputs, outputs;
        std::map<std::string, GraphValue> constants;
        std::vector<GraphLink> links;    // the graph's
    };

    // what differs between graph kinds
    class GraphNodes {
    public:
        // the type of a pin that orders what runs
        static constexpr const char* executionType = "execution";

        static bool isLogic(const GraphDocument& graph);
        static const NodeRegistry& getRegistry(const GraphDocument& graph);
        // a node's pins; false for an unknown type or a bad signature
        static bool readPins(const GraphDocument& graph, const GraphNode& node, std::vector<NodePin>& inputs, std::vector<NodePin>& outputs);
        // the same, with the type's own pins for a bad signature
        static bool getPins(const GraphDocument& graph, const GraphNode& node, std::vector<NodePin>& inputs, std::vector<NodePin>& outputs, const NodeType** found = nullptr);
        // a setting whose text names the pins
        static bool namesPins(const std::string& setting);
        // links and constants go with the pins the text now names
        static void followPins(GraphDocument& graph, GraphNode& node, const NamedPins& before);
        static std::string getPinType(const GraphDocument& graph, const GraphNode& node, const NodePin& pin);
        static bool canLink(const GraphDocument& graph, const std::string& fromType, const std::string& toType);
        static bool isExecutionOutput(const GraphDocument& graph, int node, const std::string& pin);
        // one link per execution output and per value input
        static void connect(GraphDocument& graph, int fromNode, const std::string& fromPin, int toNode, const std::string& toPin);
    };

}

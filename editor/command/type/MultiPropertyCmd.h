// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "PropertyCmd.h"
#include <vector>
#include <memory>
#include <utility>

namespace doriax::editor {

    class MultiPropertyCmd : public Command {
    private:
        std::vector<std::unique_ptr<Command>> commands;

    public:
        MultiPropertyCmd() {
        }

        template<typename T>
        void addPropertyCmd(Project* project, uint32_t sceneId, Entity entity, ComponentType type, 
                           std::string propertyName, T newValue, std::function<void()> onValueChanged = nullptr) {
            commands.push_back(std::make_unique<PropertyCmd<T>>(
                project, sceneId, entity, type, propertyName, newValue, onValueChanged));
        }

        void addCommand(std::unique_ptr<Command> command) {
            commands.push_back(std::move(command));
        }

        bool execute() override {
            std::vector<Command*> executedCommands;
            for (auto& cmd : commands) {
                if (!cmd->execute()){
                    for (auto it = executedCommands.rbegin(); it != executedCommands.rend(); ++it) {
                        (*it)->undo();
                    }
                    return false;
                }
                executedCommands.push_back(cmd.get());
            }
            return true;
        }

        void undo() override {
            // Undo in reverse order
            for (auto it = commands.rbegin(); it != commands.rend(); ++it) {
                (*it)->undo();
            }
        }

        bool canRedo() const override {
            for (const auto& cmd : commands) {
                if (!cmd->canRedo()) return false;
            }
            return true;
        }

        // Structural if any child is: a batch may mix an AddComponentCmd with properties.
        bool affectsStructure() const override {
            for (const auto& cmd : commands) {
                if (cmd->affectsStructure()) return true;
            }
            return false;
        }

        // child by child, the next step of one edit; else no change
        bool canMergeWith(const Command* otherCommand) const override {
            const MultiPropertyCmd* otherMultiCmd = dynamic_cast<const MultiPropertyCmd*>(otherCommand);
            if (!otherMultiCmd || otherMultiCmd->commands.size() != commands.size()) return false;
            for (size_t i = 0; i < commands.size(); i++) {
                if (!commands[i]->canMergeWith(otherMultiCmd->commands[i].get())) return false;
            }
            return true;
        }

        bool mergeWith(Command* otherCommand) override {
            if (!canMergeWith(otherCommand)) return false;
            MultiPropertyCmd* otherMultiCmd = static_cast<MultiPropertyCmd*>(otherCommand);
            for (size_t i = 0; i < commands.size(); i++) {
                commands[i]->mergeWith(otherMultiCmd->commands[i].get());
            }
            return true;
        }

    };

}

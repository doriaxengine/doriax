// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "command/Command.h"
#include "PropertyCmd.h"
#include <vector>
#include <algorithm>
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

        bool canMergeWith(const Command* otherCommand) const override {
            const MultiPropertyCmd* otherMultiCmd = dynamic_cast<const MultiPropertyCmd*>(otherCommand);
            if (!otherMultiCmd) return false;
            for (const auto& older : otherMultiCmd->commands) {
                for (const auto& cmd : commands) {
                    if (cmd->canMergeWith(older.get())) return true;
                }
            }
            return false;
        }

        // Each older child goes into the child of the same property that
        // has its entities, or stays whole, placed first
        bool mergeWith(Command* otherCommand) override {
            if (!canMergeWith(otherCommand)) return false;
            MultiPropertyCmd* otherMultiCmd = static_cast<MultiPropertyCmd*>(otherCommand);

            std::vector<std::vector<uint32_t>> targets(commands.size());
            for (size_t i = 0; i < commands.size(); i++) {
                commands[i]->getTargets(targets[i]);
            }
            const auto has = [](const std::vector<uint32_t>& list, uint32_t entity) {
                return std::find(list.begin(), list.end(), entity) != list.end();
            };

            std::vector<std::unique_ptr<Command>> kept;
            const size_t count = commands.size();
            for (auto& older : otherMultiCmd->commands) {
                std::vector<uint32_t> entities;
                older->getTargets(entities);
                // the child that shares most entities with it
                size_t best = count;
                size_t shared = 0;
                for (size_t i = 0; i < count; i++) {
                    if (!commands[i]->canMergeWith(older.get())) continue;
                    size_t common = 0;
                    for (uint32_t entity : entities) common += has(targets[i], entity) ? 1 : 0;
                    if (best == count || common > shared) {
                        best = i;
                        shared = common;
                    }
                }
                // its other entities can't be of a sibling of that child
                bool merge = best != count;
                for (size_t i = 0; merge && i < count; i++) {
                    if (i == best || !commands[i]->canMergeWith(older.get())) continue;
                    for (uint32_t entity : entities) {
                        if (!has(targets[best], entity) && has(targets[i], entity)) merge = false;
                    }
                }
                if (merge && commands[best]->mergeWith(older.get())) {
                    for (uint32_t entity : entities) {
                        if (!has(targets[best], entity)) targets[best].push_back(entity);
                    }
                } else {
                    kept.push_back(std::move(older));
                }
            }
            for (auto& cmd : commands) {
                kept.push_back(std::move(cmd));
            }
            commands = std::move(kept);
            return true;
        }

    };

}

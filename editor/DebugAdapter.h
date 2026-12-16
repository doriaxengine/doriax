// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include "json.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace doriax::editor {

    class Project;

    // The Debug Adapter Protocol, for an IDE to debug the project as Debug
    // Scene does. Runs on the main thread; write sends a framed message
    class DebugAdapter {
    public:
        // one framed message; false while it is not whole
        static bool takeMessage(std::string& buffer, nlohmann::json& message);
        static std::string pack(const nlohmann::json& message);

        DebugAdapter(Project* project, std::function<void(const std::string&)> write, bool canPlay = true);
        ~DebugAdapter();

        DebugAdapter(const DebugAdapter&) = delete;
        DebugAdapter& operator=(const DebugAdapter&) = delete;

        void receive(const nlohmann::json& message);
        void update();
        void close();
        bool isDone() const;
        bool isInitialized() const;

    private:
        enum class Mode { NONE, LAUNCH, ATTACH };

        struct Breakpoint {
            std::string file;
            int line = 0;
            bool verified = false;
            int actual = 0;
        };

        struct Output {
            std::string category;
            std::string text;
        };

        void handle(const nlohmann::json& message);
        void respond(const nlohmann::json& request, const nlohmann::json& body = nullptr, const std::string& error = "");
        void event(const std::string& name, const nlohmann::json& body = nullptr);
        void startRun();
        void stopRun();
        void endSession();
        void setBreakpoints(const nlohmann::json& request);
        nlohmann::json stackTrace(const nlohmann::json& arguments);
        bool answerVariables(const nlohmann::json& request);
        bool answerEvaluate(const nlohmann::json& request);
        void verifyBreakpoints();
        void clearBreakpoints();

        Project* project;
        std::function<void(const std::string&)> write;
        int sequence = 0;
        Mode mode = Mode::NONE;
        bool initialized = false;
        bool configured = false;
        bool pendingStart = false;
        bool noDebug = false;
        uint32_t sceneId = 0;
        bool canPlay = true;
        bool done = false;
        bool runStarted = false;
        bool runSeen = false;
        std::chrono::steady_clock::time_point runStartTime;
        bool stopped = false;
        unsigned int shownStop = 0;
        unsigned int shownRelease = 0;

        int nextBreakpoint = 0;
        std::map<int, Breakpoint> breakpoints;
        std::map<std::pair<int, std::string>, std::set<int>> files;
        std::vector<std::pair<nlohmann::json, std::chrono::steady_clock::time_point>> waiting;

        std::mutex outputMutex;
        std::vector<Output> output;
    };

    // Listens on 127.0.0.1 for one IDE at a time, for its DebugAdapter
    class DebugAdapterServer {
    public:
        explicit DebugAdapterServer(Project* project);
        ~DebugAdapterServer();

        DebugAdapterServer(const DebugAdapterServer&) = delete;
        DebugAdapterServer& operator=(const DebugAdapterServer&) = delete;

        void apply(bool enabled, int port);
        void shutdown();
        void endSession();
        void update();
        bool isRunning() const;
        bool isConnected() const;
        std::string getError() const;

    private:
        void listen(std::intptr_t socket);
        void writeClient(uint64_t id, const std::string& text);
        void closeClient(uint64_t id, bool drain);
        // with the mutex held
        void markClient(bool drain);
        void wake();

        Project* project;
        std::thread thread;
        std::atomic<bool> stopping{false};
        int port = 0;
        bool running = false;
        std::string error;

        mutable std::mutex mutex;
        std::intptr_t client = -1;
        uint64_t clientId = 0;
        uint64_t connections = 0;
        uint64_t adapterClient = 0;
        std::intptr_t closing = -1;
        std::intptr_t draining = -1;
        std::intptr_t wakeRead = -1;
        std::intptr_t wakeWrite = -1;
        std::string outbox;
        size_t outboxSent = 0;
        std::deque<nlohmann::json> inbox;
        std::unique_ptr<DebugAdapter> adapter;
    };

}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

// Before other headers: on Windows winsock2.h comes ahead of windows.h
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
// older MinGW headers do not have it
#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "DebugAdapter.h"

#include "EditorHost.h"
#include "Out.h"
#include "Project.h"
#include "util/FileUtils.h"
#include "util/SourceMaps.h"
#include "util/Util.h"

#include <algorithm>
#include <cctype>
#include <sstream>

using namespace doriax;
using json = nlohmann::json;

namespace {

#ifdef _WIN32
    using SocketHandle = SOCKET;
    // not handed to the builds and games the editor starts, which would keep the port open
    SocketHandle openSocket(int type) { return WSASocketW(AF_INET, type, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT); }
    // takes that from the listener
    SocketHandle acceptSocket(SocketHandle listener) { return ::accept(listener, nullptr, nullptr); }
    void closeSocket(SocketHandle socket) { closesocket(socket); }
    void endSocket(SocketHandle socket) { ::shutdown(socket, SD_BOTH); }
    void setNonBlocking(SocketHandle socket) { u_long on = 1; ioctlsocket(socket, FIONBIO, &on); }
    bool transient() { return WSAGetLastError() == WSAEWOULDBLOCK || WSAGetLastError() == WSAEINTR; }
#else
    using SocketHandle = int;
    // not handed to the builds and games the editor starts, which would keep the port open
#ifdef __linux__
    SocketHandle openSocket(int type) { return ::socket(AF_INET, type | SOCK_CLOEXEC, 0); }
    SocketHandle acceptSocket(SocketHandle listener) { return ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC); }
#else
    SocketHandle closedOnExec(SocketHandle socket) {
        if (socket >= 0) fcntl(socket, F_SETFD, FD_CLOEXEC);
        return socket;
    }
    SocketHandle openSocket(int type) { return closedOnExec(::socket(AF_INET, type, 0)); }
    SocketHandle acceptSocket(SocketHandle listener) { return closedOnExec(::accept(listener, nullptr, nullptr)); }
#endif
    void closeSocket(SocketHandle socket) { ::close(socket); }
    void endSocket(SocketHandle socket) { ::shutdown(socket, SHUT_RDWR); }
    void setNonBlocking(SocketHandle socket) { fcntl(socket, F_SETFL, fcntl(socket, F_GETFL, 0) | O_NONBLOCK); }
    bool transient() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
#endif

    constexpr std::intptr_t NO_SOCKET = -1;
    // references of the frames' locals, apart from values'
    constexpr int SCOPE_BASE = 1 << 24;
    constexpr size_t MAX_MESSAGE = 64u << 20;
#ifdef MSG_NOSIGNAL
    constexpr int SEND_FLAGS = MSG_NOSIGNAL;
#else
    constexpr int SEND_FLAGS = 0;
#endif

    SocketHandle handle(std::intptr_t socket) {
        return static_cast<SocketHandle>(socket);
    }

    json sourceOf(const std::string& path) {
        return {{"name", editor::FileUtils::pathToUtf8(editor::FileUtils::pathFromUtf8(path).filename())}, {"path", path}};
    }

    bool isName(const std::string& text) {
        if (text.empty() || std::isdigit(static_cast<unsigned char>(text[0]))) return false;
        return std::all_of(text.begin(), text.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
    }

    const editor::DebugVariable* findVariable(const std::vector<editor::DebugVariable>& list, const std::string& name) {
        // the last one of a name is the one in scope
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
            if (it->name == name) return &*it;
        }
        return nullptr;
    }

}

bool editor::DebugAdapter::takeMessage(std::string& buffer, json& message) {
    while (true) {
        const size_t end = buffer.find("\r\n\r\n");
        if (end == std::string::npos) {
            if (buffer.size() > 65536) buffer.clear();
            return false;
        }
        size_t length = std::string::npos;
        std::istringstream headers(buffer.substr(0, end));
        std::string header;
        while (std::getline(headers, header)) {
            std::string lower = header;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower.rfind("content-length:", 0) != 0) continue;
            const char* digits = header.c_str() + 15;
            while (*digits == ' ') digits++;
            char* after = nullptr;
            const unsigned long value = std::strtoul(digits, &after, 10);
            if (after != digits && (*after == '\0' || *after == '\r' || *after == ' ')) length = value;
        }
        if (length == std::string::npos || length > MAX_MESSAGE) {
            buffer.erase(0, end + 4);
            continue;
        }
        if (buffer.size() < end + 4 + length) return false;
        message = json::parse(buffer.substr(end + 4, length), nullptr, false);
        buffer.erase(0, end + 4 + length);
        if (!message.is_discarded()) return true;
    }
}

std::string editor::DebugAdapter::pack(const json& message) {
    const std::string body = message.dump(-1, ' ', false, json::error_handler_t::replace);
    return "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
}

editor::DebugAdapter::DebugAdapter(Project* project, std::function<void(const std::string&)> write, bool canPlay)
    : project(project), write(std::move(write)), canPlay(canPlay) {
    Out::setListener([this](LogType type, LogSource source, const std::string& text) {
        std::lock_guard<std::mutex> lock(outputMutex);
        const char* category = source == LogSource::Project ? "stdout" : (type == LogType::Error ? "stderr" : "console");
        output.push_back({category, text});
    });
}

editor::DebugAdapter::~DebugAdapter() {
    Out::setListener(nullptr);
}

void editor::DebugAdapter::respond(const json& request, const json& body, const std::string& error) {
    const json seq = request.contains("seq") && request["seq"].is_number_integer() ? request["seq"] : json(0);
    const json command = request.contains("command") && request["command"].is_string() ? request["command"] : json("");
    json response = {{"seq", ++sequence}, {"type", "response"}, {"request_seq", seq},
                     {"command", command}, {"success", error.empty()}};
    if (!error.empty()) response["message"] = error;
    if (!body.is_null()) response["body"] = body;
    write(pack(response));
}

void editor::DebugAdapter::event(const std::string& name, const json& body) {
    json message = {{"seq", ++sequence}, {"type", "event"}, {"event", name}};
    if (!body.is_null()) message["body"] = body;
    write(pack(message));
}

void editor::DebugAdapter::receive(const json& message) {
    if (done || !message.is_object() || !message.contains("type") || message["type"] != "request") return;
    try {
        handle(message);
    } catch (const std::exception& e) {
        respond(message, nullptr, std::string("Doriax could not read this request: ") + e.what());
    }
}

void editor::DebugAdapter::handle(const json& message) {
    const std::string command = message.contains("command") && message["command"].is_string() ? message["command"].get<std::string>() : "";
    const json arguments = message.contains("arguments") && message["arguments"].is_object() ? message["arguments"] : json::object();
    ScriptDebugger& debugger = project->getDebugger();

    if (command == "project") {
        respond(message, {{"path", FileUtils::pathToGenericUtf8(project->getProjectPath())}});
        done = true;
    } else if (command == "initialize") {
        if (!initialized) Out::info("%s connected to debug the project", arguments.value("clientName", std::string("An IDE")).c_str());
        initialized = true;
        respond(message, {{"supportsConfigurationDoneRequest", true}, {"supportsTerminateRequest", true},
                          {"supportTerminateDebuggee", true}, {"supportsEvaluateForHovers", true}});
        event("initialized");
    } else if (command == "launch" || command == "attach") {
        if (mode != Mode::NONE) {
            respond(message, nullptr, "This session already started");
            return;
        }
        fs::path wanted = FileUtils::pathFromUtf8(arguments.value("project", ""));
        if (!wanted.empty()) {
            if (wanted.filename() == "project.yaml") wanted = wanted.parent_path();
            if (wanted.empty()) wanted = ".";
            std::error_code wantedEc;
            std::error_code openEc;
            const fs::path asked = fs::weakly_canonical(wanted, wantedEc);
            const fs::path open = fs::weakly_canonical(project->getProjectPath(), openEc);
            if (wantedEc || openEc || project->getProjectPath().empty() || asked != open) {
                respond(message, nullptr, "This editor has " + FileUtils::pathToUtf8(project->getProjectPath()) + " open, not " + FileUtils::pathToUtf8(wanted));
                return;
            }
        }
        if (command == "launch") {
            if (project->isDebugging() || project->isAnyScenePlaying() || project->isWaitingForPlugins()) {
                respond(message, nullptr, "The project already runs a scene: stop it, or attach to it");
                return;
            }
            const std::string scene = arguments.value("scene", "");
            sceneId = project->getSelectedSceneId();
            if (!scene.empty()) {
                sceneId = 0;
                for (const SceneProject& sceneProject : project->getScenes()) {
                    if (sceneProject.name == scene || FileUtils::pathToGenericUtf8(sceneProject.filepath) == scene) sceneId = sceneProject.id;
                }
                if (!sceneId) {
                    respond(message, nullptr, "The project has no scene \"" + scene + "\"");
                    return;
                }
            }
            if (!project->getScene(sceneId)) {
                respond(message, nullptr, "The project has no scene to run");
                return;
            }
            noDebug = arguments.value("noDebug", false);
            if (noDebug && !canPlay) {
                respond(message, nullptr, "Without an editor, a scene runs only with the debugger");
                return;
            }
            pendingStart = true;
        }
        mode = command == "launch" ? Mode::LAUNCH : Mode::ATTACH;
        respond(message);
        if (pendingStart && configured) startRun();
    } else if (command == "configurationDone") {
        configured = true;
        respond(message);
        if (pendingStart) startRun();
    } else if (command == "setBreakpoints") {
        setBreakpoints(message);
    } else if (command == "setExceptionBreakpoints") {
        // a Lua error always stops
        respond(message, {{"breakpoints", json::array()}});
    } else if (command == "threads") {
        respond(message, {{"threads", json::array({{{"id", 1}, {"name", "Scene"}}})}});
    } else if (command == "stackTrace") {
        respond(message, stackTrace(arguments));
    } else if (command == "scopes") {
        const int id = arguments.value("frameId", 0);
        json scopes = json::array();
        if (id >= 1 && id <= static_cast<int>(debugger.getFrames().size())) {
            scopes.push_back({{"name", "Locals"}, {"presentationHint", "locals"}, {"variablesReference", SCOPE_BASE + id - 1}, {"expensive", false}});
        }
        respond(message, {{"scopes", scopes}});
    } else if (command == "variables") {
        if (!answerVariables(message)) waiting.push_back({message, std::chrono::steady_clock::now()});
    } else if (command == "evaluate") {
        if (!answerEvaluate(message)) waiting.push_back({message, std::chrono::steady_clock::now()});
    } else if (command == "continue") {
        debugger.resume();
        respond(message, {{"allThreadsContinued", true}});
    } else if (command == "next" || command == "stepIn" || command == "stepOut") {
        if (command == "next") debugger.stepOver();
        else if (command == "stepIn") debugger.stepInto();
        else debugger.stepOut();
        respond(message);
    } else if (command == "pause") {
        debugger.pause();
        respond(message);
    } else if (command == "terminate") {
        stopRun();
        respond(message);
    } else if (command == "disconnect") {
        if (arguments.value("terminateDebuggee", mode == Mode::LAUNCH)) stopRun();
        clearBreakpoints();
        respond(message);
        done = true;
    } else {
        respond(message, nullptr, "Doriax does not answer \"" + command + "\"");
    }
}

void editor::DebugAdapter::startRun() {
    pendingStart = false;
    runStarted = true;
    runSeen = false;
    runStartTime = std::chrono::steady_clock::now();
    if (noDebug) {
        project->start(sceneId);
    } else {
        project->startDebug(sceneId);
    }
}

void editor::DebugAdapter::stopRun() {
    if (project->isWaitingForPlugins() || project->isDebugging()) {
        project->stopDebug();
    } else if (noDebug && runSeen) {
        project->stopActivePlay();
    }
}

void editor::DebugAdapter::endSession() {
    event("exited", {{"exitCode", 0}});
    event("terminated");
    mode = Mode::NONE;
    runStarted = false;
    runSeen = false;
    stopped = false;
}

void editor::DebugAdapter::close() {
    if (mode == Mode::LAUNCH) stopRun();
    clearBreakpoints();
    done = true;
}

bool editor::DebugAdapter::isDone() const {
    return done;
}

bool editor::DebugAdapter::isInitialized() const {
    return initialized;
}

void editor::DebugAdapter::setBreakpoints(const json& request) {
    const json arguments = request.value("arguments", json::object());
    const std::string path = arguments.value("source", json::object()).value("path", "");
    std::vector<int> lines;
    for (const json& entry : arguments.value("breakpoints", json::array())) {
        if (entry.is_object() && entry.value("line", 0) > 0) lines.push_back(entry.value("line", 0));
    }
    const std::set<int> wanted(lines.begin(), lines.end());
    ScriptDebugger& debugger = project->getDebugger();

    const fs::path file = FileUtils::pathFromUtf8(path);
    int kind = 2;
    std::string key;
    std::string problem;
    if (NativeDebugger::isSource(file)) {
        kind = 1;
        key = NativeDebugger::sourceName(file);
    } else if (Util::isLuaFile(path)) {
        kind = 0;
        fs::path relative = project->normalizeToLuaRelative(file);
        for (const fs::path& made : project->getScriptOutputPaths(false)) {
            if (FileUtils::isWithin(file, made)) relative = file.lexically_relative(made);
        }
        key = FileUtils::pathToGenericUtf8(relative);
        if (relative.empty() || relative.is_absolute() || key.rfind("..", 0) == 0) problem = "This script is outside the project's Lua folder";
    } else {
        key = SourceMaps::sourceKey(file);
    }

    for (auto it = breakpoints.begin(); it != breakpoints.end();) {
        it = it->second.file == key ? breakpoints.erase(it) : std::next(it);
    }
    std::map<int, int> moved;
    if (problem.empty()) {
        // the editor's own come back when the IDE goes
        if (!files.count({kind, key})) {
            files[{kind, key}] = kind == 2 ? debugger.getSourceBreakpoints(key) : debugger.getBreakpoints(key, kind == 1);
        }
        if (kind == 2) {
            project->getSourceMaps();
            debugger.setSourceBreakpoints(key, wanted);
            moved = debugger.findSourceLines(key, wanted);
        } else {
            debugger.setBreakpoints(key, wanted, kind == 1);
        }
    }

    json answers = json::array();
    for (int line : lines) {
        Breakpoint breakpoint;
        breakpoint.file = key;
        breakpoint.line = line;
        breakpoint.verified = problem.empty() && (kind != 2 || moved.count(line));
        breakpoint.actual = kind == 2 && moved.count(line) ? moved[line] : line;
        const int id = ++nextBreakpoint;
        if (kind == 2) breakpoints[id] = breakpoint;
        json answer = {{"id", id}, {"verified", breakpoint.verified}, {"line", breakpoint.actual}};
        if (!problem.empty()) answer["message"] = problem;
        else if (!breakpoint.verified) answer["message"] = "No Lua is made from this line yet: it is checked again when the scene runs";
        answers.push_back(answer);
    }
    respond(request, {{"breakpoints", answers}});
}

void editor::DebugAdapter::verifyBreakpoints() {
    ScriptDebugger& debugger = project->getDebugger();
    for (auto& [id, breakpoint] : breakpoints) {
        const std::map<int, int> moved = debugger.findSourceLines(breakpoint.file, {breakpoint.line});
        const bool verified = moved.count(breakpoint.line) > 0;
        const int actual = verified ? moved.at(breakpoint.line) : breakpoint.line;
        if (verified == breakpoint.verified && actual == breakpoint.actual) continue;
        breakpoint.verified = verified;
        breakpoint.actual = actual;
        event("breakpoint", {{"reason", "changed"}, {"breakpoint", {{"id", id}, {"verified", verified}, {"line", actual}}}});
    }
}

void editor::DebugAdapter::clearBreakpoints() {
    ScriptDebugger& debugger = project->getDebugger();
    for (const auto& [file, lines] : files) {
        if (file.first == 2) debugger.setSourceBreakpoints(file.second, lines);
        else debugger.setBreakpoints(file.second, lines, file.first == 1);
    }
    files.clear();
    breakpoints.clear();
}

json editor::DebugAdapter::stackTrace(const json& arguments) {
    ScriptDebugger& debugger = project->getDebugger();
    json frames = json::array();
    const std::vector<DebugFrame>& stack = debugger.getFrames();
    if (debugger.getState() != ScriptDebugger::State::STOPPED) {
        return {{"stackFrames", frames}, {"totalFrames", 0}};
    }
    const int first = std::max(0, arguments.value("startFrame", 0));
    const int levels = arguments.value("levels", 0);
    const int last = levels > 0 ? static_cast<int>(std::min<long long>(stack.size(), static_cast<long long>(first) + levels)) : static_cast<int>(stack.size());
    for (int i = first; i < last; i++) {
        const DebugFrame& frame = stack[i];
        json entry = {{"id", i + 1}, {"name", frame.name}, {"line", frame.line}, {"column", 1}};
        std::error_code ec;
        if (!frame.mappedSource.empty()) {
            entry["source"] = sourceOf(frame.mappedSource);
            entry["line"] = frame.mappedLine;
        } else if (debugger.isNativeStop()) {
            entry["source"] = sourceOf(frame.source);
            if (!debugger.isProjectFrame(frame)) entry["presentationHint"] = "subtle";
        } else {
            const fs::path file = project->resolveLuaChunk(frame.source);
            if (fs::is_regular_file(file, ec)) entry["source"] = sourceOf(FileUtils::pathToUtf8(file));
            else entry["source"] = {{"name", frame.source}};
        }
        frames.push_back(entry);
    }
    return {{"stackFrames", frames}, {"totalFrames", stack.size()}};
}

bool editor::DebugAdapter::answerVariables(const json& request) {
    ScriptDebugger& debugger = project->getDebugger();
    const int reference = request.value("arguments", json::object()).value("variablesReference", 0);
    if (debugger.getState() != ScriptDebugger::State::STOPPED) {
        respond(request, {{"variables", json::array()}});
        return true;
    }
    const int frame = reference >= SCOPE_BASE ? reference - SCOPE_BASE : -1;
    if (reference <= 0 || (reference >= SCOPE_BASE && frame >= static_cast<int>(debugger.getFrames().size()))) {
        respond(request, {{"variables", json::array()}});
        return true;
    }
    const std::vector<DebugVariable>* list = frame >= 0 ? debugger.getVariables(frame) : debugger.getFields(reference);
    if (!list) return false;
    json variables = json::array();
    for (const DebugVariable& variable : *list) {
        variables.push_back({{"name", variable.name}, {"value", variable.value}, {"type", variable.type}, {"variablesReference", variable.ref}});
    }
    respond(request, {{"variables", variables}});
    return true;
}

// a variable of the frame, or a field of one, as "player.health"
bool editor::DebugAdapter::answerEvaluate(const json& request) {
    ScriptDebugger& debugger = project->getDebugger();
    const json arguments = request.value("arguments", json::object());
    std::string expression = arguments.value("expression", "");
    expression.erase(0, expression.find_first_not_of(" \t"));
    expression.erase(expression.find_last_not_of(" \t") + 1);
    std::vector<std::string> names(1);
    for (char c : expression) {
        if (c == '.') names.emplace_back();
        else names.back().push_back(c);
    }
    if (!std::all_of(names.begin(), names.end(), isName)) {
        respond(request, nullptr, "Only names of variables and their fields, as player.health");
        return true;
    }
    if (debugger.getState() != ScriptDebugger::State::STOPPED) {
        respond(request, nullptr, "The scene is not stopped");
        return true;
    }
    const int id = arguments.value("frameId", debugger.getSelectedFrame() + 1);
    if (id < 1 || id > static_cast<int>(debugger.getFrames().size())) {
        respond(request, nullptr, "No such frame");
        return true;
    }
    const std::vector<DebugVariable>* list = debugger.getVariables(id - 1);
    for (size_t i = 0; list; i++) {
        const DebugVariable* found = findVariable(*list, names[i]);
        if (!found) {
            respond(request, nullptr, "No " + names[i] + " here");
            return true;
        }
        if (i + 1 == names.size()) {
            respond(request, {{"result", found->value}, {"type", found->type}, {"variablesReference", found->ref}});
            return true;
        }
        if (found->ref == 0) {
            respond(request, nullptr, names[i] + " has no fields");
            return true;
        }
        list = debugger.getFields(found->ref);
    }
    return false;
}

void editor::DebugAdapter::update() {
    std::vector<Output> lines;
    {
        std::lock_guard<std::mutex> lock(outputMutex);
        lines.swap(output);
    }
    if (mode != Mode::NONE) {
        for (const Output& line : lines) {
            event("output", {{"category", line.category}, {"output", line.text + "\n"}});
        }
    }

    const auto now = std::chrono::steady_clock::now();
    for (size_t i = 0; i < waiting.size();) {
        const json request = waiting[i].first;
        const bool late = now - waiting[i].second > std::chrono::seconds(5);
        bool answered = true;
        try {
            answered = request["command"] == "variables" ? answerVariables(request) : answerEvaluate(request);
        } catch (const std::exception& e) {
            respond(request, nullptr, std::string("Doriax could not read this request: ") + e.what());
        }
        if (!answered && late) respond(request, nullptr, "The scene did not answer");
        if (answered || late) waiting.erase(waiting.begin() + i);
        else i++;
    }

    if (mode == Mode::NONE || pendingStart) return;
    ScriptDebugger& debugger = project->getDebugger();
    const bool active = project->isWaitingForPlugins() || debugger.isActive() || (noDebug && project->isAnyScenePlaying());
    if (active && !runSeen) {
        runSeen = true;
        runStarted = true;
    }
    if (debugger.getReleaseCount() != shownRelease) {
        shownRelease = debugger.getReleaseCount();
        verifyBreakpoints();
    }

    const bool isStopped = debugger.getState() == ScriptDebugger::State::STOPPED;
    if (isStopped && debugger.getStopCount() != shownStop) {
        shownStop = debugger.getStopCount();
        stopped = true;
        const std::string reason = debugger.getStopReason();
        const std::string kind = reason == "error" ? "exception" : (reason == "breakpoint" || reason == "step" || reason == "pause") ? reason : "pause";
        json body = {{"reason", kind}, {"threadId", 1}, {"allThreadsStopped", true}};
        if (!debugger.getStopMessage().empty()) body["text"] = debugger.getStopMessage();
        if (kind == "exception") body["description"] = "Error";
        event("stopped", body);
    } else if (!isStopped && stopped) {
        stopped = false;
        event("continued", {{"threadId", 1}, {"allThreadsContinued", true}});
    }

    // the run ended, or a refused start never began it
    const bool ended = runSeen && !active;
    const bool refused = mode == Mode::LAUNCH && runStarted && !runSeen && now - runStartTime > std::chrono::seconds(2);
    if (ended || refused) {
        endSession();
    }
}

editor::DebugAdapterServer::DebugAdapterServer(Project* project) : project(project) {
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
}

editor::DebugAdapterServer::~DebugAdapterServer() {
    shutdown();
#ifdef _WIN32
    WSACleanup();
#endif
}

void editor::DebugAdapterServer::apply(bool enabled, int port) {
    if (enabled && running && port == this->port) return;
    shutdown();
    error.clear();
    if (!enabled) return;

    const auto fail = [this](const std::string& reason) {
        error = reason;
        Out::error("Debug adapter: %s", error.c_str());
    };
    const SocketHandle listener = openSocket(SOCK_STREAM);
    if (static_cast<std::intptr_t>(listener) == NO_SOCKET) {
        fail("Could not open a socket");
        return;
    }
#ifndef _WIN32
    // on Windows it would let a second editor share the port
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#endif
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || ::listen(listener, 1) != 0) {
        closeSocket(listener);
        fail("Could not listen on port " + std::to_string(port) + ". Another program may be using it.");
        return;
    }
    // wakes the thread when there is something to send
    const SocketHandle receiver = openSocket(SOCK_DGRAM);
    const SocketHandle sender = openSocket(SOCK_DGRAM);
    sockaddr_in wake = {};
    wake.sin_family = AF_INET;
    wake.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t wakeSize = sizeof(wake);
    if (static_cast<std::intptr_t>(receiver) == NO_SOCKET || static_cast<std::intptr_t>(sender) == NO_SOCKET ||
            bind(receiver, reinterpret_cast<const sockaddr*>(&wake), sizeof(wake)) != 0 ||
            getsockname(receiver, reinterpret_cast<sockaddr*>(&wake), &wakeSize) != 0 ||
            connect(sender, reinterpret_cast<const sockaddr*>(&wake), sizeof(wake)) != 0) {
        for (SocketHandle open : {receiver, sender, listener}) {
            if (static_cast<std::intptr_t>(open) != NO_SOCKET) closeSocket(open);
        }
        fail("Could not open a socket");
        return;
    }
    setNonBlocking(receiver);
    setNonBlocking(sender);
    setNonBlocking(listener);
    wakeRead = static_cast<std::intptr_t>(receiver);
    wakeWrite = static_cast<std::intptr_t>(sender);
    this->port = port;
    running = true;
    stopping = false;
    thread = std::thread([this, listener]() { listen(static_cast<std::intptr_t>(listener)); });
    Out::info("Debug adapter listening on 127.0.0.1:%d", port);
}

void editor::DebugAdapterServer::shutdown() {
    if (thread.joinable()) {
        stopping = true;
        {
            std::lock_guard<std::mutex> lock(mutex);
            wake();
        }
        thread.join();
    }
    running = false;
    if (adapter) adapter->close();
    adapter.reset();
    std::lock_guard<std::mutex> lock(mutex);
    markClient(false);
    inbox.clear();
    for (std::intptr_t* wake : {&wakeRead, &wakeWrite}) {
        if (*wake != NO_SOCKET) closeSocket(handle(*wake));
        *wake = NO_SOCKET;
    }
}

// On a thread of its own: connections and what they send
void editor::DebugAdapterServer::listen(std::intptr_t socket) {
    const SocketHandle listener = handle(socket);
    std::string buffer;
    // a port check that asked only for the project gives way
    bool talked = false;
    while (!stopping) {
        bool pushed = false;
        // with the mutex held: an ended session's client says nothing
        const auto drop = [&](std::intptr_t old) {
            closeSocket(handle(old));
            if (old != closing && old != draining) {
                inbox.push_back({{"gone", clientId}});
                pushed = true;
            }
            if (old == client) {
                client = NO_SOCKET;
                outbox.clear();
                outboxSent = 0;
            }
            closing = NO_SOCKET;
            draining = NO_SOCKET;
        };
        std::intptr_t current = NO_SOCKET;
        bool sending = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (client != NO_SOCKET && (client == closing || (client == draining && outboxSent == outbox.size()))) drop(client);
            current = client;
            sending = current != NO_SOCKET && outboxSent < outbox.size();
        }
        bool listenerReady = false;
        bool clientReady = false;
        bool clientWritable = false;
#ifdef _WIN32
        fd_set readable;
        fd_set writable;
        FD_ZERO(&readable);
        FD_ZERO(&writable);
        FD_SET(listener, &readable);
        FD_SET(handle(wakeRead), &readable);
        if (current != NO_SOCKET) FD_SET(handle(current), &readable);
        if (sending) FD_SET(handle(current), &writable);
        timeval timeout = {0, 100000};
        if (select(0, &readable, &writable, nullptr, &timeout) <= 0) continue;
        listenerReady = FD_ISSET(listener, &readable);
        clientReady = current != NO_SOCKET && FD_ISSET(handle(current), &readable);
        clientWritable = sending && FD_ISSET(handle(current), &writable);
#else
        pollfd sockets[3] = {{listener, POLLIN, 0}, {handle(wakeRead), POLLIN, 0},
                             {current != NO_SOCKET ? handle(current) : -1, static_cast<short>(POLLIN | (sending ? POLLOUT : 0)), 0}};
        if (poll(sockets, 3, 100) <= 0) continue;
        listenerReady = (sockets[0].revents & POLLIN) != 0;
        clientReady = current != NO_SOCKET && (sockets[2].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0;
        clientWritable = sending && (sockets[2].revents & POLLOUT) != 0;
#endif
        char signal[64];
        while (recv(handle(wakeRead), signal, sizeof(signal), 0) > 0) {
        }

        if (clientWritable) {
            std::string chunk;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (client == current && client != closing) chunk = outbox.substr(outboxSent, 65536);
            }
            const int written = chunk.empty() ? 0 : static_cast<int>(send(handle(current), chunk.data(), static_cast<int>(chunk.size()), SEND_FLAGS));
            std::lock_guard<std::mutex> lock(mutex);
            if (client == current && client != closing && written > 0) {
                outboxSent += static_cast<size_t>(written);
                if (outboxSent == outbox.size()) {
                    outbox.clear();
                    outboxSent = 0;
                } else if (outboxSent > outbox.size() / 2) {
                    outbox.erase(0, outboxSent);
                    outboxSent = 0;
                }
            } else if (client == current && written < 0 && !transient()) {
                drop(current);
                current = NO_SOCKET;
            }
        }
        if (current != NO_SOCKET && clientReady) {
            char data[16384];
            const int received = static_cast<int>(recv(handle(current), data, sizeof(data), 0));
            if (received == 0 || (received < 0 && !transient())) {
                std::lock_guard<std::mutex> lock(mutex);
                if (client == current) drop(current);
            } else if (received > 0) {
                buffer.append(data, static_cast<size_t>(received));
                json message;
                while (DebugAdapter::takeMessage(buffer, message)) {
                    if (!message.is_object() || !message.contains("command") || message["command"] != "project") talked = true;
                    std::lock_guard<std::mutex> lock(mutex);
                    inbox.push_back({{"message", message}, {"id", clientId}});
                    pushed = true;
                }
            }
        }
        if (listenerReady) {
            const SocketHandle accepted = acceptSocket(listener);
            if (static_cast<std::intptr_t>(accepted) != NO_SOCKET) {
#ifdef SO_NOSIGPIPE
                int noSignal = 1;
                setsockopt(accepted, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal));
#endif
                std::lock_guard<std::mutex> lock(mutex);
                // one IDE at a time
                if (client != NO_SOCKET && talked && client != closing && client != draining) {
                    closeSocket(accepted);
                } else {
                    if (client != NO_SOCKET) drop(client);
                    setNonBlocking(accepted);
                    client = static_cast<std::intptr_t>(accepted);
                    clientId = ++connections;
                    buffer.clear();
                    talked = false;
                    inbox.push_back({{"connect", clientId}});
                    pushed = true;
                }
            }
        }

        if (pushed) getEditorHost().enqueueMainThreadTask([]() {});
    }
    closeSocket(listener);
}

// only to the client its adapter came for
void editor::DebugAdapterServer::writeClient(uint64_t id, const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex);
    if (client == NO_SOCKET || id != clientId || closing == client || draining == client) return;
    outbox += text;
    if (outbox.size() - outboxSent > MAX_MESSAGE) {
        markClient(false);
        return;
    }
    wake();
}

void editor::DebugAdapterServer::closeClient(uint64_t id, bool drain) {
    std::lock_guard<std::mutex> lock(mutex);
    if (id == clientId) markClient(drain);
}

// the thread that reads it closes it, after what is left to send when drained
void editor::DebugAdapterServer::markClient(bool drain) {
    if (client == NO_SOCKET) return;
    if (!thread.joinable()) {
        closeSocket(handle(client));
        client = NO_SOCKET;
        closing = NO_SOCKET;
        draining = NO_SOCKET;
        outbox.clear();
        outboxSent = 0;
        return;
    }
    if (drain) {
        draining = client;
    } else {
        endSocket(handle(client));
        closing = client;
        outbox.clear();
        outboxSent = 0;
    }
    wake();
}

void editor::DebugAdapterServer::wake() {
    if (wakeWrite != NO_SOCKET) send(handle(wakeWrite), "w", 1, SEND_FLAGS);
}

void editor::DebugAdapterServer::endSession() {
    if (adapter) adapter->close();
    adapter.reset();
    std::lock_guard<std::mutex> lock(mutex);
    markClient(false);
    inbox.clear();
}

void editor::DebugAdapterServer::update() {
    std::deque<json> events;
    {
        std::lock_guard<std::mutex> lock(mutex);
        events.swap(inbox);
    }
    if (!events.empty()) getEditorHost().requestFrame();
    for (const json& item : events) {
        if (item.contains("connect")) {
            // the old one first, as only one hears the Output
            adapter.reset();
            adapterClient = item["connect"].get<uint64_t>();
            adapter = std::make_unique<DebugAdapter>(project, [this, id = adapterClient](const std::string& text) { writeClient(id, text); });
        } else if (item.contains("gone")) {
            if (adapter && item["gone"].get<uint64_t>() == adapterClient) {
                // a check for the port says nothing
                if (adapter->isInitialized()) Out::info("The IDE that debugged the project disconnected");
                adapter->close();
                adapter.reset();
            }
        } else if (adapter && item["id"].get<uint64_t>() == adapterClient) {
            adapter->receive(item["message"]);
        }
    }
    if (adapter) {
        adapter->update();
        if (adapter->isDone()) {
            adapter.reset();
            closeClient(adapterClient, true);
        }
    }
}

bool editor::DebugAdapterServer::isRunning() const {
    return running;
}

bool editor::DebugAdapterServer::isConnected() const {
    return adapter != nullptr;
}

std::string editor::DebugAdapterServer::getError() const {
    return error;
}

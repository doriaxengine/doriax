// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT
//
// The Doriax editor's API for the C++ editor part of a plugin, over
// doriax_editor.h. Experimental: it can change between editor versions.
//
//     #include "DoriaxEditor.h"
//     using namespace doriax_editor;
//
//     DORIAX_EDITOR_PLUGIN() {
//         Editor::addMenuItem("My Tools/Hello", [] { Editor::log("Hello"); });
//     }
//
// Everything runs on the editor's main thread. A plugin that starts threads
// ends them when it is unloaded, in an object that lives as long as it does.

#pragma once

#include "doriax_editor.h"

#include <algorithm>
#include <cerrno>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <initializer_list>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <stdexcept>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace doriax_editor {

    // A value of an editor action, in its arguments or its data: nothing,
    // a boolean, a number, a text, a list or an object with named values
    class Value {
    public:
        enum class Type { Null, Boolean, Number, String, List, Object };

        Value() = default;
        Value(std::nullptr_t) {}
        Value(bool value) : kind(Type::Boolean), boolean(value) {}
        Value(int value) : kind(Type::Number), number(value), integer(value), whole(true) {}
        Value(unsigned int value) : kind(Type::Number), number(value), integer(value), whole(true) {}
        Value(long value) : kind(Type::Number), number(static_cast<double>(value)), integer(value), whole(true) {}
        Value(unsigned long value) : kind(Type::Number), number(static_cast<double>(value)), integer(static_cast<long long>(value)), whole(true) {}
        Value(long long value) : kind(Type::Number), number(static_cast<double>(value)), integer(value), whole(true) {}
        Value(unsigned long long value) : kind(Type::Number), number(static_cast<double>(value)), integer(static_cast<long long>(value)), whole(true) {}
        Value(float value) : kind(Type::Number), number(value) {}
        Value(double value) : kind(Type::Number), number(value) {}
        Value(const char* value) : kind(Type::String), text(value ? value : "") {}
        Value(const std::string& value) : kind(Type::String), text(value) {}

        static Value list() {
            Value value;
            value.kind = Type::List;
            return value;
        }

        static Value object() {
            Value value;
            value.kind = Type::Object;
            return value;
        }

        Type type() const { return kind; }
        bool isNull() const { return kind == Type::Null; }

        // The value, or the fallback when it is of another type
        bool asBool(bool fallback = false) const { return kind == Type::Boolean ? boolean : fallback; }
        double asNumber(double fallback = 0) const { return kind == Type::Number ? number : fallback; }
        long long asInt(long long fallback = 0) const {
            if (kind != Type::Number) return fallback;
            if (whole) return integer;
            // the nearest one for a number past what a long long holds
            if (std::isnan(number)) return fallback;
            if (number >= 9223372036854775807.0) return std::numeric_limits<long long>::max();
            if (number <= -9223372036854775808.0) return std::numeric_limits<long long>::min();
            return static_cast<long long>(number);
        }
        std::string asString(const std::string& fallback = "") const { return kind == Type::String ? text : fallback; }

        // Items of a list or values of an object
        size_t size() const { return values.size(); }
        // Names of an object's values, in their order
        const std::vector<std::string>& keys() const { return names; }

        bool has(const std::string& name) const { return find(name) != nullptr; }

        // A named value; writing to one turns nothing into an object
        Value& operator[](const std::string& name) {
            if (kind == Type::Null) kind = Type::Object;
            if (kind != Type::Object) throw std::logic_error("Value: not an object");
            for (size_t i = 0; i < names.size(); i++) {
                if (names[i] == name) return values[i];
            }
            names.push_back(name);
            values.emplace_back();
            return values.back();
        }
        Value& operator[](const char* name) { return (*this)[std::string(name)]; }

        // Nothing when the object has no such value
        const Value& operator[](const std::string& name) const {
            const Value* found = find(name);
            return found ? *found : nothing();
        }
        const Value& operator[](const char* name) const { return (*this)[std::string(name)]; }

        // An item of a list, from 0; nothing when out of it
        // Of any integer type, and also on a value that is not const, where
        // a 0 would be as near a null name as an index
        template<typename Index, typename std::enable_if<std::is_integral<Index>::value && !std::is_same<Index, bool>::value, int>::type = 0>
        const Value& operator[](Index index) const {
            const long long place = static_cast<long long>(index);
            return (kind == Type::List && place >= 0 && static_cast<unsigned long long>(place) < values.size())
                ? values[static_cast<size_t>(place)] : nothing();
        }
        template<typename Index, typename std::enable_if<std::is_integral<Index>::value && !std::is_same<Index, bool>::value, int>::type = 0>
        const Value& operator[](Index index) {
            return static_cast<const Value&>(*this)[index];
        }

        // Adds to a list; turns nothing into one
        void push(const Value& value) {
            if (kind == Type::Null) kind = Type::List;
            if (kind != Type::List) throw std::logic_error("Value: not a list");
            values.push_back(value);
        }

        // As JSON
        std::string dump() const {
            std::string out;
            write(out);
            return out;
        }

        // False when the text is not JSON
        static bool parse(const std::string& json, Value& out) {
            const char* at = json.c_str();
            Value value;
            if (!read(at, value, 0)) return false;
            skipSpaces(at);
            if (*at != '\0') return false;
            out = std::move(value);
            return true;
        }

    private:
        Type kind = Type::Null;
        bool boolean = false;
        double number = 0;
        long long integer = 0;
        // a number with no fraction, kept exact
        bool whole = false;
        std::string text;
        std::vector<std::string> names;
        std::vector<Value> values;

        static const Value& nothing() {
            static const Value value;
            return value;
        }

        const Value* find(const std::string& name) const {
            if (kind != Type::Object) return nullptr;
            for (size_t i = 0; i < names.size(); i++) {
                if (names[i] == name) return &values[i];
            }
            return nullptr;
        }

        static void writeText(std::string& out, const std::string& value) {
            out += '"';
            for (unsigned char c : value) {
                switch (c) {
                    case '"': out += "\\\""; break;
                    case '\\': out += "\\\\"; break;
                    case '\n': out += "\\n"; break;
                    case '\r': out += "\\r"; break;
                    case '\t': out += "\\t"; break;
                    default:
                        if (c < 0x20) {
                            char code[8];
                            std::snprintf(code, sizeof(code), "\\u%04x", c);
                            out += code;
                        } else {
                            out += static_cast<char>(c);
                        }
                }
            }
            out += '"';
        }

        void write(std::string& out) const {
            switch (kind) {
                case Type::Null: out += "null"; break;
                case Type::Boolean: out += boolean ? "true" : "false"; break;
                case Type::Number: {
                    char digits[40];
                    if (whole) {
                        std::snprintf(digits, sizeof(digits), "%lld", integer);
                    } else if (!std::isfinite(number)) {
                        std::snprintf(digits, sizeof(digits), "null");
                    } else {
                        std::snprintf(digits, sizeof(digits), "%.17g", number);
                        // JSON's point, whatever the program's locale writes
                        const char point = *std::localeconv()->decimal_point;
                        for (char* digit = digits; *digit; digit++) {
                            if (*digit == point) *digit = '.';
                        }
                        // a number with a fraction stays one
                        if (!std::strpbrk(digits, ".eE")) std::strcat(digits, ".0");
                    }
                    out += digits;
                    break;
                }
                case Type::String: writeText(out, text); break;
                case Type::List:
                    out += '[';
                    for (size_t i = 0; i < values.size(); i++) {
                        if (i > 0) out += ',';
                        values[i].write(out);
                    }
                    out += ']';
                    break;
                case Type::Object:
                    out += '{';
                    for (size_t i = 0; i < values.size(); i++) {
                        if (i > 0) out += ',';
                        writeText(out, names[i]);
                        out += ':';
                        values[i].write(out);
                    }
                    out += '}';
                    break;
            }
        }

        static void skipSpaces(const char*& at) {
            while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r') at++;
        }

        static bool readHex(const char*& at, unsigned& code) {
            code = 0;
            for (int i = 0; i < 4; i++) {
                const char c = *at++;
                code <<= 4;
                if (c >= '0' && c <= '9') code |= static_cast<unsigned>(c - '0');
                else if (c >= 'a' && c <= 'f') code |= static_cast<unsigned>(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') code |= static_cast<unsigned>(c - 'A' + 10);
                else return false;
            }
            return true;
        }

        static void appendUtf8(std::string& out, unsigned code) {
            if (code < 0x80) {
                out += static_cast<char>(code);
            } else if (code < 0x800) {
                out += static_cast<char>(0xC0 | (code >> 6));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else if (code < 0x10000) {
                out += static_cast<char>(0xE0 | (code >> 12));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else {
                out += static_cast<char>(0xF0 | (code >> 18));
                out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
        }

        static bool readText(const char*& at, std::string& out) {
            if (*at != '"') return false;
            at++;
            while (*at != '"') {
                if (*at == '\0') return false;
                if (*at != '\\') {
                    out += *at++;
                    continue;
                }
                at++;
                switch (*at++) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        unsigned code = 0;
                        if (!readHex(at, code)) return false;
                        // two of them for a character past U+FFFF
                        if (code >= 0xD800 && code < 0xDC00 && at[0] == '\\' && at[1] == 'u') {
                            const char* next = at + 2;
                            unsigned low = 0;
                            if (readHex(next, low) && low >= 0xDC00 && low < 0xE000) {
                                code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                                at = next;
                            }
                        }
                        // half of a pair alone is no character
                        if (code >= 0xD800 && code < 0xE000) code = 0xFFFD;
                        appendUtf8(out, code);
                        break;
                    }
                    default: return false;
                }
            }
            at++;
            return true;
        }

        static bool read(const char*& at, Value& out, int depth) {
            if (depth > 64) return false;
            skipSpaces(at);
            if (*at == '{') {
                at++;
                out = object();
                skipSpaces(at);
                if (*at == '}') {
                    at++;
                    return true;
                }
                while (true) {
                    skipSpaces(at);
                    std::string name;
                    if (!readText(at, name)) return false;
                    skipSpaces(at);
                    if (*at++ != ':') return false;
                    Value value;
                    if (!read(at, value, depth + 1)) return false;
                    out[name] = std::move(value);
                    skipSpaces(at);
                    if (*at == ',') {
                        at++;
                        continue;
                    }
                    return *at++ == '}';
                }
            }
            if (*at == '[') {
                at++;
                out = list();
                skipSpaces(at);
                if (*at == ']') {
                    at++;
                    return true;
                }
                while (true) {
                    Value value;
                    if (!read(at, value, depth + 1)) return false;
                    out.values.push_back(std::move(value));
                    skipSpaces(at);
                    if (*at == ',') {
                        at++;
                        continue;
                    }
                    return *at++ == ']';
                }
            }
            if (*at == '"') {
                out.kind = Type::String;
                return readText(at, out.text);
            }
            if (std::strncmp(at, "true", 4) == 0) {
                at += 4;
                out = Value(true);
                return true;
            }
            if (std::strncmp(at, "false", 5) == 0) {
                at += 5;
                out = Value(false);
                return true;
            }
            if (std::strncmp(at, "null", 4) == 0) {
                at += 4;
                out = Value();
                return true;
            }
            // a number as JSON writes it, or nothing
            const auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
            const char* end = at;
            if (*end == '-') end++;
            if (*end == '0') {
                end++;
            } else if (*end >= '1' && *end <= '9') {
                while (isDigit(*end)) end++;
            } else {
                return false;
            }
            bool whole = true;
            if (*end == '.') {
                whole = false;
                if (!isDigit(*++end)) return false;
                while (isDigit(*end)) end++;
            }
            if (*end == 'e' || *end == 'E') {
                whole = false;
                end++;
                if (*end == '+' || *end == '-') end++;
                if (!isDigit(*end)) return false;
                while (isDigit(*end)) end++;
            }
            std::string digits(at, end);
            at = end;
            if (whole) {
                errno = 0;
                const long long integer = std::strtoll(digits.c_str(), nullptr, 10);
                // past a long long it stays a number, not the nearest one
                if (errno != ERANGE) {
                    out = Value(integer);
                    return true;
                }
            }
            // strtod reads the point of the program's locale
            const char point = *std::localeconv()->decimal_point;
            for (char& digit : digits) {
                if (digit == '.') digit = point;
            }
            const double number = std::strtod(digits.c_str(), nullptr);
            // past what a double holds, which JSON could not write back
            if (!std::isfinite(number)) return false;
            out = Value(number);
            return true;
        }
    };

    namespace detail {

        struct RunFunctions {
            std::function<void(const std::string&, int)> done;
            std::function<void(const std::string&)> line;
            std::list<std::shared_ptr<void>>::iterator self;
            int id = 0;
        };

        struct State {
            const DoriaxEditorApi* api = nullptr;
            // the plugin's functions, which the editor calls by address
            std::list<std::shared_ptr<void>> functions;
            // the functions of each program still running, by its id
            std::map<int, std::list<std::shared_ptr<void>>::iterator> runs;
        };

        inline State& state() {
            static State value;
            return value;
        }

        inline const DoriaxEditorApi* api() {
            const DoriaxEditorApi* value = state().api;
            if (!value) throw std::logic_error("the editor API is used before the plugin started");
            return value;
        }

        // An exception must not reach the editor
        template<typename Function>
        void guard(Function&& function) noexcept {
            try {
                function();
            } catch (const std::exception& e) {
                if (state().api) state().api->fail(state().api->host, e.what());
            } catch (...) {
                if (state().api) state().api->fail(state().api->host, "unknown exception");
            }
        }

        template<typename Signature>
        void* keep(std::function<Signature> function) {
            auto kept = std::make_shared<std::function<Signature>>(std::move(function));
            state().functions.push_back(kept);
            return kept.get();
        }

        inline void callback(void* user) {
            guard([user] { (*static_cast<std::function<void()>*>(user))(); });
        }

        inline const char* eventCallback(void* user, const char* const* args, int count) {
            // kept for the editor to read after the function returns
            static std::string answer;
            answer.clear();
            guard([&] {
                std::vector<std::string> list;
                for (int i = 0; i < count; i++) list.emplace_back(args[i]);
                answer = (*static_cast<std::function<std::string(const std::vector<std::string>&)>*>(user))(list);
            });
            return answer.empty() ? nullptr : answer.c_str();
        }


        inline void lineCallback(void* user, const char* line) {
            RunFunctions* functions = static_cast<RunFunctions*>(user);
            // alive until it returns, even when it cancels its own program
            const std::shared_ptr<void> alive = *functions->self;
            guard([&] { functions->line(line); });
        }

        inline void doneCallback(void* user, const char* output, int code) {
            RunFunctions* functions = static_cast<RunFunctions*>(user);
            // out of the list, and alive until its function returns
            const std::shared_ptr<void> alive = *functions->self;
            state().runs.erase(functions->id);
            state().functions.erase(functions->self);
            guard([&] { functions->done(output, code); });
        }

        // What a context menu item or an inspector acts on
        struct ContextData {
            uint32_t sceneId = 0;
            std::vector<uint32_t> entities;
            // relative to the project folder, with "/"
            std::vector<std::string> files;
        };

        inline void contextCallback(void* user, const DoriaxEditorContext* context) {
            guard([&] {
                ContextData data;
                data.sceneId = context->sceneId;
                data.entities.assign(context->entities, context->entities + context->entityCount);
                for (int i = 0; i < context->fileCount; i++) data.files.emplace_back(context->files[i]);
                (*static_cast<std::function<void(const ContextData&)>*>(user))(data);
            });
        }

        inline void check(const char* error) {
            if (error) throw std::runtime_error(error);
        }

        inline int start(const DoriaxEditorApi* api, void (*main)()) {
            // an editor older than these headers lacks functions
            if (!api || api->version < DORIAX_EDITOR_API_VERSION || api->size < sizeof(DoriaxEditorApi)) return 2;
            state().api = api;
            // what it added before an exception stays, as in Lua
            try {
                main();
            } catch (const std::exception& e) {
                api->fail(api->host, e.what());
            } catch (...) {
                api->fail(api->host, "unknown exception");
            }
            return 0;
        }

        inline void stop() {
            // out of reach first: a destructor may call cancel()
            state().runs.clear();
            std::list<std::shared_ptr<void>> functions = std::move(state().functions);
            state().functions.clear();
            guard([&] { functions.clear(); });
            state().api = nullptr;
        }

    }

    namespace Editor {

        inline void log(const std::string& text) {
            detail::api()->log(detail::api()->host, DORIAX_EDITOR_LOG_INFO, text.c_str());
        }

        inline void warn(const std::string& text) {
            detail::api()->log(detail::api()->host, DORIAX_EDITOR_LOG_WARNING, text.c_str());
        }

        inline void error(const std::string& text) {
            detail::api()->log(detail::api()->host, DORIAX_EDITOR_LOG_ERROR, text.c_str());
        }

        inline std::string pluginName() { return detail::api()->pluginName(detail::api()->host); }
        // The plugin's folder
        inline std::string pluginPath() { return detail::api()->pluginPath(detail::api()->host); }
        inline std::string projectPath() { return detail::api()->projectPath(detail::api()->host); }
        // In a command line export, which has no windows
        inline bool isHeadless() { return detail::api()->isHeadless(detail::api()->host) != 0; }

        // An item of the Plugins menu; "/" in the path makes submenus.
        // A shortcut, as "Ctrl+Shift+B", runs it too
        inline void addMenuItem(const std::string& path, std::function<void()> run, const std::string& shortcut = "") {
            detail::check(detail::api()->addMenuItemShortcut(detail::api()->host, path.c_str(), shortcut.c_str(), detail::callback, detail::keep(std::move(run))));
        }

        // A line after the items the menu of path has so far, as "My Tools";
        // "" is the Plugins menu
        inline void addMenuSeparator(const std::string& path = "") {
            detail::check(detail::api()->addMenuSeparator(detail::api()->host, path.c_str()));
        }

        // A dockable window; draw runs every frame it shows, with UI functions
        inline void addWindow(const std::string& title, std::function<void()> draw, bool open = false) {
            detail::check(detail::api()->addWindow(detail::api()->host, title.c_str(), detail::callback, detail::keep(std::move(draw)), open ? 1 : 0));
        }

        inline bool openWindow(const std::string& title) {
            return detail::api()->setWindowOpen(detail::api()->host, title.c_str(), 1) != 0;
        }

        inline bool closeWindow(const std::string& title) {
            return detail::api()->setWindowOpen(detail::api()->host, title.c_str(), 0) != 0;
        }

        using Context = detail::ContextData;

        // An item of a context menu: "entity" for the entities of the
        // Structure window, "file" for the files of the Resources window
        inline void addContextItem(const std::string& menu, const std::string& path, std::function<void(const Context&)> run) {
            detail::check(detail::api()->addContextItem(detail::api()->host, menu.c_str(), path.c_str(), detail::contextCallback, detail::keep(std::move(run))));
        }

        // A section of the Properties window, drawn with UI functions when
        // every selected entity has the components
        inline void addInspector(const std::string& title, std::function<void(const Context&)> draw, const std::vector<std::string>& components = {}) {
            std::vector<const char*> list;
            for (const std::string& component : components) list.push_back(component.c_str());
            detail::check(detail::api()->addInspector(detail::api()->host, title.c_str(), list.empty() ? nullptr : list.data(),
                static_cast<int>(list.size()), detail::contextCallback, detail::keep(std::move(draw))));
        }

        // Calls the function each time the event happens, with its arguments
        inline void on(const std::string& event, std::function<void(const std::vector<std::string>&)> run) {
            std::function<std::string(const std::vector<std::string>&)> function = [run](const std::vector<std::string>& args) {
                run(args);
                return std::string();
            };
            detail::check(detail::api()->on(detail::api()->host, event.c_str(), detail::eventCallback, detail::keep(std::move(function))));
        }

        // Runs before an export, and can stop it: check returns why, or
        // an empty text to let it go on. kind is "source", "desktop" or "web"
        inline void onBeforeExport(std::function<std::string(const std::string& folder, const std::string& kind)> check) {
            std::function<std::string(const std::vector<std::string>&)> function = [check](const std::vector<std::string>& args) {
                return check(args.size() > 0 ? args[0] : "", args.size() > 1 ? args[1] : "");
            };
            detail::check(detail::api()->on(detail::api()->host, "beforeExport", detail::eventCallback, detail::keep(std::move(function))));
        }

        // Runs before Play and Debug, once the code editors save, and can
        // stop them: check returns why. mode is "play" or "debug". Play
        // waits for the programs run() starts in it
        inline void onBeforePlay(std::function<std::string(const std::string& scene, const std::string& mode)> check) {
            std::function<std::string(const std::vector<std::string>&)> function = [check](const std::vector<std::string>& args) {
                return check(args.size() > 0 ? args[0] : "", args.size() > 1 ? args[1] : "");
            };
            detail::check(detail::api()->on(detail::api()->host, "beforePlay", detail::eventCallback, detail::keep(std::move(function))));
        }

        // Stops the scene that plays, or keeps Play from starting while it
        // waits for programs; reason goes to the Output. False when none plays
        inline bool stopPlay(const std::string& reason) {
            return detail::api()->stopPlay(detail::api()->host, reason.c_str()) != 0;
        }

        // A button of the scene views' toolbar; run gets the scene and its selection
        inline void addToolbarButton(const std::string& label, std::function<void(const Context&)> run, const std::string& tooltip = "") {
            detail::check(detail::api()->addToolbarButton(detail::api()->host, label.c_str(), tooltip.c_str(), detail::contextCallback, detail::keep(std::move(run))));
        }

        // A value the plugin keeps between sessions: in the project, for
        // everyone, or only for this user. The fallback when it has none
        inline Value getSetting(const std::string& name, const Value& fallback = Value(), bool user = false) {
            const char* json = detail::api()->getSetting(detail::api()->host, name.c_str(), user ? 1 : 0);
            Value value;
            return (json && Value::parse(json, value)) ? value : fallback;
        }

        // Nothing, Value(), removes it
        inline void setSetting(const std::string& name, const Value& value, bool user = false) {
            detail::check(detail::api()->setSetting(detail::api()->host, name.c_str(), value.isNull() ? nullptr : value.dump().c_str(), user ? 1 : 0));
        }

        // What an editor action answered
        struct Result {
            bool ok = false;
            // the editor is saving, building or starting Play: call again later
            bool busy = false;
            Value data;
            std::string message;

            explicit operator bool() const { return ok; }
        };

        // Runs one of the editor's actions, through its undo history
        inline Result call(const std::string& action, const Value& arguments = Value::object()) {
            const char* data = nullptr;
            const char* message = nullptr;
            const int status = detail::api()->call(detail::api()->host, action.c_str(), arguments.dump().c_str(), &data, &message);
            Result result;
            result.ok = status == DORIAX_EDITOR_CALL_OK;
            result.busy = status == DORIAX_EDITOR_CALL_BUSY;
            if (message) result.message = message;
            if (result.ok && data) Value::parse(data, result.data);
            return result;
        }

        // Every action, with its name, description and parameters
        inline Value tools() {
            Value list;
            Value::parse(detail::api()->tools(detail::api()->host), list);
            return list;
        }

        struct RunOptions {
            // relative to the project's folder, or absolute
            std::string folder;
            // called with each line as the program writes it
            std::function<void(const std::string&)> onLine;
        };

        namespace detail_run {
            inline int start(const char* command, const std::vector<std::string>& program,
                             std::function<void(const std::string&, int)> done, RunOptions options) {
                auto functions = std::make_shared<detail::RunFunctions>();
                functions->done = std::move(done);
                functions->line = std::move(options.onLine);
                auto& kept = detail::state().functions;
                kept.push_back(functions);
                functions->self = std::prev(kept.end());
                std::vector<const char*> list;
                for (const std::string& arg : program) list.push_back(arg.c_str());
                const int id = detail::api()->run(detail::api()->host, command, list.empty() ? nullptr : list.data(), static_cast<int>(list.size()),
                    options.folder.empty() ? nullptr : options.folder.c_str(),
                    detail::doneCallback, functions->line ? detail::lineCallback : nullptr, functions.get());
                if (id == 0) {
                    kept.erase(functions->self);
                    throw std::runtime_error("Editor::run: no folder \"" + options.folder + "\"");
                }
                functions->id = id;
                detail::state().runs[id] = functions->self;
                return id;
            }
        }

        // Runs a command of the system's shell without stopping the editor;
        // done gets what it wrote and its exit code. Returns its id
        inline int run(const std::string& command, std::function<void(const std::string&, int)> done, RunOptions options = {}) {
            return detail_run::start(command.c_str(), {}, std::move(done), std::move(options));
        }

        // The same for a program and its arguments, which no shell reads
        inline int run(const std::vector<std::string>& program, std::function<void(const std::string&, int)> done, RunOptions options = {}) {
            if (program.empty()) throw std::invalid_argument("Editor::run: the list needs a program");
            return detail_run::start("", program, std::move(done), std::move(options));
        }

        // A braced list, which a string's overload would take too
        inline int run(std::initializer_list<std::string> program, std::function<void(const std::string&, int)> done, RunOptions options = {}) {
            return run(std::vector<std::string>(program), std::move(done), std::move(options));
        }

        struct RunResult {
            std::string output;
            int code = -1;
        };

        namespace detail_run {
            inline RunResult wait(const char* command, const std::vector<std::string>& program, const std::string& folder) {
                std::vector<const char*> list;
                for (const std::string& arg : program) list.push_back(arg.c_str());
                RunResult result;
                const char* output = detail::api()->runSync(detail::api()->host, command, list.empty() ? nullptr : list.data(), static_cast<int>(list.size()),
                    folder.empty() ? nullptr : folder.c_str(), &result.code);
                if (!output) throw std::runtime_error("Editor::runSync: no folder \"" + folder + "\"");
                result.output = output;
                return result;
            }
        }

        // run() that waits for the program, and stops the editor meanwhile:
        // for an import or onBeforeExport, which need its files
        inline RunResult runSync(const std::string& command, const std::string& folder = "") {
            return detail_run::wait(command.c_str(), {}, folder);
        }

        inline RunResult runSync(const std::vector<std::string>& program, const std::string& folder = "") {
            if (program.empty()) throw std::invalid_argument("Editor::runSync: the list needs a program");
            return detail_run::wait("", program, folder);
        }

        inline RunResult runSync(std::initializer_list<std::string> program, const std::string& folder = "") {
            return runSync(std::vector<std::string>(program), folder);
        }

        // Stops a program; false when it had ended. Its function is not called
        inline bool cancel(int id) {
            const bool running = detail::api()->cancel(detail::api()->host, id) != 0;
            // the editor calls its functions no more
            auto& runs = detail::state().runs;
            const auto found = runs.find(id);
            if (found != runs.end()) {
                detail::state().functions.erase(found->second);
                runs.erase(found);
            }
            return running;
        }

    }

    // Widgets, inside a window's draw function. The ones that edit a
    // value return true when it changed in this frame
    namespace UI {

        inline void text(const std::string& text) { detail::api()->uiText(detail::api()->host, text.c_str()); }
        inline void textWrapped(const std::string& text) { detail::api()->uiTextWrapped(detail::api()->host, text.c_str()); }
        inline void textDisabled(const std::string& text) { detail::api()->uiTextDisabled(detail::api()->host, text.c_str()); }
        inline void separator() { detail::api()->uiSeparator(detail::api()->host); }
        inline void sameLine() { detail::api()->uiSameLine(detail::api()->host); }
        inline void spacing() { detail::api()->uiSpacing(detail::api()->host); }

        inline bool button(const std::string& label) { return detail::api()->uiButton(detail::api()->host, label.c_str()) != 0; }

        inline bool collapsingHeader(const std::string& label, bool open = false) {
            return detail::api()->uiCollapsingHeader(detail::api()->host, label.c_str(), open ? 1 : 0) != 0;
        }

        inline bool checkbox(const std::string& label, bool& value) {
            int number = value ? 1 : 0;
            const bool changed = detail::api()->uiCheckbox(detail::api()->host, label.c_str(), &number) != 0;
            value = number != 0;
            return changed;
        }

        inline bool inputText(const std::string& label, std::string& text) {
            // room for the text and what is typed in a frame
            std::vector<char> buffer(std::max<size_t>(text.size() + 1024, 4096));
            std::memcpy(buffer.data(), text.data(), text.size());
            buffer[text.size()] = '\0';
            const bool changed = detail::api()->uiInputText(detail::api()->host, label.c_str(), buffer.data(), static_cast<int>(buffer.size())) != 0;
            // untouched, it stays whole
            if (changed) text = buffer.data();
            return changed;
        }

        inline bool inputFloat(const std::string& label, float& value) {
            return detail::api()->uiInputFloat(detail::api()->host, label.c_str(), &value) != 0;
        }

        inline bool inputInt(const std::string& label, int& value) {
            return detail::api()->uiInputInt(detail::api()->host, label.c_str(), &value) != 0;
        }

        inline bool sliderFloat(const std::string& label, float& value, float minValue, float maxValue) {
            return detail::api()->uiSliderFloat(detail::api()->host, label.c_str(), &value, minValue, maxValue) != 0;
        }

        // A text field with a button that picks a file, or a folder
        inline bool inputPath(const std::string& label, std::string& path, bool folder = false) {
            std::vector<char> buffer(std::max<size_t>(path.size() + 1024, 4096));
            std::memcpy(buffer.data(), path.data(), path.size());
            buffer[path.size()] = '\0';
            const bool changed = detail::api()->uiInputPath(detail::api()->host, label.c_str(), buffer.data(), static_cast<int>(buffer.size()), folder ? 1 : 0) != 0;
            if (changed) path = buffer.data();
            return changed;
        }

        // index is the place in the list, from 0
        inline bool combo(const std::string& label, int& index, const std::vector<std::string>& items) {
            std::vector<const char*> list;
            for (const std::string& item : items) list.push_back(item.c_str());
            return detail::api()->uiCombo(detail::api()->host, label.c_str(), &index, list.data(), static_cast<int>(list.size())) != 0;
        }

    }

    // Lines, texts and handles over the scene views, inside a gizmo's
    // function. Positions are in the scene's own space
    namespace Gizmo {

        using Vec3 = DoriaxEditorVec3;
        // From 0 to 1; a is 1 when left out
        struct Color {
            float r = 1;
            float g = 1;
            float b = 1;
            float a = 1;
        };

        // The scene view a gizmo draws in
        struct View {
            uint32_t sceneId = 0;
            std::string path; // of the scene's file; empty if never saved
            std::string type; // "3d", "2d" or "ui"
            std::vector<uint32_t> selected; // entities
        };

        enum class Plane {
            View = DORIAX_EDITOR_PLANE_VIEW,
            XY = DORIAX_EDITOR_PLANE_XY,
            XZ = DORIAX_EDITOR_PLANE_XZ,
            YZ = DORIAX_EDITOR_PLANE_YZ
        };

        struct PointOptions {
            // the default one when left out
            std::optional<Color> color;
            // radius in pixels
            float size = 5.0f;
            Plane plane = Plane::View;
        };

        struct Drag {
            bool changed = false;  // moved in this frame
            bool released = false; // the drag ended in this frame
        };

        namespace detail_color {
            inline const DoriaxEditorColor* get(const std::optional<Color>& color, DoriaxEditorColor& out) {
                if (!color) return nullptr;
                out = {color->r, color->g, color->b, color->a};
                return &out;
            }
        }

        inline void line(Vec3 from, Vec3 to, std::optional<Color> color = std::nullopt, float width = 1.5f) {
            DoriaxEditorColor value;
            detail::api()->gizmoLine(detail::api()->host, from, to, detail_color::get(color, value), width);
        }

        inline void text(Vec3 position, const std::string& text, std::optional<Color> color = std::nullopt) {
            DoriaxEditorColor value;
            detail::api()->gizmoText(detail::api()->host, position, text.c_str(), detail_color::get(color, value));
        }

        // A handle the user drags, which moves position. What the plugin
        // changes in the scene during a drag is one step of its undo history
        inline Drag point(const std::string& id, Vec3& position, const PointOptions& options = {}) {
            DoriaxEditorColor color;
            const int bits = detail::api()->gizmoPoint(detail::api()->host, id.c_str(), &position, detail_color::get(options.color, color),
                options.size, static_cast<int>(options.plane));
            Drag drag;
            drag.changed = (bits & DORIAX_EDITOR_POINT_CHANGED) != 0;
            drag.released = (bits & DORIAX_EDITOR_POINT_RELEASED) != 0;
            return drag;
        }

    }

    namespace detail {

        inline void gizmoCallback(void* user, const DoriaxEditorGizmoView* view) {
            guard([&] {
                Gizmo::View info;
                info.sceneId = view->sceneId;
                info.path = view->path;
                info.type = view->type;
                info.selected.assign(view->selected, view->selected + view->selectedCount);
                (*static_cast<std::function<void(const Gizmo::View&)>*>(user))(info);
            });
        }

    }

    namespace Editor {

        // draw runs every frame for each scene view being edited
        inline void addGizmo(std::function<void(const Gizmo::View&)> draw) {
            detail::api()->addGizmo(detail::api()->host, detail::gizmoCallback, detail::keep(std::move(draw)));
        }

        // Where a file was dropped into a scene view
        struct Drop {
            uint32_t sceneId = 0;
            std::string sceneType; // "3d", "2d" or "ui"
            Gizmo::Vec3 position{0, 0, 0};
            uint32_t entity = 0; // under the mouse, 0 for none
            std::string asset; // the file as scenes name it, in the assets
        };

        // A kind of file the editor does not know. Every function gets the
        // file, relative to the project folder, and can be left out
        struct AssetType {
            std::string name;
            std::vector<std::string> extensions; // as ".txt"
            std::string icon; // an image, relative to the plugin folder
            std::string version; // imports are made again when it changes
            // exports take the file too, not only what its import made
            bool shipSource = false;
            // a double click in the Resources window
            std::function<void(const std::string& path)> open;
            // writes files named output and an extension more, as
            // output + ".png", which scenes name asset + ".png". Throws to fail
            std::function<void(const std::string& path, const std::string& output, const std::string& asset)> importFile;
            // dropped into a scene view
            std::function<void(const std::string& path, const Drop& drop)> drop;
        };

    }

    namespace detail {

        struct AssetFunctions {
            std::function<void(const std::string&)> open;
            std::function<void(const std::string&, const std::string&, const std::string&)> importFile;
            std::function<void(const std::string&, const Editor::Drop&)> drop;
        };

        inline void assetOpenCallback(void* user, const char* path) {
            guard([&] { static_cast<AssetFunctions*>(user)->open(path); });
        }

        // an exception is the reason the import failed, which the editor shows
        inline const char* assetImportCallback(void* user, const char* path, const char* output, const char* asset) {
            static std::string reason;
            reason.clear();
            try {
                static_cast<AssetFunctions*>(user)->importFile(path, output, asset);
            } catch (const std::exception& e) {
                reason = e.what();
                if (reason.empty()) reason = "exception";
            } catch (...) {
                reason = "unknown exception";
            }
            return reason.empty() ? nullptr : reason.c_str();
        }

        inline void assetDropCallback(void* user, const char* path, const DoriaxEditorDrop* drop) {
            guard([&] {
                Editor::Drop info;
                info.sceneId = drop->sceneId;
                info.sceneType = drop->sceneType;
                info.position = drop->position;
                info.entity = drop->entity;
                info.asset = drop->asset;
                static_cast<AssetFunctions*>(user)->drop(path, info);
            });
        }

    }

    namespace Editor {

        inline void addAssetType(const AssetType& type) {
            auto functions = std::make_shared<detail::AssetFunctions>();
            functions->open = type.open;
            functions->importFile = type.importFile;
            functions->drop = type.drop;
            std::vector<const char*> extensions;
            for (const std::string& extension : type.extensions) extensions.push_back(extension.c_str());
            DoriaxEditorAssetType info = {};
            info.name = type.name.c_str();
            info.extensions = extensions.empty() ? nullptr : extensions.data();
            info.extensionCount = static_cast<int>(extensions.size());
            info.icon = type.icon.empty() ? nullptr : type.icon.c_str();
            info.version = type.version.c_str();
            info.open = type.open ? detail::assetOpenCallback : nullptr;
            info.importFile = type.importFile ? detail::assetImportCallback : nullptr;
            info.drop = type.drop ? detail::assetDropCallback : nullptr;
            info.user = functions.get();
            info.shipSource = type.shipSource ? 1 : 0;
            detail::check(detail::api()->addAssetType(detail::api()->host, &info));
            detail::state().functions.push_back(functions);
        }

        // How the code editor colors files it does not know
        struct Language {
            std::string name;
            std::vector<std::string> extensions; // as ".ts"
            std::vector<std::string> keywords;
            std::vector<std::string> types;
            std::string lineComment; // as "//"
            std::string blockCommentStart; // with its end, or neither
            std::string blockCommentEnd;
            std::string quotes = "\"'"; // marks of one-line strings
            std::vector<std::string> longStrings; // marks of strings across lines, as "`"
        };

        // Files attached to entities as scripts, as ".ts". The plugin writes
        // what it makes of them to scriptOutputPath(): Lua at their paths in
        // the Lua folder, a .h and a .cpp at their paths in the project
        struct ScriptType {
            std::string name;
            std::vector<std::string> extensions; // as ".ts"
            std::string templateText; // a new script; $NAME is its name
            std::string target = "lua"; // or "cpp"
        };

        inline void addScriptType(const ScriptType& type) {
            std::vector<const char*> extensions;
            for (const std::string& extension : type.extensions) extensions.push_back(extension.c_str());
            DoriaxEditorScriptType info = {};
            info.name = type.name.c_str();
            info.extensions = extensions.data();
            info.extensionCount = static_cast<int>(extensions.size());
            info.templateText = type.templateText.c_str();
            info.target = type.target.c_str();
            detail::check(detail::api()->addScriptType(detail::api()->host, &info));
        }

        inline std::string scriptOutputPath() { return detail::api()->scriptOutputPath(detail::api()->host); }

        inline void addLanguage(const Language& language) {
            auto list = [](const std::vector<std::string>& texts) {
                std::vector<const char*> pointers;
                for (const std::string& text : texts) pointers.push_back(text.c_str());
                return pointers;
            };
            const std::vector<const char*> extensions = list(language.extensions);
            const std::vector<const char*> keywords = list(language.keywords);
            const std::vector<const char*> types = list(language.types);
            const std::vector<const char*> longStrings = list(language.longStrings);
            DoriaxEditorLanguage info = {};
            info.name = language.name.c_str();
            info.extensions = extensions.data();
            info.extensionCount = static_cast<int>(extensions.size());
            info.keywords = keywords.data();
            info.keywordCount = static_cast<int>(keywords.size());
            info.types = types.data();
            info.typeCount = static_cast<int>(types.size());
            info.lineComment = language.lineComment.c_str();
            info.blockCommentStart = language.blockCommentStart.c_str();
            info.blockCommentEnd = language.blockCommentEnd.c_str();
            info.quotes = language.quotes.c_str();
            info.longStrings = longStrings.data();
            info.longStringCount = static_cast<int>(longStrings.size());
            detail::check(detail::api()->addLanguage(detail::api()->host, &info));
        }

        // What exports leave out: names, as "*.ts", or paths in the
        // project, as "tools/data"; all or none
        inline void excludeFromExport(const std::vector<std::string>& patterns) {
            std::vector<const char*> list;
            for (const std::string& pattern : patterns) list.push_back(pattern.c_str());
            detail::check(detail::api()->excludeFromExport(detail::api()->host, list.data(), static_cast<int>(list.size())));
        }

        inline void excludeFromExport(std::initializer_list<std::string> patterns) {
            excludeFromExport(std::vector<std::string>(patterns));
        }

        inline void excludeFromExport(const std::string& pattern) {
            excludeFromExport(std::vector<std::string>{pattern});
        }

        // A Lua or C++ script the plugin makes from another file, as
        // "scripts/Box.lua" from "ts/Box.ts"; '*' stands for the same part of
        // both. An empty source removes it
        inline void setScriptSource(const std::string& script, const std::string& source = "") {
            detail::check(detail::api()->setScriptSource(detail::api()->host, script.c_str(), source.c_str()));
        }

        // The image the Resources window shows for a file of the plugin's
        // asset types, relative to the project folder or absolute; empty
        // removes it
        inline void setThumbnail(const std::string& path, const std::string& image = "") {
            detail::check(detail::api()->setThumbnail(detail::api()->host, path.c_str(), image.empty() ? nullptr : image.c_str()));
        }

    }

}

// The plugin's code: it runs when the plugin loads, and again after a build
#define DORIAX_EDITOR_PLUGIN() \
    static void doriaxEditorPluginMain(); \
    extern "C" DORIAX_EDITOR_EXPORT int doriaxEditorStart(const DoriaxEditorApi* api) { \
        return doriax_editor::detail::start(api, doriaxEditorPluginMain); \
    } \
    extern "C" DORIAX_EDITOR_EXPORT void doriaxEditorStop(void) { \
        doriax_editor::detail::stop(); \
    } \
    static void doriaxEditorPluginMain()

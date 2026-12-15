// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace doriax::editor {

    // Source maps (version 3) of Lua made from another language, as
    // TypeScriptToLua writes them beside each script. Lines start at 1
    class SourceMaps {
    public:
        // a whole path as sources are compared
        static std::string sourceKey(const std::filesystem::path& file);

        // folders Lua chunk names start at, the first one taken first
        void setRoots(const std::vector<std::filesystem::path>& roots);
        // the files are read again on the next question
        void forget();

        // source is a whole path; false for a chunk with no map
        bool toSource(const std::string& chunk, int line, std::string& source, int& sourceLine);
        // the chunks and lines of a source's lines. A line with no Lua
        // goes to the next one that has, which moved tells
        std::map<std::string, std::set<int>> toChunks(const std::string& source, const std::set<int>& lines, std::map<int, int>* moved = nullptr);
        bool isSource(const std::string& source);

    private:
        struct Map {
            std::vector<std::string> sources;
            // by Lua line from 0: the source and its line, -1 for none
            std::vector<std::pair<int, int>> lines;
            // by source: its lines and the first Lua line of each
            std::vector<std::map<int, int>> generated;
        };

        const Map* find(const std::string& chunk);
        bool load(const std::filesystem::path& file, const std::string& text, Map& map);
        void scan();

        std::vector<std::filesystem::path> roots;
        // by chunk, empty for a chunk with none
        std::map<std::string, Map> maps;
        std::set<std::string> unmapped;
        std::map<std::string, std::set<std::string>> sourceChunks;
        bool scanned = false;
    };

}

// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "shadercompiler.h"

#include <utility>
#include <fstream>
#include <string>

using namespace shadercompiler;

static bool load_string_from_file(std::string& buffer, std::string path){
    std::ifstream ifs (path);

  	if (ifs.is_open()){
        buffer.assign(std::istreambuf_iterator<char>(ifs) ,std::istreambuf_iterator<char>());
    }else{
        fprintf(stderr, "Unable to open file: %s\n", path.c_str());
        return false;
    }

    return true;
}

bool shadercompiler::load_input(std::vector<input_t>& inputs, const args_t& args){

    auto load = [&](stage_type_t type, const std::string& file){
        if (file.empty()) return true;
        std::string buffer;
        if (args.useBuffers){
            auto it = args.fileBuffers.find(file);
            if (it == args.fileBuffers.end()) return false;
            buffer = it->second;
        }else if (!load_string_from_file(buffer, file)){
            return false;
        }
        inputs.push_back({type, file, std::move(buffer)});
        return true;
    };

    if (!args.comp_file.empty())
        return args.vert_file.empty() && args.frag_file.empty() && load(STAGE_COMPUTE, args.comp_file);
    return load(STAGE_VERTEX, args.vert_file) && load(STAGE_FRAGMENT, args.frag_file);
}

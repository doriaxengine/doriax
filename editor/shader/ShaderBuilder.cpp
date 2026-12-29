// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "ShaderBuilder.h"
#include "ShaderParameterParser.h"

#include "ShaderDataSerializer.h"
#include "shaders.h"
#include "shader/graph/ShaderGraphCompiler.h"
#include "Generator.h"
#include "App.h"
#include "Engine.h"
#include "Out.h"

#include "thread/ResourceProgress.h"
#include "thread/ThreadPoolManager.h"

#include "component/TerrainComponent.h"
#include "component/WaterExclusionComponent.h"
#include "pool/ShaderPool.h"
#include "util/SHA1.h"
#include "util/Util.h"
#include "util/ProjectUtils.h"
#include "util/FileUtils.h"

#include <algorithm>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #include <d3dcompiler.h>
#endif

//#include <thread>
//#include <chrono>

using namespace doriax;

namespace {

struct CustomSourceSnapshot {
    bool valid = false;
    std::string error;
    std::unordered_map<std::string, std::string> projectBuffers;
    std::string signature;
    std::vector<int> graphLines;     // of a graph, the node each line of its code came from
};

std::mutex customSourceCacheMutex;
std::unordered_map<std::string, std::shared_ptr<const CustomSourceSnapshot>> customSourceCache;
using FileTimes = std::map<std::filesystem::path, std::filesystem::file_time_type>;
// files resolutions read or missed, with the time first seen, by cache key
std::unordered_map<std::string, FileTimes> sourceFiles;
// graphs edited in the editor, by path, until saved
std::unordered_map<std::string, std::string> graphSources;
// the graphs open in the editor, whose pin numbers are values it sets
std::unordered_set<std::string> liveGraphs;
// the graphs each function graph is inlined into
std::unordered_map<std::string, std::unordered_set<std::string>> graphDependents;
// what the compiler says of the code of each graph, until it is invalidated
std::unordered_map<std::string, std::vector<editor::GraphMessage>> graphErrors;
std::atomic<uint32_t> customShaderGeneration{0};

// Subgraph pins, read again after invalidation
struct FunctionPinsEntry {
    uint32_t generation = 0;
    bool valid = false;
    std::vector<editor::NodePin> inputs;
    std::vector<editor::NodePin> outputs;
};
std::mutex functionPinsMutex;
std::unordered_map<std::string, FunctionPinsEntry> functionPinsCache;

bool readTextFile(const std::filesystem::path& path, std::string& content) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open())
        return false;
    std::ostringstream stream;
    stream << file.rdbuf();
    content = stream.str();
    return true;
}

// Length prefixes keep the concatenation unambiguous, so two different graphs
// cannot hash to the same signature.
void appendSignaturePart(std::string& input, const std::string& label, const std::string& content) {
    input += std::to_string(label.size()) + ':' + label;
    input += ':' + std::to_string(content.size()) + ':' + content + '\n';
}

// the code a graph compiles to, where a person can read it
void writeGeneratedShader(editor::Project* project, const std::string& shader, const std::string& code) {
    const std::filesystem::path path = editor::Generator::getGeneratedPath(project->getProjectInternalPath()) / "shaders" / (shader + ".glsl");
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    editor::FileUtils::writeIfChanged(path, code);
}

std::string customSourceCacheKey(editor::Project* project, const std::string& shader) {
    return project->getProjectPath().lexically_normal().generic_string() + '\n' + shader;
}

// a shader file and its includes, keyed by '/' and project path
std::shared_ptr<const CustomSourceSnapshot> resolveCustomSources(editor::Project* project, const std::string& shader,
                                                                 editor::ShaderSourceUse use = editor::ShaderSourceUse::EDITOR) {
    if (!project || shader.empty()) {
        auto invalid = std::make_shared<CustomSourceSnapshot>();
        invalid->error = "Shader project or path is unavailable.";
        return invalid;
    }

    std::string cacheKey = customSourceCacheKey(project, shader);
    // edits copied under the lock, files read without it
    std::unordered_map<std::string, std::string> edits;
    const uint32_t generation = customShaderGeneration;
    // cached sources are the editor's, exports and runs may skip them
    bool saved = false;
    bool direct = false;
    bool live = false;
    {
        std::lock_guard<std::mutex> lock(customSourceCacheMutex);
        saved = use == editor::ShaderSourceUse::SAVED && (!graphSources.empty() || !liveGraphs.empty());
        direct = saved || (use == editor::ShaderSourceUse::RUN && liveGraphs.count(shader) > 0);
        if (!direct) {
            if (auto it = customSourceCache.find(cacheKey); it != customSourceCache.end())
                return it->second;
        }
        if (!saved)
            edits = graphSources;
        live = use == editor::ShaderSourceUse::EDITOR && liveGraphs.count(shader) > 0;
    }
    auto edited = edits.find(shader);

    auto snapshot = std::make_shared<CustomSourceSnapshot>();
    std::filesystem::path projectRoot = project->getProjectPath();
    std::string signatureInput;
    // timed before the read, kept until invalidated; exports leave it alone
    auto track = [&](const std::filesystem::path& path) {
        if (saved)
            return;
        std::error_code ec;
        const std::filesystem::file_time_type time = std::filesystem::last_write_time(path, ec);
        std::lock_guard<std::mutex> lock(customSourceCacheMutex);
        sourceFiles[cacheKey].emplace(path, time);
    };

    // a project file, else an engine one; failures not cached
    std::string source;
    std::error_code ec;
    if (editor::ProjectUtils::isEngineShader(shader) && !std::filesystem::exists(projectRoot / shader, ec)) {
        // a project file made there would take its place
        track(projectRoot / shader);
        source = editor::shaderMap.at(shader);
        appendSignaturePart(signatureInput, "engine:" + shader, source);
    } else {
        if (!editor::Util::isSafeRelativePath(shader)) {
            snapshot->error = "Unsafe shader path: " + shader;
            return snapshot;
        }
        if (edited != edits.end()) {
            source = edited->second;
        } else {
            track(projectRoot / shader);
            if (!readTextFile(projectRoot / shader, source)) {
                snapshot->error = "Could not open shader file: " + shader;
                return snapshot;
            }
        }
        // a graph stands for the shader file it compiles to
        if (editor::Util::isShaderGraphFile(shader)) {
            editor::GraphDocument graph;
            std::string error;
            if (!graph.read(source, error)) {
                snapshot->error = shader + ": " + error;
                return snapshot;
            }
            // called functions, as edited unless exporting
            auto readFunction = [&](const std::string& path, std::string& text) {
                if (auto function = edits.find(path); function != edits.end()) {
                    text = function->second;
                    return true;
                }
                if (!editor::Util::isSafeRelativePath(path))
                    return false;
                track(projectRoot / path);
                return readTextFile(projectRoot / path, text);
            };
            const editor::ShaderGraphResult compiled = editor::ShaderGraphCompiler::compile(graph, shader, readFunction,
                live ? editor::ShaderGraphCompiler::getLiveCollection(shader) : std::string());
            {
                std::lock_guard<std::mutex> lock(customSourceCacheMutex);
                for (const std::string& function : compiled.functions)
                    graphDependents[function].insert(shader);
            }
            if (!compiled.success) {
                snapshot->error = shader + ": " + compiled.describeErrors();
                return snapshot;
            }
            source = compiled.code;
            snapshot->graphLines = compiled.lineNodes;
            // the generated file holds the numbers, as an export builds it
            if (!saved)
                writeGeneratedShader(project, shader, compiled.liveValues.empty() ? source : editor::ShaderGraphCompiler::compile(graph, shader, readFunction).code);
        }
        appendSignaturePart(signatureInput, "entry:" + shader, source);
    }
    // the values of Engine.pass, there for any #ifdef
    const std::string passes = "#define PASS_COLOR 0\n#define PASS_DEPTH 1\n#define PASS_SHADOW 2\n#define PASS_GBUFFER 3\n#define PASS_SKY_CAPTURE 4\n";
    // texture names are defines, kept to the file
    snapshot->projectBuffers["shader_hooks_vs.glsl"] = passes + "#define SHADER_STAGE_VERTEX\n#include \"shader_textures_vs.glsl\"\n#include \"/" +
        shader + "\"\n#include \"shader_textures_end_vs.glsl\"\n";
    snapshot->projectBuffers["shader_hooks_fs.glsl"] = passes + "#define SHADER_STAGE_FRAGMENT\n#include \"shader_textures_fs.glsl\"\n#include \"/" +
        shader + "\"\n#include \"shader_textures_end_fs.glsl\"\n";

    // watched even when absent, as a file made there would come first
    auto readCandidate = [&](const std::filesystem::path& path, std::string& content) {
        track(path);
        std::error_code ec;
        return std::filesystem::is_regular_file(path, ec) && readTextFile(path, content);
    };

    // includes: the file's folder, the project root, then the engine
    std::unordered_set<std::string> visited;
    std::unordered_map<std::string, std::string> paths;
    std::function<std::string(const std::string&, const std::filesystem::path&)> visitSource =
            [&](const std::string& source, const std::filesystem::path& folder) {
        std::string renamed;
        size_t copied = 0;
        for (const editor::Util::ShaderInclude& include : editor::Util::getShaderIncludes(source)) {
            const std::string& key = include.key;
            const std::string visitKey = folder.generic_string() + ":" + key;
            if (visited.insert(visitKey).second) {
                if (!editor::Util::isSafeRelativePath(key)) {
                    appendSignaturePart(signatureInput, "unsafe:" + key, "");
                    continue;
                }

                std::string content;
                std::string origin;
                std::string path;
                if (!folder.empty() && readCandidate(projectRoot / folder / key, content)) {
                    origin = "local:" + key;
                    path = "/" + (folder / key).lexically_normal().generic_string();
                } else if (readCandidate(projectRoot / key, content)) {
                    origin = "project:" + key;
                    path = "/" + std::filesystem::path(key).lexically_normal().generic_string();
                } else if (auto engineIt = editor::shaderMap.find(key); engineIt != editor::shaderMap.end()) {
                    origin = "engine:" + key;
                    content = engineIt->second;
                } else {
                    appendSignaturePart(signatureInput, "missing:" + key, "");
                    continue;
                }

                appendSignaturePart(signatureInput, origin, content);
                if (!path.empty())
                    paths[visitKey] = path;
                content = visitSource(content, folder);
                if (!path.empty())
                    snapshot->projectBuffers.emplace(path, std::move(content));
            }

            auto pathIt = paths.find(visitKey);
            if (pathIt != paths.end() && pathIt->second != key) {
                renamed.append(source, copied, include.position - copied);
                renamed += pathIt->second;
                copied = include.position + key.size();
            }
        }

        if (copied == 0)
            return source;
        renamed.append(source, copied, std::string::npos);
        return renamed;
    };

    snapshot->projectBuffers["/" + shader] = visitSource(source, std::filesystem::path(shader).parent_path());
    snapshot->signature = editor::SHA1::hash(signatureInput);
    snapshot->valid = true;
    // not kept when the shaders were invalidated meanwhile
    std::lock_guard<std::mutex> lock(customSourceCacheMutex);
    if (!direct && generation == customShaderGeneration)
        customSourceCache[cacheKey] = snapshot;
    return snapshot;
}

// a compiler error on a graph's code names the node the line came from;
// kept for its window, unless the graph changed since the build began
std::string nameGraphNodes(editor::Project* project, uint16_t customId, const std::string& log, uint32_t generation) {
    const std::string shader = ShaderPool::getCustomShaderName(customId);
    if (customId == 0 || !editor::Util::isShaderGraphFile(shader))
        return log;
    const std::shared_ptr<const CustomSourceSnapshot> sources = resolveCustomSources(project, shader);
    const std::string marker = "/" + shader + ":";
    std::istringstream lines(log);
    std::string named;
    std::vector<editor::GraphMessage> errors;
    for (std::string line; std::getline(lines, line);) {
        const size_t at = line.find(marker);
        if (at != std::string::npos) {
            const int number = std::atoi(line.c_str() + at + marker.size());
            const int node = number > 0 && number <= (int)sources->graphLines.size() ? sources->graphLines[number - 1] : 0;
            const size_t text = line.find(": ", at + marker.size());
            errors.push_back({node, text != std::string::npos ? line.substr(text + 2) : line});
            if (node != 0)
                line += " (node " + std::to_string(node) + ")";
        }
        named += line + "\n";
    }
    std::lock_guard<std::mutex> lock(customSourceCacheMutex);
    if (generation == customShaderGeneration)
        graphErrors[shader] = std::move(errors);
    return named;
}

std::filesystem::path sourceSignaturePath(const std::filesystem::path& shaderCachePath) {
    return std::filesystem::path(shaderCachePath.string() + ".sources.sha1");
}

const std::string& builtinShaderSignature() {
    static const std::string signature = []{
        std::vector<std::string> keys;
        keys.reserve(editor::shaderMap.size());
        for (const auto& entry : editor::shaderMap){
            keys.push_back(entry.first);
        }
        std::sort(keys.begin(), keys.end());
        std::string input;
        for (const std::string& key : keys){
            input += key;
            input.push_back('\0');
            input += editor::shaderMap.at(key);
            input.push_back('\0');
        }
        return editor::SHA1::hash(input);
    }();
    return signature;
}

bool readSourceSignature(const std::filesystem::path& path, std::string& signature) {
    if (!readTextFile(path, signature))
        return false;
    while (!signature.empty() && (signature.back() == '\n' || signature.back() == '\r'))
        signature.pop_back();
    return !signature.empty();
}

void clearCustomSourceCache() {
    std::lock_guard<std::mutex> lock(customSourceCacheMutex);
    customSourceCache.clear();
    graphDependents.clear();
    graphErrors.clear();
    sourceFiles.clear();
}

// false when it was not there
bool removeDefine(shadercompiler::args_t& args, const char* name) {
    const size_t count = args.defines.size();
    args.defines.erase(std::remove_if(args.defines.begin(), args.defines.end(), [&](const shadercompiler::define_t& define) {
        return define.def == name;
    }), args.defines.end());
    return args.defines.size() < count;
}

// what the hooks of a stage use of the engine
struct HookUsage {
    std::set<std::string> context;   // fields of VertexContext or FragmentContext
    std::set<std::string> surface;   // fields of Surface, read or set
    std::set<std::string> engine;    // fields of Engine
    std::set<std::string> functions; // sceneColor, sceneDepth, sceneNormal, sceneOcclusion, skyCapture
};

const std::string* findBuffer(const shadercompiler::args_t& args, const std::string& key) {
    auto it = args.fileBuffers.find(key);
    return it != args.fileBuffers.end() ? &it->second : nullptr;
}

// the annotations and hooks of a shader file; throws when it is not one of the type
void readShaderFile(const shadercompiler::args_t& args, const std::string& shaderAsset, ShaderType passType,
                    editor::ShaderEffectAnnotations& vertexHooks, editor::ShaderEffectAnnotations& fragmentHooks) {
    const std::string shaderType = editor::ShaderParameterParser::getShaderFileType(passType);
    const bool meshPass = shaderType == "mesh";
    // UI, points and lines move vertices and color pixels
    const bool primitive = passType == ShaderType::UI || passType == ShaderType::POINTS || passType == ShaderType::LINES;
    auto file = [&](const std::string& key) { return findBuffer(args, key); };

    editor::ShaderParameterParser::parseTree("/" + shaderAsset, file, ShaderStageType::VERTEX, vertexHooks);
    editor::ShaderParameterParser::parseTree("/" + shaderAsset, file, ShaderStageType::FRAGMENT, fragmentHooks);
    const std::string& type = vertexHooks.shaderType.empty() ? fragmentHooks.shaderType : vertexHooks.shaderType;
    if (type.empty())
        throw std::runtime_error(shaderAsset + " has no \"#pragma shader " + shaderType + "\" line");
    if (type != shaderType)
        throw std::runtime_error(shaderAsset + " is a " + type + " shader, not a " + shaderType + " one");

    // the hooks each type runs
    const struct { const char* name; bool defined; bool runs; } hooks[] = {
        {"getVertexOffset", vertexHooks.vertexOffset, meshPass || primitive},
        {"getVaryings", vertexHooks.varyingsHook, meshPass},
        {"getClipPosition", vertexHooks.clipPosition, meshPass},
        {"getCoverage", fragmentHooks.coverage, meshPass},
        {"getSurface", fragmentHooks.surface, meshPass},
        {"getColor", fragmentHooks.color, true},
        {"getDepthOffset", fragmentHooks.depthOffset, meshPass},
        {"getUnderwaterColor", fragmentHooks.underwaterColor, shaderType == "water"},
        {"getLight", fragmentHooks.light, meshPass}
    };
    bool anyHook = false;
    for (const auto& hook : hooks) {
        if (hook.defined && !hook.runs)
            throw std::runtime_error(shaderAsset + " defines " + hook.name + "(), which " + shaderType + " shaders do not have");
        anyHook = anyHook || hook.defined;
    }
    if (!anyHook && vertexHooks.errors.empty() && fragmentHooks.errors.empty())
        throw std::runtime_error(shaderAsset + " defines no hook function");
}

std::string getFunctionName(const std::string& function) {
    return function.substr(0, function.find('('));
}

// true when the build can be tried again without what its first error names
bool fixHookUsage(const std::string& log, const std::map<std::string, shadercompiler::function_t>& functions, bool meshPass,
                  editor::ShaderEffectAnnotations& hooks, HookUsage& usage) {
    // "ERROR: /shaders/wave.glsl:3: 'name' : message", without the slash in the engine's files
    const size_t start = log.find("ERROR: ");
    if (start == std::string::npos)
        return false;
    const std::string error = log.substr(start + 7, log.find('\n', start) - start - 7);
    auto names = [&](const std::string& name) { return error.find(" '" + name + "' : ") != std::string::npos; };

    // a name of the engine the file has for its own, but its functions are not defined again
    if (error[0] == '/' && error.find("already has a body") == std::string::npos) {
        const size_t count = usage.functions.size() + usage.engine.size();
        if (names("Engine"))
            usage.engine.clear();
        for (const char* function : {"sceneColor", "sceneDepth", "sceneNormal", "sceneOcclusion", "skyCapture"}) {
            if (names(function))
                usage.functions.erase(function);
        }
        return usage.functions.size() + usage.engine.size() < count;
    }

    // a hook this pass leaves out, as under IN_COLOR_PASS; one that is there fails for its parameters
    for (const editor::ShaderHook& hook : editor::ShaderParameterParser::getHooks()) {
        if (meshPass && hooks.*hook.defined && names(hook.name)) {
            hooks.*hook.defined = std::any_of(functions.begin(), functions.end(), [&](const auto& function) { return getFunctionName(function.first) == hook.name; });
            return !(hooks.*hook.defined);
        }
    }
    return false;
}

// what the hooks of a build use; false when it has to be built again
bool readHookUsage(const shadercompiler::args_t& args, bool meshPass, editor::ShaderEffectAnnotations& vertexHooks, editor::ShaderEffectAnnotations& fragmentHooks,
                   HookUsage& vertexUsage, HookUsage& fragmentUsage) {
    bool read = true;
    std::vector<shadercompiler::input_t> inputs;
    shadercompiler::load_input(inputs, args);
    for (const shadercompiler::input_t& input : inputs) {
        const bool vertexStage = input.stage_type == shadercompiler::STAGE_VERTEX;
        HookUsage& usage = vertexStage ? vertexUsage : fragmentUsage;

        std::string log;
        std::map<std::string, shadercompiler::function_t> functions;
        if (!shadercompiler::parse_functions(functions, log, input, args)) {
            if (fixHookUsage(log, functions, meshPass, vertexStage ? vertexHooks : fragmentHooks, usage))
                read = false;
            continue;
        }

        // what a function calls, and what that calls
        std::function<void(const std::string&, std::set<std::string>&)> reach = [&](const std::string& function, std::set<std::string>& reached) {
            if (!reached.insert(function).second)
                return;
            for (const std::string& call : functions[function].calls)
                reach(call, reached);
        };
        // what main() runs of the project's files, with the globals; a macro can rename a hook
        std::set<std::string> drawn, hooked;
        reach("main(", drawn);
        reach("", hooked);
        for (const std::string& function : drawn) {
            if (functions[function].file[0] == '/')
                reach(function, hooked);
        }

        const HookUsage declared = usage;
        usage = HookUsage();
        auto addFields = [](const shadercompiler::function_t& function, const std::string& type, std::set<std::string>& fields) {
            for (const std::string& field : function.fields) {
                if (field.compare(0, type.size() + 1, type + ".") == 0)
                    fields.insert(field.substr(type.size() + 1));
            }
        };
        for (const std::string& name : hooked) {
            addFields(functions[name], "VertexContext", usage.context);
            addFields(functions[name], "FragmentContext", usage.context);
            addFields(functions[name], "Surface", usage.surface);
        }
        // any code needs what it names; a mesh has neutral functions where no hook calls them
        for (const auto& [name, function] : functions) {
            if (getFunctionName(name) != "loadShaderParameters")
                addFields(function, "ShaderParams_Engine", usage.engine);
            if (meshPass && !hooked.count(name))
                continue;
            for (const std::string& call : function.calls) {
                if (declared.functions.count(getFunctionName(call)))
                    usage.functions.insert(getFunctionName(call));
            }
        }
    }
    return read;
}

// parameter headers, hook defines and flags of what the hooks use; throws on a bad annotation
void setupShaderParameters(shadercompiler::args_t& args, const std::string& shaderAsset, ShaderType passType,
                           const editor::ShaderEffectAnnotations& vertexHooks, const editor::ShaderEffectAnnotations& fragmentHooks,
                           const HookUsage& vertexUsage, const HookUsage& fragmentUsage, editor::ShaderDeclarations& declared) {
    const bool meshPass = passType == ShaderType::MESH || passType == ShaderType::DEPTH || passType == ShaderType::GBUFFER;
    const bool primitive = passType == ShaderType::UI || passType == ShaderType::POINTS || passType == ShaderType::LINES;
    auto defined = [&](const char* name) {
        return std::any_of(args.defines.begin(), args.defines.end(), [&](const shadercompiler::define_t& define) { return define.def == name; });
    };

    const bool useVertexOffset = vertexHooks.vertexOffset;
    const bool useClipPosition = vertexHooks.clipPosition;
    const bool useCoverage = fragmentHooks.coverage;
    // the depth passes take only the surface alpha, of masked materials
    const bool useSurface = fragmentHooks.surface && (passType != ShaderType::DEPTH || defined("ALPHA_MASK"));
    const bool useColor = fragmentHooks.color && passType != ShaderType::DEPTH && passType != ShaderType::GBUFFER && passType != ShaderType::UNDERWATER;
    const bool useDepthOffset = fragmentHooks.depthOffset;
    const bool useUnderwaterColor = fragmentHooks.underwaterColor && passType == ShaderType::UNDERWATER;
    // the lights of the color pass, unless the file draws unlit
    const bool useLight = fragmentHooks.light && passType == ShaderType::MESH && !vertexHooks.unlit && !fragmentHooks.unlit;
    const bool useFragmentHooks = useCoverage || useSurface || useColor || useDepthOffset || useUnderwaterColor || useLight;
    // only where a fragment hook can read them
    const bool useVaryings = vertexHooks.varyingsHook && useFragmentHooks;
    const bool useVertexHooks = useVertexOffset || useClipPosition || useVaryings;
    if (vertexHooks.varyingsHook && vertexHooks.varyings.empty())
        throw std::runtime_error(shaderAsset + " fills varyings without declaring any with #pragma varying");
    // GLES3 has 15 varying vectors, the engine uses most
    if (vertexHooks.varyings.size() > 4)
        throw std::runtime_error(shaderAsset + " declares " + std::to_string(vertexHooks.varyings.size()) + " varyings, the limit is 4");
    if (useVertexHooks)
        args.defines.push_back({"USE_VERTEX_HOOKS", "1"});
    if (useVertexOffset)
        args.defines.push_back({"USE_VERTEX_OFFSET", "1"});
    if (useClipPosition)
        args.defines.push_back({"USE_CLIP_POSITION", "1"});
    if (useVaryings)
        args.defines.push_back({"USE_VARYINGS", "1"});
    // getVaryings compiles with the vertex hooks
    const bool varyingsType = vertexHooks.varyingsHook && useVertexHooks;
    if (varyingsType)
        args.defines.push_back({"HOOK_VARYINGS", "1"});
    if (useDepthOffset)
        args.defines.push_back({"USE_DEPTH_OFFSET", "1"});
    if (useCoverage)
        args.defines.push_back({"USE_COVERAGE", "1"});
    if (useSurface)
        args.defines.push_back({"USE_SURFACE", "1"});
    if (useColor)
        args.defines.push_back({"USE_COLOR", "1"});
    if (useLight)
        args.defines.push_back({"USE_LIGHT", "1"});
    if (useFragmentHooks)
        args.defines.push_back({"USE_FRAGMENT_HOOKS", "1"});
    if (meshPass)
        args.defines.push_back({passType == ShaderType::DEPTH ? "IN_DEPTH_PASS" : passType == ShaderType::GBUFFER ? "IN_GBUFFER_PASS" : "IN_COLOR_PASS", "1"});

    // the material maps a surface hook makes unnecessary
    const std::set<std::string>& replaces = fragmentHooks.surfaceReplaces;
    if (useSurface && replaces.count("baseColor") && replaces.count("alpha"))
        args.defines.push_back({"SURFACE_REPLACES_BASECOLOR_MAP", "1"});
    if (useSurface && replaces.count("metallic") && replaces.count("roughness"))
        args.defines.push_back({"SURFACE_REPLACES_METALLICROUGHNESS_MAP", "1"});
    if (useSurface && replaces.count("normal"))
        args.defines.push_back({"SURFACE_REPLACES_NORMAL_MAP", "1"});
    if (useSurface && replaces.count("occlusion"))
        args.defines.push_back({"SURFACE_REPLACES_OCCLUSION_MAP", "1"});
    if (useSurface && replaces.count("emissive"))
        args.defines.push_back({"SURFACE_REPLACES_EMISSIVE_MAP", "1"});

    // an unlit shader builds unlit under any light key
    if ((vertexHooks.unlit || fragmentHooks.unlit) && passType == ShaderType::MESH) {
        const bool light2D = defined("USE_LIGHT2D");
        const bool normals = defined("HAS_NORMALS");
        // the sky's color in the fog comes with the lighting, or as its own variant
        const bool fogSky = defined("HAS_FOG") && defined("USE_IBL");
        args.defines.erase(std::remove_if(args.defines.begin(), args.defines.end(), [&](const shadercompiler::define_t& define) {
            static const std::set<std::string> lighting = {"MATERIAL_UNLIT", "USE_PUNCTUAL", "USE_SHADOWS", "USE_IBL", "USE_GTAO", "DIRECTIONAL_LIGHTS_ONLY"};
            static const std::set<std::string> surface = {"HAS_NORMALS", "HAS_TANGENTS", "HAS_NORMAL_MAP"};
            return lighting.count(define.def) || (!light2D && surface.count(define.def));
        }), args.defines.end());
        args.defines.push_back({"MATERIAL_UNLIT", "1"});
        if (fogSky)
            args.defines.push_back({"USE_FOG_SKY", "1"});
        // the hooks keep the normals the lit key gave
        if (normals && !light2D && !defined("HAS_HOOK_NORMALS"))
            args.defines.push_back({"HAS_HOOK_NORMALS", "1"});
        declared.flags |= ShaderFlag_Unlit;
    }

    // tangents need the normal, and UVs without mesh tangents
    std::set<std::string> fragmentReads = fragmentUsage.context;
    const bool tangentFrame = meshPass && useFragmentHooks && (fragmentReads.count("tangent") || fragmentReads.count("bitangent"));
    if (tangentFrame) {
        fragmentReads.insert("normal");
        if (!defined("HAS_TANGENTS"))
            fragmentReads.insert("uv1");
    }
    // depth and G-buffer take the surface normal from the context
    if ((passType == ShaderType::DEPTH || passType == ShaderType::GBUFFER) && useSurface && fragmentUsage.surface.count("normal"))
        fragmentReads.insert("normal");
    // and tints the surface with the vertex color
    if ((passType == ShaderType::DEPTH || passType == ShaderType::GBUFFER) && useSurface)
        fragmentReads.insert("color");

    // vertex data the hooks read, where the pass has it
    const struct { const char* field; const char* name; bool available; } inputs[] = {
        {"uv1", "UV1", passType == ShaderType::UI || (meshPass && (defined("HAS_UV_SET1") || defined("HAS_HOOK_UV1")) && !defined("HAS_TERRAIN"))},
        {"uv2", "UV2", meshPass && (defined("HAS_UV_SET2") || defined("HAS_HOOK_UV2")) && !defined("HAS_TERRAIN")},
        {"normal", "NORMAL", meshPass && (defined("HAS_NORMALS") || defined("HAS_HOOK_NORMALS"))},
        {"color", "COLOR", (meshPass || primitive) && (defined("HAS_VERTEX_COLOR_VEC3") || defined("HAS_VERTEX_COLOR_VEC4") || defined("HAS_INSTANCING") || defined("HAS_RICH_TEXT"))},
        {"character", "CHARACTER", defined("HAS_RICH_TEXT")},
        {"fx", "FX", defined("HAS_RICH_TEXT")},
        {"instance", "INSTANCE", meshPass && defined("HAS_INSTANCING")},
        {"worldPosition", "POSITION", primitive}
    };
    for (const auto& input : inputs) {
        const bool vertex = useVertexHooks && vertexUsage.context.count(input.field);
        const bool fragment = useFragmentHooks && fragmentReads.count(input.field);
        if (input.available && (vertex || fragment))
            args.defines.push_back({std::string("HOOK_") + input.name, "1"});
        if (input.available && fragment)
            args.defines.push_back({std::string("HOOK_FRAGMENT_") + input.name, "1"});
    }
    if (tangentFrame) {
        args.defines.push_back({"HOOK_FRAGMENT_TANGENT", "1"});
        // depth passes take the tangent attribute
        if (passType != ShaderType::MESH && defined("HAS_TANGENTS"))
            args.defines.push_back({"HOOK_TANGENT", "1"});
    }

    // the files each stage reaches; an inactive hook is not read
    auto lookup = [&](const std::string& key) -> const std::string* {
        if ((key == "shader_hooks_vs.glsl" && !useVertexHooks) || (key == "shader_hooks_fs.glsl" && !useFragmentHooks))
            return nullptr;
        return findBuffer(args, key);
    };

    editor::ShaderEffectAnnotations vertexAnnotations;
    editor::ShaderEffectAnnotations fragmentAnnotations;
    editor::ShaderParameterParser::parseTree(args.vert_file, lookup, ShaderStageType::VERTEX, vertexAnnotations);
    editor::ShaderParameterParser::parseTree(args.frag_file, lookup, ShaderStageType::FRAGMENT, fragmentAnnotations);
    auto setEngine = [](editor::ShaderEffectAnnotations& annotations, const HookUsage& usage) {
        annotations.engineTime = usage.engine.count("time");
        annotations.engineResolution = usage.engine.count("resolution");
        annotations.enginePass = usage.engine.count("pass");
    };
    setEngine(vertexAnnotations, vertexUsage);
    setEngine(fragmentAnnotations, fragmentUsage);

    std::vector<std::string> errors = vertexAnnotations.errors;
    errors.insert(errors.end(), fragmentAnnotations.errors.begin(), fragmentAnnotations.errors.end());
    // of a section no hook reaches
    for (const editor::ShaderEffectAnnotations* hooks : {&vertexHooks, &fragmentHooks}) {
        for (const std::string& error : hooks->errors) {
            if (std::find(errors.begin(), errors.end(), error) == errors.end())
                errors.push_back(error);
        }
    }

    if (useCoverage && fragmentAnnotations.hasCoverageShadows && fragmentAnnotations.coverageShadows)
        declared.flags |= ShaderFlag_CoverageShadows;

    // both stages read one value by name, so they are checked together
    std::vector<editor::ShaderParameterDeclaration> declarations = vertexAnnotations.parameters;
    declarations.insert(declarations.end(), fragmentAnnotations.parameters.begin(), fragmentAnnotations.parameters.end());
    editor::ShaderParameterParser::checkDeclarations(declarations, errors);

    // shadows and camera depth share the program
    if (useClipPosition && passType == ShaderType::DEPTH)
        vertexAnnotations.enginePass = true;
    if (varyingsType) {
        args.fileBuffers["shader_varyings_vs.glsl"] = editor::ShaderParameterParser::generateVaryings(ShaderStageType::VERTEX, vertexHooks.varyings);
        args.fileBuffers["shader_varyings_fs.glsl"] = editor::ShaderParameterParser::generateVaryings(ShaderStageType::FRAGMENT, vertexHooks.varyings);
    }

    // scene inputs, neutral in passes drawn before the scene
    const bool postProcess = useColor && passType == ShaderType::POSTPROCESS;
    const bool colorPass = useFragmentHooks && passType == ShaderType::MESH;
    const bool sceneColor = colorPass && fragmentUsage.functions.count("sceneColor");
    const bool sceneDepth = (postProcess || colorPass) && fragmentUsage.functions.count("sceneDepth");
    const bool sceneNormal = postProcess && fragmentUsage.functions.count("sceneNormal");
    if (sceneColor)
        args.defines.push_back({"HOOK_SCENE_COLOR", "1"});
    if (sceneDepth)
        args.defines.push_back({"HOOK_SCENE_DEPTH", "1"});
    if (sceneNormal)
        args.defines.push_back({"HOOK_SCENE_NORMAL", "1"});
    if (postProcess && fragmentUsage.functions.count("sceneOcclusion"))
        args.defines.push_back({"HOOK_SCENE_OCCLUSION", "1"});
    // a sky reading its own capture back
    if (passType == ShaderType::SKYBOX && useFragmentHooks && fragmentUsage.functions.count("skyCapture"))
        args.defines.push_back({"HOOK_SKY_CAPTURE", "1"});
    if (sceneColor)
        declared.flags |= ShaderFlag_SceneColor;
    if (sceneDepth && colorPass)
        declared.flags |= ShaderFlag_SceneDepth;
    // where the camera sees the fragment
    const bool screenUV = meshPass && useFragmentHooks && fragmentUsage.context.count("screenUV");
    if (screenUV)
        args.defines.push_back({"HOOK_FRAGMENT_SCREEN", "1"});
    const bool depthRange = meshPass && useFragmentHooks && (fragmentUsage.context.count("nearPlane") || fragmentUsage.context.count("farPlane"));
    if (depthRange)
        args.defines.push_back({"HOOK_FRAGMENT_DEPTH_RANGE", "1"});
    const bool viewMatrix = meshPass && useFragmentHooks && fragmentUsage.context.count("worldToView");
    if (viewMatrix)
        args.defines.push_back({"HOOK_FRAGMENT_VIEW", "1"});
    // the object's matrix, which the vertex stage has
    const std::set<std::string>& vertexReads = vertexUsage.context;
    const bool objectMatrix = meshPass && useVertexHooks && (vertexReads.count("objectPosition") || vertexReads.count("objectScale") || vertexReads.count("objectToWorld"));
    if (objectMatrix)
        args.defines.push_back({"HOOK_OBJECT", "1"});
    // what sprite batching changes for the hooks
    if (passType == ShaderType::MESH) {
        const bool normal = (useVertexHooks && vertexReads.count("normal")) || (useFragmentHooks && fragmentReads.count("normal"));
        if (normal || objectMatrix || (useVertexHooks && vertexReads.count("localPosition")))
            declared.flags |= ShaderFlag_ObjectSpace;
        // a batch writes the texture region into uv1
        if ((useVertexHooks && vertexReads.count("uv1")) || (useFragmentHooks && fragmentReads.count("uv1")))
            declared.flags |= ShaderFlag_VertexUV;
        if ((useVertexHooks && vertexReads.count("color")) || (useFragmentHooks && fragmentReads.count("color")))
            declared.flags |= ShaderFlag_VertexColor;
    }
    // a sky's lighting is captured again for the sun only when it reads it
    if (passType == ShaderType::SKYBOX && useFragmentHooks) {
        if (fragmentReads.count("sunDirection") || fragmentReads.count("sunColor") || fragmentReads.count("sunIntensity"))
            declared.flags |= ShaderFlag_SkySun;
        if (fragmentReads.count("sunColor"))
            declared.flags |= ShaderFlag_SkySunColor;
    }

    // the model matrix of the types whose own blocks lack it
    const bool modelMatrix = primitive && (useVertexHooks || defined("HOOK_FRAGMENT_POSITION"));
    args.fileBuffers["shader_params_vs.glsl"] = editor::ShaderParameterParser::generateHeader(
        ShaderStageType::VERTEX, vertexAnnotations, (useVertexOffset ? editor::HookContext_Vertex : 0) | (useClipPosition ? editor::HookContext_Clip : 0) |
        (modelMatrix ? editor::HookContext_Model : 0), declared.parameters, declared.textures);
    args.fileBuffers["shader_params_fs.glsl"] = editor::ShaderParameterParser::generateHeader(
        ShaderStageType::FRAGMENT, fragmentAnnotations, ((useFragmentHooks && meshPass) ? editor::HookContext_Fragment : 0) |
        ((useSurface && passType == ShaderType::GBUFFER) || sceneNormal || viewMatrix ? editor::HookContext_View : 0) |
        (useDepthOffset || sceneDepth || depthRange ? editor::HookContext_Projection : 0) | (screenUV || sceneColor ? editor::HookContext_Screen : 0),
        declared.parameters, declared.textures);

    args.fileBuffers["shader_textures_vs.glsl"] = editor::ShaderParameterParser::generateTextureNames(ShaderStageType::VERTEX, declared.textures, true);
    args.fileBuffers["shader_textures_end_vs.glsl"] = editor::ShaderParameterParser::generateTextureNames(ShaderStageType::VERTEX, declared.textures, false);
    args.fileBuffers["shader_textures_fs.glsl"] = editor::ShaderParameterParser::generateTextureNames(ShaderStageType::FRAGMENT, declared.textures, true);
    args.fileBuffers["shader_textures_end_fs.glsl"] = editor::ShaderParameterParser::generateTextureNames(ShaderStageType::FRAGMENT, declared.textures, false);

    if (!errors.empty()){
        std::string message = "Shader parameter annotations:";
        for (const std::string& error : errors)
            message += "\n" + error;
        throw std::runtime_error(message);
    }
}

bool hasAnnotation(const shadercompiler::args_t& args, const char* tag,
                   const std::string& name, const char* value) {
    const std::string annotation = std::string("#pragma ") + tag + " " + name + " " + value;
    for (const auto& file : args.fileBuffers)
        if (file.second.find(annotation) != std::string::npos)
            return true;
    return false;
}

// SG_MAX_UNIFORMBLOCK_MEMBERS: on GL, a block of mixed member types declares them one by one
constexpr size_t maxMixedBlockMembers = 16;
// SG_MAX_SAMPLER_BINDSLOTS and SG_MAX_PORTABLE_TEXTURE_BINDINGS_PER_STAGE
constexpr size_t maxSamplers = 16;
constexpr size_t maxStageTextures = 16;
// D3D11 and Metal bind 8 blocks a stage; GL flattens them
constexpr size_t maxStageBlocks = 8;

// a shader past what the runtime loads, engine shaders included
std::string getShaderDataError(const ShaderData& shaderData) {
    size_t samplers = 0;
    for (const ShaderStage& stage : shaderData.stages) {
        samplers += stage.samplers.size();
        if (stage.textures.size() > maxStageTextures)
            return std::to_string(stage.textures.size()) + " textures in one stage, the limit is " + std::to_string(maxStageTextures);
        if (shaderData.lang != ShaderLang::GLSL && stage.uniformblocks.size() > maxStageBlocks)
            return std::to_string(stage.uniformblocks.size()) + " uniform blocks in one stage, the limit is " + std::to_string(maxStageBlocks);
    }
    if (samplers > maxSamplers)
        return std::to_string(samplers) + " samplers, the limit is " + std::to_string(maxSamplers) +
            "; textures of one filter and wrap share a sampler";

    for (const ShaderStage& stage : shaderData.stages) {
        for (const ShaderUniformBlock& block : stage.uniformblocks) {
            if (shaderData.lang == ShaderLang::GLSL && !block.flattened && block.uniforms.size() > maxMixedBlockMembers)
                return block.name + " mixes member types and has " + std::to_string(block.uniforms.size()) +
                    " members, more than the " + std::to_string(maxMixedBlockMembers) + " OpenGL loads";
        }
    }

    std::string error;
    if (!ShaderDataSerializer::validate(shaderData, &error))
        return error;
    return "";
}

} // namespace


// read from the sources the build resolves, so both see the same includes
editor::ShaderEffectAnnotations editor::ShaderBuilder::getShaderAnnotations(Project* project, const std::string& shader) {
    ShaderEffectAnnotations annotations;
    const std::shared_ptr<const CustomSourceSnapshot> sources = resolveCustomSources(project, shader);
    if (!sources->valid) {
        annotations.errors.push_back(sources->error);
        return annotations;
    }

    auto lookup = [&](const std::string& key) -> const std::string* {
        auto projectFile = sources->projectBuffers.find(key);
        if (projectFile != sources->projectBuffers.end())
            return &projectFile->second;
        auto engineFile = editor::shaderMap.find(key);
        return engineFile != editor::shaderMap.end() ? &engineFile->second : nullptr;
    };
    ShaderParameterParser::parseTree("/" + shader, lookup, ShaderStageType::VERTEX, annotations);
    ShaderParameterParser::parseTree("/" + shader, lookup, ShaderStageType::FRAGMENT, annotations);
    // the clashes the build would stop at
    ShaderParameterParser::checkDeclarations(annotations.parameters, annotations.errors);
    // pin numbers of live graphs are not parameters
    annotations.parameters.erase(std::remove_if(annotations.parameters.begin(), annotations.parameters.end(), [](const ShaderParameterDeclaration& declaration) {
        return ShaderGraphCompiler::isLiveCollection(declaration.collection);
    }), annotations.parameters.end());
    return annotations;
}

std::unordered_map<ShaderKey, ShaderData> editor::ShaderBuilder::shaderDataCache;
std::unordered_map<ShaderKey, std::future<ShaderData>> editor::ShaderBuilder::pendingBuilds;
std::mutex editor::ShaderBuilder::cacheMutex;
std::atomic<bool> editor::ShaderBuilder::shutdownRequested{false};

editor::ShaderBuilder::ShaderBuilder(){
}

editor::ShaderBuilder::~ShaderBuilder(){
}

// Mapping functions implementation with camelCase
ShaderVertexType editor::ShaderBuilder::mapVertexType(shadercompiler::attribute_type_t type) {
    using namespace shadercompiler;
    switch(type) {
        case attribute_type_t::FLOAT:  return ShaderVertexType::FLOAT;
        case attribute_type_t::FLOAT2: return ShaderVertexType::FLOAT2;
        case attribute_type_t::FLOAT3: return ShaderVertexType::FLOAT3;
        case attribute_type_t::FLOAT4: return ShaderVertexType::FLOAT4;
        case attribute_type_t::INT:    return ShaderVertexType::INT;
        case attribute_type_t::INT2:   return ShaderVertexType::INT2;
        case attribute_type_t::INT3:   return ShaderVertexType::INT3;
        case attribute_type_t::INT4:   return ShaderVertexType::INT4;
        default:                       return ShaderVertexType::FLOAT;
    }
}

ShaderUniformType editor::ShaderBuilder::mapUniformType(shadercompiler::uniform_type_t type) {
    using namespace shadercompiler;
    switch(type) {
        case uniform_type_t::FLOAT:  return ShaderUniformType::FLOAT;
        case uniform_type_t::FLOAT2: return ShaderUniformType::FLOAT2;
        case uniform_type_t::FLOAT3: return ShaderUniformType::FLOAT3;
        case uniform_type_t::FLOAT4: return ShaderUniformType::FLOAT4;
        case uniform_type_t::INT:    return ShaderUniformType::INT;
        case uniform_type_t::INT2:   return ShaderUniformType::INT2;
        case uniform_type_t::INT3:   return ShaderUniformType::INT3;
        case uniform_type_t::INT4:   return ShaderUniformType::INT4;
        case uniform_type_t::MAT3:   return ShaderUniformType::MAT3;
        case uniform_type_t::MAT4:   return ShaderUniformType::MAT4;
        default:                     return ShaderUniformType::FLOAT;
    }
}

TextureType editor::ShaderBuilder::mapTextureType(shadercompiler::texture_type_t type) {
    using namespace shadercompiler;
    switch(type) {
        case texture_type_t::TEXTURE_2D:    return TextureType::TEXTURE_2D;
        case texture_type_t::TEXTURE_3D:    return TextureType::TEXTURE_3D;
        case texture_type_t::TEXTURE_CUBE:  return TextureType::TEXTURE_CUBE;
        case texture_type_t::TEXTURE_ARRAY: return TextureType::TEXTURE_ARRAY;
        default:                            return TextureType::TEXTURE_2D;
    }
}

TextureSamplerType editor::ShaderBuilder::mapSamplerType(shadercompiler::texture_samplertype_t type) {
    using namespace shadercompiler;
    switch(type) {
        case texture_samplertype_t::FLOAT: return TextureSamplerType::FLOAT;
        case texture_samplertype_t::SINT:  return TextureSamplerType::SINT;
        case texture_samplertype_t::UINT:  return TextureSamplerType::UINT;
        case texture_samplertype_t::DEPTH: return TextureSamplerType::DEPTH;
        default:                           return TextureSamplerType::FLOAT;
    }
}

SamplerType editor::ShaderBuilder::mapSamplerFilterType(shadercompiler::sampler_type_t type) {
    using namespace shadercompiler;
    switch(type) {
        case sampler_type_t::FILTERING:   return SamplerType::FILTERING;
        case sampler_type_t::COMPARISON:  return SamplerType::COMPARISON;
        default:                          return SamplerType::FILTERING;
    }
}

ShaderStorageBufferType editor::ShaderBuilder::mapStorageType(shadercompiler::storage_buffer_type_t type) {
    using namespace shadercompiler;
    switch(type) {
        case storage_buffer_type_t::STRUCT: return ShaderStorageBufferType::STRUCT;
        default:                            return ShaderStorageBufferType::STRUCT;
    }
}

ShaderStageType editor::ShaderBuilder::mapStageType(shadercompiler::stage_type_t type) {
    using namespace shadercompiler;
    switch(type) {
        case STAGE_VERTEX:   return ShaderStageType::VERTEX;
        case STAGE_FRAGMENT: return ShaderStageType::FRAGMENT;
        case STAGE_COMPUTE:  return ShaderStageType::COMPUTE;
        default:             return ShaderStageType::VERTEX;
    }
}

ShaderLang editor::ShaderBuilder::mapLang(shadercompiler::lang_type_t lang) {
    using namespace shadercompiler;
    switch(lang) {
        case LANG_GLSL:  return ShaderLang::GLSL;
        case LANG_HLSL:  return ShaderLang::HLSL;
        case LANG_MSL:   return ShaderLang::MSL;
        case LANG_SPIRV: return ShaderLang::SPIRV;
        default:         return ShaderLang::GLSL;
    }
}

// Target selection must stay in step with ShaderPool::getShaderLangStr(backend), which
// names the file the result is stored under.
void editor::ShaderBuilder::applyShaderBackend(shadercompiler::args_t& args, ShaderBackend backend) {
    switch (backend) {
        case ShaderBackend::MetalMacOS:
        case ShaderBackend::MetalIOS:
            args.lang = shadercompiler::LANG_MSL;
            args.version = 20100; // SPIRV-Cross MSL 2.1, as MMmmpp
            args.platform = (backend == ShaderBackend::MetalIOS)
                ? shadercompiler::SHADER_IOS : shadercompiler::SHADER_MACOS;
            break;
        case ShaderBackend::D3D11:
            args.lang = shadercompiler::LANG_HLSL;
            args.version = 50;
            break;
        case ShaderBackend::Vulkan:
            args.lang = shadercompiler::LANG_SPIRV;
            args.version = 10;
            break;
        case ShaderBackend::GLES3:
            args.lang = shadercompiler::LANG_GLSL;
            args.version = 300;
            args.es = true;
            break;
        default:
            args.lang = shadercompiler::LANG_GLSL;
            args.version = 410;
            break;
    }
}

void editor::ShaderBuilder::setBackendLang(shadercompiler::args_t& args) {
    applyShaderBackend(args, ShaderPool::getShaderBackend());
}

// Implementation of convertToShaderData
ShaderData editor::ShaderBuilder::convertToShaderData(
    const std::vector<shadercompiler::spirvcross_t>& spirvcrossvec,
    const std::vector<shadercompiler::input_t>& inputs,
    const shadercompiler::args_t& args) {

    ShaderData shaderData;

    shaderData.lang = mapLang(args.lang);
    shaderData.version = args.version;
    shaderData.es = args.es;

    unsigned int texCount = 0, samplerCount = 0, ubCount = 0, sbCount = 0, pairCount = 0;

    for (const auto& cross : spirvcrossvec) {
        ShaderStage stage;
        stage.type = mapStageType(cross.stage_type);
        std::copy_n(cross.local_size, 3, stage.localSize);
        stage.name = args.output_basename;  // Using output basename for stage name
        stage.source = cross.source;

        // SPIRV (Vulkan) outputs bytecode instead of source
        if (!cross.bytecode.empty()) {
            stage.bytecode.size = static_cast<uint32_t>(cross.bytecode.size() * sizeof(uint32_t));
            stage.bytecode.data = new unsigned char[stage.bytecode.size];
            memcpy(stage.bytecode.data, cross.bytecode.data(), stage.bytecode.size);
        }

        // Attributes
        for (const auto& attr : cross.inputs) {
            ShaderAttr sa;
            sa.name = attr.name;
            sa.semanticName = attr.semantic_name;
            sa.semanticIndex = attr.semantic_index;
            sa.location = attr.location;
            sa.type = mapVertexType(attr.type);
            stage.attributes.push_back(sa);
        }

        // Uniform Blocks
        for (const auto& ub : cross.uniform_blocks) {
            ShaderUniformBlock sub;
            sub.name = ub.name;
            sub.instName = ub.inst_name;
            sub.set = ub.set;
            sub.binding = ub.binding;
            sub.slot = ubCount++;
            sub.sizeBytes = ub.size_bytes;
            sub.flattened = ub.flattened;

            for (const auto& u : ub.uniforms) {
                ShaderUniform su;
                su.name = ub.inst_name + "." + u.name;  // Qualified name
                su.type = mapUniformType(u.type);
                su.arrayCount = u.array_count;
                su.offset = u.offset;
                sub.uniforms.push_back(su);
            }
            stage.uniformblocks.push_back(sub);
        }

        // Storage Buffers
        for (const auto& sb : cross.storage_buffers) {
            ShaderStorageBuffer ssb;
            ssb.name = sb.name;
            ssb.instName = sb.inst_name;
            ssb.set = sb.set;
            ssb.binding = sb.binding;
            ssb.slot = sbCount++;
            ssb.sizeBytes = sb.size_bytes;
            ssb.readonly = sb.readonly;
            ssb.type = mapStorageType(sb.type);
            stage.storagebuffers.push_back(ssb);
        }

        for (const auto& image : cross.storage_images) {
            ColorFormat format;
            switch (image.format) {
                case shadercompiler::storage_format_t::RGBA8: format = ColorFormat::RGBA; break;
                case shadercompiler::storage_format_t::RGBA16F: format = ColorFormat::RGBA16F; break;
                case shadercompiler::storage_format_t::R32F: format = ColorFormat::R32F; break;
                default: throw std::runtime_error("Unsupported storage image format");
            }
            if (args.es && !image.writeonly && format != ColorFormat::R32F)
                throw std::runtime_error("OpenGL ES requires r32f for read/write storage images");
            stage.storageImages.push_back({image.name, image.set, image.binding,
                uint32_t(stage.storageImages.size()), format, image.writeonly, mapTextureType(image.type)});
        }

        // Textures
        for (const auto& tex : cross.textures) {
            ShaderTexture st;
            st.name = tex.name;
            st.set = tex.set;
            st.binding = tex.binding;
            st.slot = texCount++;
            st.type = mapTextureType(tex.type);
            st.samplerType = mapSamplerType(tex.sampler_type);
            if (st.samplerType == TextureSamplerType::FLOAT &&
                hasAnnotation(args, "image_sample_type", tex.name, "unfilterable_float"))
                st.samplerType = TextureSamplerType::UNFILTERABLE_FLOAT;
            stage.textures.push_back(st);
        }

        // Samplers
        for (const auto& s : cross.samplers) {
            ShaderSampler ss;
            ss.name = s.name;
            ss.set = s.set;
            ss.binding = s.binding;
            ss.slot = samplerCount++;
            ss.type = hasAnnotation(args, "sampler_type", s.name, "nonfiltering")
                ? SamplerType::NONFILTERING : mapSamplerFilterType(s.type);
            stage.samplers.push_back(ss);
        }

        // Texture-Sampler Pairs
        for (const auto& tsp : cross.texture_sampler_pairs) {
            ShaderTextureSamplerPair pair;
            pair.name = tsp.name;
            pair.textureName = tsp.texture_name;
            pair.samplerName = tsp.sampler_name;
            pair.slot = pairCount++;
            stage.textureSamplerPairs.push_back(pair);
        }

        shaderData.stages.push_back(stage);
    }

    return shaderData;
}

void editor::ShaderBuilder::addMeshPropertyDefinitions(std::vector<shadercompiler::define_t>& defs, const uint64_t prop) {
    if (prop & (1 << 0))  defs.push_back({"MATERIAL_UNLIT", "1"});            // 'Ult'
    if (prop & (1 << 1))  defs.push_back({"HAS_UV_SET1", "1"});               // 'Uv1'
    if (prop & (1 << 2))  defs.push_back({"HAS_UV_SET2", "1"});               // 'Uv2'
    if (prop & (1 << 3))  defs.push_back({"USE_PUNCTUAL", "1"});              // 'Puc'
    if (prop & (1 << 4))  defs.push_back({"USE_SHADOWS", "1"});               // 'Shw'
    if (prop & (1 << 5))  defs.push_back({"USE_FOG_SKY", "1"});               // 'Fsk'
    if (prop & (1 << 6))  defs.push_back({"HAS_NORMALS", "1"});               // 'Nor'
    if (prop & (1 << 7))  defs.push_back({"HAS_NORMAL_MAP", "1"});            // 'Nmp'
    if (prop & (1 << 8))  defs.push_back({"HAS_TANGENTS", "1"});              // 'Tan'
    if (prop & (1 << 9))  defs.push_back({"HAS_VERTEX_COLOR_VEC3", "1"});     // 'Vc3'
    if (prop & (1 << 10)) defs.push_back({"HAS_VERTEX_COLOR_VEC4", "1"});     // 'Vc4'
    if (prop & (1 << 11)) defs.push_back({"HAS_TEXTURERECT", "1"});           // 'Txr'
    if (prop & (1 << 12)) defs.push_back({"HAS_FOG", "1"});                   // 'Fog'
    if (prop & (1 << 13)) defs.push_back({"HAS_SKINNING", "1"});              // 'Ski'
    if (prop & (1 << 14)) defs.push_back({"HAS_MORPHTARGET", "1"});           // 'Mta'
    if (prop & (1 << 15)) defs.push_back({"HAS_MORPHNORMAL", "1"});           // 'Mnr'
    if (prop & (1 << 16)) defs.push_back({"HAS_MORPHTANGENT", "1"});          // 'Mtg'
    if (prop & (1 << 17)) defs.push_back({"HAS_TERRAIN", "1"});               // 'Ter'
    if (prop & (1 << 18)) defs.push_back({"HAS_INSTANCING", "1"});            // 'Ist'
    if (prop & (1 << 19)) defs.push_back({"USE_IBL", "1"});                   // 'Ibl'
    if (prop & (1 << 20)) defs.push_back({"USE_MIRROR", "1"});                // 'Mir'
    if (prop & (1 << 21)) defs.push_back({"USE_GTAO", "1"});                  // 'Gao'
    if (prop & (1 << 22)) defs.push_back({"USE_LIGHT2D", "1"});               // 'L2d'
    if (prop & (1 << 23)) defs.push_back({"USE_SHADOWS_2D", "1"});            // 'S2d'
    if (prop & (1 << 24)) defs.push_back({"ALPHA_MASK", "1"});                 // 'Ams'
    if (prop & (1 << 25)) defs.push_back({"ALPHA_OPAQUE", "1"});               // 'Aop'
    if (prop & (1 << 26)) defs.push_back({"USE_INSTANCE_FADE", "1"});          // 'Ifd'
    if (prop & (1 << 27)) defs.push_back({"HAS_TERRAIN_PBR", "1"});            // 'Tpb'
    if (prop & (1 << 29)) defs.push_back({"HAS_HOOK_UV1", "1"});               // 'Hu1'
    if (prop & (1 << 30)) defs.push_back({"HAS_HOOK_NORMALS", "1"});           // 'Hnr'
    if (prop & (1u << 31)) defs.push_back({"HAS_HOOK_UV2", "1"});              // 'Hu2'
    if (prop & (1ull << 33)) defs.push_back({"USE_CLUSTERS", "1"}); // Clu
    if (prop & ((uint64_t)1 << 32)) defs.push_back({"HAS_TERRAIN_INDEX", "1"}); // 'Tmi'
}

void editor::ShaderBuilder::addDepthMeshPropertyDefinitions(std::vector<shadercompiler::define_t>& defs, const uint32_t prop) {
    if (prop & (1 << 0))  defs.push_back({"HAS_TEXTURE", "1"});       // 'Tex'
    if (prop & (1 << 1))  defs.push_back({"HAS_SKINNING", "1"});      // 'Ski'
    if (prop & (1 << 2))  defs.push_back({"HAS_MORPHTARGET", "1"});   // 'Mta'
    if (prop & (1 << 3))  defs.push_back({"HAS_MORPHNORMAL", "1"});   // 'Mnr'
    if (prop & (1 << 4))  defs.push_back({"HAS_MORPHTANGENT", "1"});  // 'Mtg'
    if (prop & (1 << 5))  defs.push_back({"HAS_TERRAIN", "1"});       // 'Ter'
    if (prop & (1 << 6))  defs.push_back({"HAS_INSTANCING", "1"});    // 'Ist'
    if (prop & (1 << 7))  defs.push_back({"ALPHA_MASK", "1"});         // 'Ams'
    if (prop & (1 << 8))  defs.push_back({"USE_INSTANCE_FADE", "1"}); // 'Ifd'
    if (prop & (1 << 9))  defs.push_back({"HAS_UV_SET1", "1"});       // 'Uv1'
    if (prop & (1 << 10)) defs.push_back({"HAS_NORMALS", "1"});       // 'Nor'
    if (prop & (1 << 11)) defs.push_back({"HAS_VERTEX_COLOR_VEC3", "1"}); // 'Vc3'
    if (prop & (1 << 12)) defs.push_back({"HAS_VERTEX_COLOR_VEC4", "1"}); // 'Vc4'
    if (prop & (1 << 13)) defs.push_back({"HAS_UV_SET2", "1"});       // 'Uv2'
    if (prop & (1 << 14)) defs.push_back({"HAS_TANGENTS", "1"});      // 'Tan'
    if (prop & (1 << 15)) defs.push_back({"HAS_TEXTURERECT", "1"});   // 'Txr'
}

void editor::ShaderBuilder::addGBufferMeshPropertyDefinitions(std::vector<shadercompiler::define_t>& defs, const uint32_t prop) {
    if (prop & (1 << 0))  defs.push_back({"HAS_BASECOLOR_TEXTURE", "1"});         // 'Bct'
    if (prop & (1 << 1))  defs.push_back({"HAS_NORMALS", "1"});                   // 'Nor'
    if (prop & (1 << 2))  defs.push_back({"HAS_SKINNING", "1"});                  // 'Ski'
    if (prop & (1 << 3))  defs.push_back({"HAS_MORPHTARGET", "1"});               // 'Mta'
    if (prop & (1 << 4))  defs.push_back({"HAS_MORPHNORMAL", "1"});               // 'Mnr'
    if (prop & (1 << 5))  defs.push_back({"HAS_MORPHTANGENT", "1"});              // 'Mtg'
    if (prop & (1 << 6))  defs.push_back({"HAS_TERRAIN", "1"});                   // 'Ter'
    if (prop & (1 << 7))  defs.push_back({"HAS_INSTANCING", "1"});                // 'Ist'
    if (prop & (1 << 8))  defs.push_back({"HAS_METALLICROUGHNESS_TEXTURE", "1"}); // 'Mrt'
    if (prop & (1 << 9))  defs.push_back({"HAS_TERRAIN_PBR", "1"});               // 'Tpb'
    if (prop & (1 << 10)) defs.push_back({"HAS_OCCLUSION_TEXTURE", "1"});         // 'Occ'
    if (prop & (1 << 11)) defs.push_back({"OCCLUSION_UV2", "1"});                 // 'Ou2'
    if (prop & (1 << 12)) defs.push_back({"HAS_UV_SET1", "1"});                   // 'Uv1'
    if (prop & (1 << 13)) defs.push_back({"HAS_VERTEX_COLOR_VEC3", "1"});         // 'Vc3'
    if (prop & (1 << 14)) defs.push_back({"HAS_VERTEX_COLOR_VEC4", "1"});         // 'Vc4'
    if (prop & (1 << 15)) defs.push_back({"HAS_UV_SET2", "1"});                   // 'Uv2'
    if (prop & (1 << 16)) defs.push_back({"HAS_TANGENTS", "1"});                  // 'Tan'
    if (prop & (1 << 17)) defs.push_back({"HAS_TEXTURERECT", "1"});               // 'Txr'
    if (prop & (1 << 18)) defs.push_back({"HAS_TERRAIN_INDEX", "1"});             // 'Tmi'
}

void editor::ShaderBuilder::addUIPropertyDefinitions(std::vector<shadercompiler::define_t>& defs, const uint32_t prop) {
    if (prop & (1 << 0))  defs.push_back({"HAS_TEXTURE", "1"});              // 'Tex'
    if (prop & (1 << 1))  defs.push_back({"HAS_FONTATLAS_TEXTURE", "1"});    // 'Ftx'
    if (prop & (1 << 2))  defs.push_back({"HAS_VERTEX_COLOR_VEC3", "1"});    // 'Vc3'
    if (prop & (1 << 3))  defs.push_back({"HAS_VERTEX_COLOR_VEC4", "1"});    // 'Vc4'
    if (prop & (1 << 4))  defs.push_back({"HAS_RICH_TEXT", "1"});            // 'Rtx'
}

void editor::ShaderBuilder::addPointsPropertyDefinitions(std::vector<shadercompiler::define_t>& defs, const uint32_t prop) {
    if (prop & (1 << 0))  defs.push_back({"HAS_TEXTURE", "1"});              // 'Tex'
    if (prop & (1 << 1))  defs.push_back({"HAS_VERTEX_COLOR_VEC3", "1"});    // 'Vc3'
    if (prop & (1 << 2))  defs.push_back({"HAS_VERTEX_COLOR_VEC4", "1"});    // 'Vc4'
    if (prop & (1 << 3))  defs.push_back({"HAS_TEXTURERECT", "1"});          // 'Txr'
}

void editor::ShaderBuilder::addLinesPropertyDefinitions(std::vector<shadercompiler::define_t>& defs, const uint32_t prop) {
    if (prop & (1 << 0))  defs.push_back({"HAS_VERTEX_COLOR_VEC3", "1"});    // 'Vc3'
    if (prop & (1 << 1))  defs.push_back({"HAS_VERTEX_COLOR_VEC4", "1"});    // 'Vc4'
}

void editor::ShaderBuilder::addWaterPropertyDefinitions(std::vector<shadercompiler::define_t>& defs, const uint32_t prop) {
    if (prop & (1 << 0))  defs.push_back({"HAS_FOG", "1"});                  // 'Fog'
    if (prop & (1 << 1))  defs.push_back({"USE_SCENE_DEPTH", "1"});          // 'Dep'
    if (prop & (1 << 2))  defs.push_back({"USE_PLANAR_REFLECTION", "1"});    // 'Prf'
    if (prop & (1 << 3))  defs.push_back({"USE_SHADOWS", "1"});              // 'Shw'
    if (prop & (1 << 4))  defs.push_back({"USE_REFRACTION", "1"});           // 'Rfr'
    if (prop & (1 << 5))  defs.push_back({"USE_OCEAN_WAVES", "1"});          // 'Oce'
    if (prop & (1 << 6))  defs.push_back({"USE_SURF", "1"});                 // 'Srf'
    if (prop & (1 << 7))  defs.push_back({"USE_FOAM_TEXTURE", "1"});         // 'Foa'
}

ShaderBuildResult editor::ShaderBuilder::buildShader(ShaderKey shaderKey, Project* project) {
    std::unique_lock<std::mutex> lock(cacheMutex);

    // Check if already in cache
    if (shaderDataCache.count(shaderKey)){
        return ShaderBuildResult(shaderDataCache[shaderKey], ResourceLoadState::Finished);
    }

    // Try disk cache (<cache>/doriax/shaders/<version>/<basename>.sdat). Shader files
    // are cached too (the run-build / standalone runtime loads shaders from this same
    // dir and cannot compile). A persisted source signature covers the file and its
    // exact resolved include graph. The validation key is the storage key
    // (customId stripped) because that id is session-local and would not match across
    // the editor and a separate run process.
    const bool isCustom = ShaderPool::getCustomIdFromKey(shaderKey) != 0;
    if (project) {
        lock.unlock();
        const bool live = isLiveShader(shaderKey);
        std::filesystem::path cachePath = getShaderCachePath(shaderKey, project, live);
        bool fresh = isCustom ? !isCustomCacheStale(shaderKey, project, cachePath)
                              : !isBuiltinCacheStale(cachePath);
        // a pass without pin numbers has the plain name
        if (!fresh && live) {
            cachePath = getShaderCachePath(shaderKey, project);
            fresh = isCustom ? !isCustomCacheStale(shaderKey, project, cachePath)
                             : !isBuiltinCacheStale(cachePath);
        }
        if (fresh) {
            ShaderData diskData;
            std::string err;
            if (ShaderDataSerializer::readFromFile(cachePath.string(), ShaderPool::getStorageKey(shaderKey), diskData, &err)) {
                lock.lock();
                shaderDataCache[shaderKey] = diskData;
                printf("Shader loaded from disk cache: %s\n", cachePath.string().c_str());
                return ShaderBuildResult(diskData, ResourceLoadState::Finished);
            }
        }
        lock.lock();
    }

    // Check if already building
    if (pendingBuilds.count(shaderKey)) {
        auto& future = pendingBuilds[shaderKey];
        if (future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            // Build finished, move to cache
            try {
                ShaderData data = future.get();
                shaderDataCache[shaderKey] = data;
                pendingBuilds.erase(shaderKey);

                lock.unlock();
                // Persist cache after build finishes (outside lock).
                (void)saveShaderDataCache(shaderKey, project, data);

                return ShaderBuildResult(data, ResourceLoadState::Finished);
            } catch (const std::exception& e) {
                pendingBuilds.erase(shaderKey);
                return ShaderBuildResult({}, ResourceLoadState::Failed);
            }
        } else {
            // Still building
            return ShaderBuildResult({}, ResourceLoadState::Loading);
        }
    }

    if (!Engine::isAsyncLoading()) {
        try {
            lock.unlock();
            ShaderData data = buildShaderInternal(shaderKey, project, false);
            lock.lock();
            shaderDataCache[shaderKey] = data;
            lock.unlock();

            (void)saveShaderDataCache(shaderKey, project, data);

            return ShaderBuildResult(data, ResourceLoadState::Finished);
        } catch (const std::exception& e) {
            return ShaderBuildResult({}, ResourceLoadState::Failed);
        }
    }

    // Start new async build
    std::string shaderName = getShaderDisplayName(shaderKey);
    ResourceProgress::startBuild(shaderKey, ResourceType::Shader, shaderName);

    // Use thread pool instead of std::async
    pendingBuilds[shaderKey] = ThreadPoolManager::getInstance().enqueue(
        [this, shaderKey, project]() {
            // A fallback can compile another variant, but only the requested key owns progress.
            try {
                ShaderData data = buildShaderInternal(shaderKey, project, true);
                ResourceProgress::completeBuild(shaderKey);
                return data;
            } catch (...) {
                ResourceProgress::failBuild(shaderKey);
                throw;
            }
        }
    );

    return ShaderBuildResult({}, ResourceLoadState::Loading);
}

void editor::ShaderBuilder::buildMissingShaders(const std::set<ShaderKey>& shaderKeys, Project* project) {
    if (!project) {
        return;
    }

    // runs need the pin numbers in the code
    for (const ShaderKey& shaderKey : shaderKeys) {
        const std::filesystem::path cachePath = getShaderCachePath(shaderKey, project);
        const bool isCustom = ShaderPool::getCustomIdFromKey(shaderKey) != 0;
        const bool fresh = isCustom ? !isCustomCacheStale(shaderKey, project, cachePath, ShaderSourceUse::RUN)
                                    : !isBuiltinCacheStale(cachePath);

        ShaderData diskData;
        if (fresh && ShaderDataSerializer::readFromFile(cachePath.string(), ShaderPool::getStorageKey(shaderKey), diskData)) {
            continue;
        }

        try {
            const ShaderData data = buildShaderInternal(shaderKey, project, false, ShaderSourceUse::RUN);
            (void)saveShaderDataCache(shaderKey, project, data, nullptr, ShaderSourceUse::RUN);
        } catch (const std::exception&) {
            // buildShaderInternal reports it; the remaining keys still build
        }
    }
}

void editor::ShaderBuilder::requestShutdown() {
    std::lock_guard<std::mutex> lock(cacheMutex);
    shutdownRequested = true;

    // Wait for all pending builds to complete
    for (auto& [key, future] : pendingBuilds) {
        if (future.valid()) {
            future.wait(); // Wait for completion
        }
    }
    pendingBuilds.clear();
}

bool editor::ShaderBuilder::setupShaderArgs(shadercompiler::args_t& args, ShaderType shaderType, uint64_t properties) {
    if (shaderType == ShaderType::MESH){
        args.vert_file = "mesh.vert";
        args.frag_file = "mesh.frag";
        addMeshPropertyDefinitions(args.defines, properties);
    }else if (shaderType == ShaderType::DEPTH){
        args.vert_file = "depth.vert";
        args.frag_file = "depth.frag";
        addDepthMeshPropertyDefinitions(args.defines, static_cast<uint32_t>(properties));
    }else if (shaderType == ShaderType::GBUFFER){
        args.vert_file = "gbuffer.vert";
        args.frag_file = "gbuffer.frag";
        addGBufferMeshPropertyDefinitions(args.defines, static_cast<uint32_t>(properties));
    }else if (shaderType == ShaderType::UI){
        args.vert_file = "ui.vert";
        args.frag_file = "ui.frag";
        addUIPropertyDefinitions(args.defines, static_cast<uint32_t>(properties));
    }else if (shaderType == ShaderType::POINTS){
        args.vert_file = "points.vert";
        args.frag_file = "points.frag";
        addPointsPropertyDefinitions(args.defines, static_cast<uint32_t>(properties));
    }else if (shaderType == ShaderType::LINES){
        args.vert_file = "lines.vert";
        args.frag_file = "lines.frag";
        addLinesPropertyDefinitions(args.defines, static_cast<uint32_t>(properties));
    }else if (shaderType == ShaderType::SKYBOX){
        args.vert_file = "sky.vert";
        args.frag_file = "sky.frag";
    }else if (shaderType == ShaderType::GTAO){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "gtao.frag";
    }else if (shaderType == ShaderType::GTAO_BLUR){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "gtao_blur.frag";
    }else if (shaderType == ShaderType::SSR){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "ssr.frag";
    }else if (shaderType == ShaderType::SSR_BLUR){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "ssr_blur.frag";
    }else if (shaderType == ShaderType::COMPOSITE){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "composite.frag";
    }else if (shaderType == ShaderType::SHADOW2D){
        args.vert_file = "shadow2d.vert";
        args.frag_file = "shadow2d.frag";
    }else if (shaderType == ShaderType::BLIT){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "blit.frag";
    }else if (shaderType == ShaderType::POSTPROCESS){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "postprocess.frag";
    }else if (shaderType == ShaderType::WATER){
        args.vert_file = "water.vert";
        args.frag_file = "water.frag";
        addWaterPropertyDefinitions(args.defines, static_cast<uint32_t>(properties));
    }else if (shaderType == ShaderType::UNDERWATER){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "underwater.frag";
    }else if (shaderType == ShaderType::PROBE_FILTER){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "probe_filter.frag";
    }else if (shaderType == ShaderType::BLOOM_DOWNSAMPLE){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "bloom_down.frag";
    }else if (shaderType == ShaderType::BLOOM_UPSAMPLE){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "bloom_up.frag";
    }else if (shaderType == ShaderType::TONEMAP){
        args.vert_file = "fullscreen.vert";
        args.frag_file = "tonemap.frag";
    }else{
        return false;
    }

    if (shaderType == ShaderType::MESH || shaderType == ShaderType::GBUFFER){
        args.defines.push_back({"MAX_TERRAIN_LAYERS", std::to_string(MAX_TERRAIN_LAYERS)});
    }
    if (shaderType == ShaderType::MESH || shaderType == ShaderType::WATER){
        args.defines.push_back({"MAX_LIGHTS", std::to_string(MAX_LIGHTS)});
        args.defines.push_back({"MAX_SHADOW_ATLAS_SLOTS", std::to_string(MAX_SHADOW_ATLAS_SLOTS)});
        args.defines.push_back({"MAX_POINT_SHADOW_ATLAS_SLOTS", std::to_string(MAX_POINT_SHADOW_ATLAS_SLOTS)});
        args.defines.push_back({"MAX_SHADOWCASCADES", std::to_string(MAX_SHADOWCASCADES)});
    }
    if (shaderType == ShaderType::MESH){
        args.defines.push_back({"MAX_LIGHTS_2D", std::to_string(MAX_LIGHTS_2D)});
        if (properties & (1u << 28)){
            args.defines.push_back({"DIRECTIONAL_LIGHTS_ONLY", "1"});
        }
    }
    if (shaderType == ShaderType::WATER){
        args.defines.push_back({"MAX_WATER_EXCLUSIONS", std::to_string(MAX_WATER_EXCLUSIONS)});
    }
    if (shaderType == ShaderType::GBUFFER){
        // suppresses the terrain texture-coordinate varyings in the shared includes
        // (the G-buffer fragment does not consume them); mirrors depth.vert
        args.defines.push_back({"DEPTH_SHADER", "1"});
    }
    if (shaderType == ShaderType::SSR){
        args.defines.push_back({"SSR_MAX_STEPS", "128"});
    }

    return true;
}

void editor::ShaderBuilder::setupBuildArgs(shadercompiler::args_t& args, ShaderKey shaderKey, Project* project, ShaderDeclarations& declarations, ShaderSourceUse use, bool fogSky) {
    ShaderType shaderType = ShaderPool::getShaderTypeFromKey(shaderKey);
    uint64_t properties = ShaderPool::getPropertiesFromKey(shaderKey);
    uint16_t customId = ShaderPool::getCustomIdFromKey(shaderKey);

    if (shaderType == ShaderType::BLOOM_DOWNSAMPLE_COMPUTE){
        args.comp_file = "bloom_down.comp";
        if (properties & 1u) args.defines.push_back({"BLOOM_HDR", "1"});
    }
    if (shaderType == ShaderType::SSR_BLUR_COMPUTE){
        args.comp_file = "ssr_blur.comp";
        if (properties & 1u) args.defines.push_back({"SSR_HDR", "1"});
    }
    if (shaderType == ShaderType::GTAO_BLUR_COMPUTE) args.comp_file = "gtao_blur.comp";
    if (shaderType == ShaderType::CLUSTER_LIGHTS) args.comp_file = "cluster_lights.comp";
    if (shaderType == ShaderType::HIZ) args.comp_file = "hiz.comp";
    if (shaderType == ShaderType::MESH_OCCLUSION){
        args.comp_file = "mesh_cull.comp";
        args.defines.push_back({"USE_HIZ", "1"});
    }
    if (shaderType == ShaderType::SKINNING_COMPUTE) args.comp_file = "skinning.comp";
    if (shaderType == ShaderType::MESH_PARTICLES) args.comp_file = (properties & 1u) ? "mesh_cull.comp" : "mesh_particles.comp";
    if (shaderType == ShaderType::POINT_PARTICLES) args.comp_file = (properties & 1u) ? "point_sort.comp" : "point_particles.comp";
    if (shaderType == ShaderType::WATER_WAKE) args.comp_file = "waterwake.comp";
    if (shaderType == ShaderType::FROXEL) args.comp_file = "froxel.comp";
    if (!args.comp_file.empty()){
        if (shaderType == ShaderType::FROXEL){
            args.defines.push_back({"MAX_LIGHTS", std::to_string(MAX_LIGHTS)});
            args.defines.push_back({"MAX_SHADOW_ATLAS_SLOTS", std::to_string(MAX_SHADOW_ATLAS_SLOTS)});
            args.defines.push_back({"MAX_POINT_SHADOW_ATLAS_SLOTS", std::to_string(MAX_POINT_SHADOW_ATLAS_SLOTS)});
            if (properties & 1u) args.defines.push_back({"TEMPORAL_FOG", "1"});
        }
        if (args.lang == shadercompiler::LANG_GLSL) args.version = args.es ? 310 : 430;
        return;
    }
    if (shaderType == ShaderType::VOLUME_MESH || shaderType == ShaderType::VOLUME_WATER){
        args.defines.push_back({"USE_FROXELS", "1"});
        shaderType = shaderType == ShaderType::VOLUME_MESH ? ShaderType::MESH : ShaderType::WATER;
    }
    // Built-in entry-point files + property #defines (the same for shader files).
    if (!setupShaderArgs(args, shaderType, properties)) {
        throw std::runtime_error("Unknown shader type");
    }

    const bool meshPass = shaderType == ShaderType::MESH || shaderType == ShaderType::DEPTH || shaderType == ShaderType::GBUFFER;
    if (args.lang == shadercompiler::LANG_GLSL && meshPass)
        args.defines.push_back({"SKINNING_TEXTURE", "1"});

    if (!fogSky)
        removeDefine(args, "USE_FOG_SKY");

    // the built-in shaders declare no parameters
    args.fileBuffers["shader_params_vs.glsl"] = "// no parameters\n";
    args.fileBuffers["shader_params_fs.glsl"] = "// no parameters\n";

    if (customId == 0)
        return;

    // the shader file and its project includes
    if (!project) {
        throw std::runtime_error("Shader file requested without a project");
    }

    std::string shader = ShaderPool::getCustomShaderName(customId);
    if (shader.empty()) {
        throw std::runtime_error("Unknown shader file id");
    }

    const std::shared_ptr<const CustomSourceSnapshot> sources = resolveCustomSources(project, shader, use);
    if (!sources->valid)
        throw std::runtime_error(sources->error.empty() ? "Could not resolve the shader file" : sources->error);

    for (const auto& [key, content] : sources->projectBuffers)
        args.fileBuffers[key] = content;

    ShaderEffectAnnotations vertexHooks, fragmentHooks;
    readShaderFile(args, shader, shaderType, vertexHooks, fragmentHooks);

    HookUsage vertexUsage, fragmentUsage;
    auto setupFile = [&](shadercompiler::args_t& build, ShaderDeclarations& declared) {
        setupShaderParameters(build, shader, shaderType, vertexHooks, fragmentHooks, vertexUsage, fragmentUsage, declared);
        // the one an unlit file takes too
        if (!fogSky)
            removeDefine(build, "USE_FOG_SKY");

        // compiled with its stages as conditions
        for (const auto& [key, content] : sources->projectBuffers)
            build.fileBuffers[key] = ShaderParameterParser::getStageConditions(content);
    };

    // parsed first with all the engine has, to learn what the hooks use of it
    vertexUsage.engine = fragmentUsage.engine = {"time", "resolution", "pass"};
    fragmentUsage.functions = {"sceneColor", "sceneDepth", "sceneNormal", "sceneOcclusion", "skyCapture"};
    shadercompiler::args_t probe;
    do {
        probe = args;
        ShaderDeclarations probed;
        setupFile(probe, probed);
    } while (!readHookUsage(probe, meshPass, vertexHooks, fragmentHooks, vertexUsage, fragmentUsage));

    setupFile(args, declarations);
}

std::string editor::ShaderBuilder::getLangSuffix(shadercompiler::lang_type_t lang, int version, bool es, shadercompiler::platform_t platform) {
    if (lang == shadercompiler::LANG_GLSL) {
        return es ? "_glsl" + std::to_string(version) + "es" : "_glsl" + std::to_string(version);
    } else if (lang == shadercompiler::LANG_HLSL) {
        return "_hlsl" + std::to_string(version);
    } else if (lang == shadercompiler::LANG_MSL) {
        return (platform == shadercompiler::SHADER_IOS) ? "_msl" + std::to_string(version) + "ios" : "_msl" + std::to_string(version) + "macos";
    } else if (lang == shadercompiler::LANG_SPIRV) {
        return "_spirv" + std::to_string(version);
    }
    return "";
}

ShaderData editor::ShaderBuilder::buildShaderInternal(ShaderKey shaderKey, Project* project, bool trackProgress, ShaderSourceUse use, bool fogSky){
    if (shutdownRequested) {
        throw std::runtime_error("Shutdown requested");
    }
    const uint32_t generation = customShaderGeneration;
    if (trackProgress) {
        ResourceProgress::updateProgress(shaderKey, 0.1f); // Starting
    }

    ShaderType shaderType = ShaderPool::getShaderTypeFromKey(shaderKey);
    uint64_t properties = ShaderPool::getPropertiesFromKey(shaderKey);
    uint16_t customId = ShaderPool::getCustomIdFromKey(shaderKey);

    std::vector<shadercompiler::input_t> inputs;
    shadercompiler::args_t args = shadercompiler::initialize_args();
    args.isValid = true;
    args.useBuffers = true;
    args.fileBuffers = editor::shaderMap;
    setBackendLang(args);

    // Capture the GLSL compiler log so failures surface in the editor output window
    // (otherwise the details only reach stderr/app output).
    std::string compileLog;
    args.error_output = &compileLog;

    ShaderDeclarations declarations;
    try {
        setupBuildArgs(args, shaderKey, project, declarations, use, fogSky);
    } catch (const std::exception& e) {
        Out::error("Shader %s failed: %s", getShaderDisplayName(shaderKey).c_str(), e.what());
        throw;
    }

    if (shutdownRequested) {
        throw std::runtime_error("Shutdown requested");
    }
    if (trackProgress) {
        ResourceProgress::updateProgress(shaderKey, 0.3f); // Setup complete
    }

    if (!shadercompiler::load_input(inputs, args)) {
        //printf("Error loading shader input\n");
        throw std::runtime_error("Error loading shader input");
    }

    if (shutdownRequested) {
        throw std::runtime_error("Shutdown requested");
    }
    if (trackProgress) {
        ResourceProgress::updateProgress(shaderKey, 0.5f); // Input loaded
    }

    std::vector<shadercompiler::spirv_t> spirvvec;
    spirvvec.resize(inputs.size());
    if (!shadercompiler::compile_to_spirv(spirvvec, inputs, args)) {
        Out::error("Shader %s failed to compile:\n%s", getShaderDisplayName(shaderKey).c_str(),
                   compileLog.empty() ? "(no compiler output)" : nameGraphNodes(project, customId, compileLog, generation).c_str());
        throw std::runtime_error("Error compiling to SPIRV");
    }

    if (shutdownRequested) {
        throw std::runtime_error("Shutdown requested");
    }
    if (trackProgress) {
        ResourceProgress::updateProgress(shaderKey, 0.8f); // SPIRV compiled
    }

    std::vector<shadercompiler::spirvcross_t> spirvcrossvec;
    spirvcrossvec.resize(inputs.size());
    try {
        if (!shadercompiler::compile_to_lang(spirvcrossvec, spirvvec, inputs, args))
            throw std::runtime_error(compileLog.empty() ? "(no compiler output)" : compileLog);
    } catch (const std::exception& e) {
        Out::error("Shader %s failed to cross-compile:\n%s", getShaderDisplayName(shaderKey).c_str(), e.what());
        throw std::runtime_error("Error cross-compiling");
    }

    if (shutdownRequested) {
        throw std::runtime_error("Shutdown requested");
    }
    if (trackProgress) {
        ResourceProgress::updateProgress(shaderKey, 0.9f); // Cross-compilation done
    }

    // Use a deterministic basename for stage naming and disk cache
    args.output_basename = ShaderPool::getShaderStr(shaderType, properties, customId) + getLangSuffix(args.lang, args.version, args.es, args.platform);
    ShaderData shaderData = convertToShaderData(spirvcrossvec, inputs, args);
    shaderData.parameters = std::move(declarations.parameters);
    shaderData.textureParameters = std::move(declarations.textures);
    shaderData.flags = declarations.flags;

    const std::string blockError = getShaderDataError(shaderData);
    if (!blockError.empty()) {
        if ((shaderType == ShaderType::MESH || shaderType == ShaderType::VOLUME_MESH) && (properties & (1ull << 33))) {
            Out::warning("Shader %s uses standard lighting: %s", getShaderDisplayName(shaderKey).c_str(), blockError.c_str());
            return buildShaderInternal(ShaderPool::getShaderKey(shaderType, properties & ~(1ull << 33), customId), project, false, use, fogSky);
        }
        if (shaderType == ShaderType::VOLUME_MESH || shaderType == ShaderType::VOLUME_WATER) {
            const auto base = shaderType == ShaderType::VOLUME_MESH ? ShaderType::MESH : ShaderType::WATER;
            Out::warning("Shader %s uses analytic fog: %s", getShaderDisplayName(shaderKey).c_str(), blockError.c_str());
            return buildShaderInternal(ShaderPool::getShaderKey(base, properties, customId), project, false, use, fogSky);
        }
        if (removeDefine(args, "USE_FOG_SKY")) {
            const ShaderData plainFog = buildShaderInternal(shaderKey, project, false, use, false);
            Out::warning("Shader %s has no sky color in its fog: %s", getShaderDisplayName(shaderKey).c_str(), blockError.c_str());
            return plainFog;
        }
        Out::error("Shader %s failed: %s", getShaderDisplayName(shaderKey).c_str(), blockError.c_str());
        throw std::runtime_error(blockError);
    }

    if (shutdownRequested) {
        throw std::runtime_error("Shutdown requested");
    }

    Out::build(
        "Shader %s (%s) generated successfully",
        getShaderDisplayName(shaderKey).c_str(),
        ShaderPool::getShaderLangStr(ShaderPool::getShaderBackend()).c_str());

    return shaderData;
}

bool editor::ShaderBuilder::isLiveShader(ShaderKey shaderKey) {
    const uint16_t customId = ShaderPool::getCustomIdFromKey(shaderKey);
    if (customId == 0)
        return false;
    const std::string shader = ShaderPool::getCustomShaderName(customId);
    std::lock_guard<std::mutex> lock(customSourceCacheMutex);
    return liveGraphs.count(shader) > 0;
}

std::filesystem::path editor::ShaderBuilder::getShaderCachePath(ShaderKey shaderKey, Project* project, bool live) {
    if (!project) {
        return {};
    }

    ShaderType shaderType = ShaderPool::getShaderTypeFromKey(shaderKey);
    uint64_t properties = ShaderPool::getPropertiesFromKey(shaderKey);
    uint16_t customId = ShaderPool::getCustomIdFromKey(shaderKey);
    std::string basename = ShaderPool::getShaderStr(shaderType, properties, customId) +
                           "_" + ShaderPool::getShaderLangStr();

    return App::getUserShaderCacheDir() / (basename + (live ? "_live.sdat" : ".sdat"));
}

bool editor::ShaderBuilder::saveShaderDataCache(ShaderKey shaderKey, Project* project, const ShaderData& shaderData, std::string* err, ShaderSourceUse use) {
    if (!project) {
        return false;
    }

    // named by what was built, so runs never load live code
    const bool live = std::any_of(shaderData.parameters.begin(), shaderData.parameters.end(), [](const ShaderParameterInfo& parameter) {
        return ShaderGraphCompiler::isLiveCollection(parameter.collection);
    });
    if (live)
        use = ShaderSourceUse::EDITOR;
    const std::filesystem::path cachePath = getShaderCachePath(shaderKey, project, live);
    if (cachePath.empty()) {
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(cachePath.parent_path(), ec);
    if (ec) {
        if (err) {
            *err = "Failed to create shader cache directory: " + cachePath.parent_path().string();
        }
        return false;
    }

    // Validate/serialize with the storage key (customId stripped): a separate run
    // process assigns its own session-local customId, so the on-disk key must not
    // depend on it (the unique basename in the filename identifies the shader file).
    if (!ShaderDataSerializer::writeToFile(cachePath.string(), ShaderPool::getStorageKey(shaderKey), shaderData, err))
        return false;

    const uint16_t customId = ShaderPool::getCustomIdFromKey(shaderKey);
    std::string signature = builtinShaderSignature();
    if (customId != 0){
        const std::string customShader = ShaderPool::getCustomShaderName(customId);
        const std::shared_ptr<const CustomSourceSnapshot> sources = resolveCustomSources(project, customShader, use);
        if (!sources->valid) {
            if (err)
                *err = sources->error;
            return false;
        }
        signature = sources->signature;
    }

    std::ofstream signatureFile(sourceSignaturePath(cachePath), std::ios::binary | std::ios::trunc);
    if (!signatureFile) {
        if (err)
            *err = "Failed to write custom shader source signature.";
        return false;
    }
    signatureFile << signature << '\n';
    if (!signatureFile) {
        if (err)
            *err = "Failed to write shader source signature.";
        return false;
    }
    return true;
}

bool editor::ShaderBuilder::isBuiltinCacheStale(const std::filesystem::path& cachePath) {
    std::error_code ec;
    if (!std::filesystem::exists(cachePath, ec))
        return true;
    std::string cachedSignature;
    return !readSourceSignature(sourceSignaturePath(cachePath), cachedSignature) ||
           cachedSignature != builtinShaderSignature();
}

bool editor::ShaderBuilder::isCustomCacheStale(ShaderKey shaderKey, Project* project, const std::filesystem::path& cachePath, ShaderSourceUse use) {
    std::error_code ec;
    if (!std::filesystem::exists(cachePath, ec))
        return true;

    const std::string customShader = ShaderPool::getCustomShaderName(ShaderPool::getCustomIdFromKey(shaderKey));
    if (customShader.empty())
        return true;

    const std::shared_ptr<const CustomSourceSnapshot> sources = resolveCustomSources(project, customShader, use);
    if (!sources->valid)
        return true;

    std::string cachedSignature;
    return !readSourceSignature(sourceSignaturePath(cachePath), cachedSignature) ||
           cachedSignature != sources->signature;
}

std::string editor::ShaderBuilder::getShaderDisplayName(ShaderKey key) {
    ShaderType type = ShaderPool::getShaderTypeFromKey(key);
    uint64_t properties = ShaderPool::getPropertiesFromKey(key);
    uint16_t customId = ShaderPool::getCustomIdFromKey(key);
    std::string shaderStr = ShaderPool::getShaderStr(type, properties, customId);

    std::string cliSpec;
    if (ShaderPool::getShaderCliSpec(shaderStr, cliSpec)) {
        return cliSpec;
    }

    return shaderStr;
}

void editor::ShaderBuilder::setGraphSource(const std::string& shader, const std::string& text) {
    std::lock_guard<std::mutex> lock(customSourceCacheMutex);
    graphSources[shader] = text;
}

void editor::ShaderBuilder::writeGraphCode(Project* project, const std::string& shader, const std::string& code) {
    writeGeneratedShader(project, shader, code);
}

bool editor::ShaderBuilder::setGraphLive(const std::string& shader, bool live) {
    std::lock_guard<std::mutex> lock(customSourceCacheMutex);
    if (live ? !liveGraphs.insert(shader).second : liveGraphs.erase(shader) == 0)
        return false;
    // what was resolved the other way goes, so an export never takes it
    customShaderGeneration++;
    customSourceCache.clear();
    return true;
}

void editor::ShaderBuilder::clearGraphSource(const std::string& shader) {
    std::lock_guard<std::mutex> lock(customSourceCacheMutex);
    if (graphSources.erase(shader) == 0)
        return;
    // drop what was resolved with the edits
    customShaderGeneration++;
    customSourceCache.clear();
}

uint32_t editor::ShaderBuilder::getCustomShaderGeneration() {
    return customShaderGeneration;
}

std::vector<std::string> editor::ShaderBuilder::getChangedCustomShaders() {
    std::unordered_map<std::string, FileTimes> watched;
    {
        std::lock_guard<std::mutex> lock(customSourceCacheMutex);
        watched = sourceFiles;
    }
    // files looked at without the lock
    std::vector<std::string> changed;
    for (const auto& [key, files] : watched) {
        const bool edited = std::any_of(files.begin(), files.end(), [](const auto& file) {
            std::error_code ec;
            return std::filesystem::last_write_time(file.first, ec) != file.second;
        });
        if (edited)
            changed.push_back(key.substr(key.find('\n') + 1));
    }
    return changed;
}

std::vector<std::string> editor::ShaderBuilder::invalidateCustomShader(const std::string& shader) {
    customShaderGeneration++;
    // the graphs that inline it, and the graphs that inline those
    std::vector<std::string> shaders = {shader};
    auto listed = [&](const std::string& name) { return std::find(shaders.begin(), shaders.end(), name) != shaders.end(); };
    {
        std::lock_guard<std::mutex> lock(customSourceCacheMutex);
        for (size_t i = 0; i < shaders.size(); i++) {
            auto dependents = graphDependents.find(shaders[i]);
            if (dependents == graphDependents.end())
                continue;
            for (const std::string& dependent : dependents->second)
                if (!listed(dependent))
                    shaders.push_back(dependent);
        }
        for (auto it = customSourceCache.begin(); it != customSourceCache.end();)
            it = listed(it->first.substr(it->first.find('\n') + 1)) ? customSourceCache.erase(it) : std::next(it);
        for (const std::string& name : shaders)
            graphErrors.erase(name);
        // their changes are taken, watched again as they resolve
        for (auto it = sourceFiles.begin(); it != sourceFiles.end();)
            it = listed(it->first.substr(it->first.find('\n') + 1)) ? sourceFiles.erase(it) : std::next(it);
    }
    auto named = [&](ShaderKey key) {
        const uint16_t customId = ShaderPool::getCustomIdFromKey(key);
        return customId != 0 && listed(ShaderPool::getCustomShaderName(customId));
    };
    std::lock_guard<std::mutex> lock(cacheMutex);
    for (auto it = shaderDataCache.begin(); it != shaderDataCache.end();)
        it = named(it->first) ? shaderDataCache.erase(it) : std::next(it);
    for (auto it = pendingBuilds.begin(); it != pendingBuilds.end();)
        it = named(it->first) ? pendingBuilds.erase(it) : std::next(it);
    return shaders;
}

std::vector<editor::GraphMessage> editor::ShaderBuilder::getGraphErrors(const std::string& shader) {
    std::lock_guard<std::mutex> lock(customSourceCacheMutex);
    auto errors = graphErrors.find(shader);
    return errors != graphErrors.end() ? errors->second : std::vector<GraphMessage>();
}

bool editor::ShaderBuilder::readGraphSource(Project* project, const std::string& path, std::string& text) {
    {
        std::lock_guard<std::mutex> lock(customSourceCacheMutex);
        if (auto edited = graphSources.find(path); edited != graphSources.end()) {
            text = edited->second;
            return true;
        }
    }
    return project && editor::Util::isSafeRelativePath(path) && readTextFile(project->getProjectPath() / path, text);
}

bool editor::ShaderBuilder::getFunctionPins(Project* project, const std::string& path, std::vector<NodePin>& inputs, std::vector<NodePin>& outputs) {
    const uint32_t generation = customShaderGeneration;
    {
        std::lock_guard<std::mutex> lock(functionPinsMutex);
        auto cached = functionPinsCache.find(path);
        if (cached != functionPinsCache.end() && cached->second.generation == generation) {
            inputs = cached->second.inputs;
            outputs = cached->second.outputs;
            return cached->second.valid;
        }
    }
    std::string text;
    FunctionPinsEntry entry;
    entry.generation = generation;
    GraphDocument function;
    std::string error;
    entry.valid = readGraphSource(project, path, text) && function.read(text, error) && ShaderGraphCompiler::getFunctionPins(function, entry.inputs, entry.outputs);
    const bool valid = entry.valid;
    inputs = entry.inputs;
    outputs = entry.outputs;
    std::lock_guard<std::mutex> lock(functionPinsMutex);
    functionPinsCache[path] = std::move(entry);
    return valid;
}

void editor::ShaderBuilder::invalidateCustomShaders() {
    customShaderGeneration++;
    std::lock_guard<std::mutex> lock(cacheMutex);
    for (auto it = shaderDataCache.begin(); it != shaderDataCache.end(); ) {
        if (ShaderPool::getCustomIdFromKey(it->first) != 0)
            it = shaderDataCache.erase(it);
        else
            ++it;
    }
    // Drop pending custom builds too, otherwise buildShader would reap a stale (pre-edit)
    // future into the cache. ThreadPoolManager futures don't block on destruction; an
    // in-flight task simply discards its result and the next get() restarts the build.
    for (auto it = pendingBuilds.begin(); it != pendingBuilds.end(); ) {
        if (ShaderPool::getCustomIdFromKey(it->first) != 0)
            it = pendingBuilds.erase(it);
        else
            ++it;
    }
    clearCustomSourceCache();
}

ShaderData& editor::ShaderBuilder::getShaderData(ShaderKey shaderKey) { 
    std::lock_guard<std::mutex> lock(cacheMutex);
    return shaderDataCache[shaderKey]; 
}

ShaderData editor::ShaderBuilder::buildShaderForExport(ShaderKey shaderKey, Project* project, ShaderBackend backend, bool fogSky) {
    ShaderType shaderType = ShaderPool::getShaderTypeFromKey(shaderKey);
    uint64_t properties = ShaderPool::getPropertiesFromKey(shaderKey);
    uint16_t customId = ShaderPool::getCustomIdFromKey(shaderKey);

    std::vector<shadercompiler::input_t> inputs;
    shadercompiler::args_t args = shadercompiler::initialize_args();
    args.isValid = true;
    args.useBuffers = true;
    args.fileBuffers = editor::shaderMap;
    applyShaderBackend(args, backend);

    ShaderDeclarations declarations;
    setupBuildArgs(args, shaderKey, project, declarations, ShaderSourceUse::SAVED, fogSky);

    if (!shadercompiler::load_input(inputs, args)) {
        throw std::runtime_error("Error loading shader input");
    }

    std::vector<shadercompiler::spirv_t> spirvvec;
    spirvvec.resize(inputs.size());
    if (!shadercompiler::compile_to_spirv(spirvvec, inputs, args)) {
        throw std::runtime_error("Error compiling to SPIRV");
    }

    std::vector<shadercompiler::spirvcross_t> spirvcrossvec;
    spirvcrossvec.resize(inputs.size());
    if (!shadercompiler::compile_to_lang(spirvcrossvec, spirvvec, inputs, args)) {
        throw std::runtime_error("Error cross-compiling");
    }

    args.output_basename = ShaderPool::getShaderStr(shaderType, properties, customId) +
                           getLangSuffix(args.lang, args.version, args.es, args.platform);
    ShaderData shaderData = convertToShaderData(spirvcrossvec, inputs, args);
    shaderData.parameters = std::move(declarations.parameters);
    shaderData.textureParameters = std::move(declarations.textures);
    shaderData.flags = declarations.flags;

    const std::string blockError = getShaderDataError(shaderData);
    if (!blockError.empty()) {
        if ((shaderType == ShaderType::MESH || shaderType == ShaderType::VOLUME_MESH) && (properties & (1ull << 33))) {
            Out::warning("Shader %s uses standard lighting: %s", getShaderDisplayName(shaderKey).c_str(), blockError.c_str());
            return buildShaderForExport(ShaderPool::getShaderKey(shaderType, properties & ~(1ull << 33), customId), project, backend, fogSky);
        }
        if (shaderType == ShaderType::VOLUME_MESH || shaderType == ShaderType::VOLUME_WATER) {
            const auto base = shaderType == ShaderType::VOLUME_MESH ? ShaderType::MESH : ShaderType::WATER;
            Out::warning("Shader %s uses analytic fog: %s", getShaderDisplayName(shaderKey).c_str(), blockError.c_str());
            return buildShaderForExport(ShaderPool::getShaderKey(base, properties, customId), project, backend, fogSky);
        }
        if (removeDefine(args, "USE_FOG_SKY")) {
            const ShaderData plainFog = buildShaderForExport(shaderKey, project, backend, false);
            Out::warning("Shader %s has no sky color in its fog: %s", getShaderDisplayName(shaderKey).c_str(), blockError.c_str());
            return plainFog;
        }
        throw std::runtime_error(blockError);
    }

    Out::build(
        "Shader %s (%s) generated successfully",
        getShaderDisplayName(shaderKey).c_str(),
        ShaderPool::getShaderLangStr(backend).c_str());

    return shaderData;
}

ShaderData editor::ShaderBuilder::buildComputeShader(const std::filesystem::path& file, ShaderBackend backend) {
    auto args = shadercompiler::initialize_args();
    applyShaderBackend(args, backend);
    if (args.lang == shadercompiler::LANG_GLSL)
        args.version = args.es ? 310 : 430;
    args.comp_file = file.string();
    args.include_dir = file.parent_path().string();
    const std::string suffix = args.lang == shadercompiler::LANG_GLSL
        ? ShaderPool::getShaderLangStr(ShaderLang::GLSL, args.version, args.es)
        : ShaderPool::getShaderLangStr(backend);
    args.output_basename = file.stem().string() + "_" + suffix;

    std::vector<shadercompiler::input_t> inputs;
    std::vector<shadercompiler::spirv_t> spirv(1);
    std::vector<shadercompiler::spirvcross_t> output(1);
    if (!shadercompiler::load_input(inputs, args) || !shadercompiler::compile_to_spirv(spirv, inputs, args, &args.fileBuffers) ||
            !shadercompiler::compile_to_lang(output, spirv, inputs, args))
        throw std::runtime_error("Cannot compile compute shader " + args.comp_file);

    // Reflect sampling pragmas from the main file alongside the includes read by glslang.
    args.fileBuffers.emplace(args.comp_file, std::move(inputs.front().source));

    ShaderData data = convertToShaderData(output, inputs, args);
    const auto error = getShaderDataError(data);
    if (!error.empty()) throw std::runtime_error(error);
    if (args.lang == shadercompiler::LANG_HLSL) compileHlslBytecode(data);
    return data;
}

void editor::ShaderBuilder::compileHlslBytecode(ShaderData& shaderData) {
#ifdef _WIN32
    static const pD3DCompile d3dCompile = []() -> pD3DCompile {
        HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
        return dll ? reinterpret_cast<pD3DCompile>(GetProcAddress(dll, "D3DCompile")) : nullptr;
    }();
    if (!d3dCompile) {
        return;
    }

    for (ShaderStage& stage : shaderData.stages) {
        // Target and flags of sokol_gfx compiling the source
        const char* target = stage.type == ShaderStageType::COMPUTE ? "cs_5_0" :
                             stage.type == ShaderStageType::VERTEX ? "vs_5_0" : "ps_5_0";
        ID3DBlob* code = nullptr;
        ID3DBlob* messages = nullptr;
        HRESULT hr = d3dCompile(stage.source.c_str(), stage.source.size(), nullptr, nullptr, nullptr, "main", target,
            D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &messages);
        std::string error = (FAILED(hr) && messages) ? static_cast<const char*>(messages->GetBufferPointer()) : "";
        if (messages) messages->Release();
        if (FAILED(hr)) {
            if (code) code->Release();
            throw std::runtime_error("Error compiling HLSL: " + error);
        }

        stage.bytecode.size = static_cast<uint32_t>(code->GetBufferSize());
        stage.bytecode.data = new unsigned char[stage.bytecode.size];
        memcpy(stage.bytecode.data, code->GetBufferPointer(), stage.bytecode.size);
        stage.source.clear();
        code->Release();
    }
#endif
}
